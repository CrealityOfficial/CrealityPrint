#include <catch2/catch.hpp>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/SeamPlacer.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/TextureMappingTargetColor.hpp"
#include "libslic3r/TextureMappingSurfaceSampler.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Slic3r;

namespace {

// Transparent coverage keeps these tests focused on the existing base/paint
// targets while supplying a committed projection to activate object mapping.
void add_binding_projection(ModelVolume &volume, bool top_only = false)
{
    ImageTextureData image;
    image.image.width = image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba = top_only ? std::vector<uint8_t>{0, 255, 255, 255} :
                                         std::vector<uint8_t>{0, 0, 0, 0};
    image.uv_map_generator_version = 1;
    const indexed_triangle_set &mesh = volume.mesh().its;
    image.triangle_uvs.resize(mesh.indices.size());
    const float top_z = volume.mesh().bounding_box().max.z();
    size_t covered = 0;
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle) {
        if (top_only && std::any_of(mesh.indices[triangle].data(), mesh.indices[triangle].data() + 3,
                [&](int vertex) { return std::abs(mesh.vertices[vertex].z() - top_z) > 1e-5f; }))
            continue;
        SurfaceTriangleUv &uv = image.triangle_uvs[triangle];
        uv.valid = 1;
        uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
        ++covered;
    }
    REQUIRE(covered > 0);
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(image), mesh));
}

struct BindingFixture {
    std::string previous_directory = temporary_dir();
    boost::filesystem::path directory = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("texture-object-binding-%%%%-%%%%");
    Model model;
    Print print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    ModelObject *object = nullptr;
    unsigned int mixed_id = 4;
    unsigned int zone_id = 5;

    explicit BindingFixture(bool perimeter_path_v2 = false, bool disjoint_palette = false,
                            bool use_mode_defaults = false)
    {
        // Geometry regressions retain their explicit historical recipe; only
        // use_mode_defaults fixtures exercise the current process defaults.
        if (!use_mode_defaults) {
            config.set("texture_mapping_max_outer_wall_width", .95);
            config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
        }
        boost::filesystem::create_directories(directory);
        set_temporary_dir(directory.string());
        const std::vector<std::string> colors = disjoint_palette ?
            std::vector<std::string>{"#00FFFF", "#FF00FF", "#FFFF00", "#FFFFFF"} :
            std::vector<std::string>{"#00FFFF", "#FF00FF", "#FFFF00"};
        mixed_id = static_cast<unsigned int>(colors.size() + 1);
        config.set_key_value("filament_diameter", new ConfigOptionFloats(std::vector<double>(colors.size(), 1.75)));
        config.set_key_value("filament_colour", new ConfigOptionStrings(colors));
        // Physical slot metadata must match the palette even before apply's
        // normalization: explicit F3/F4 roles read these arrays immediately.
        config.set_key_value("filament_type", new ConfigOptionStrings(std::vector<std::string>(colors.size(), "PLA")));
        config.set_key_value("filament_soluble", new ConfigOptionBools(std::vector<unsigned char>(colors.size(), 0)));
        config.set_key_value("filament_is_support", new ConfigOptionBools(std::vector<unsigned char>(colors.size(), 0)));
        // All loaded materials share one physical nozzle. Keep both public
        // and generated maps complete so layer-height checks cannot fall back
        // to interpreting a material ID as a nozzle index.
        config.set("single_extruder_multi_material", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts(std::vector<int>(colors.size(), 1)));
        config.set_key_value("filament_map_2", new ConfigOptionInts(std::vector<int>(colors.size(), 0)));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.07}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(colors.size() * colors.size(), 0.0)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(2 * colors.size(), 0.0)));
        config.set("layer_height", 0.2);
        config.set("initial_layer_print_height", 0.2);
        config.set("wall_loops", 2);
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set_key_value("sparse_infill_density", new ConfigOptionPercent(15.0));
        config.set("machine_is_belt", false);
        config.set("raft_layers", 0);
        config.set("enable_support", false);
        config.set("elefant_foot_compensation", 0.0);
        config.set("enable_prime_tower", false);
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));

        MixedFilamentManager mixed;
        mixed.add_custom_filament(disjoint_palette ? 3 : 1, disjoint_palette ? 4 : 3, 50, colors);
        REQUIRE(mixed.virtual_count() == 1);
        config.set("mixed_filament_definitions", mixed.serialize_custom_entries());
        TextureMappingZone zone;
        zone.stable_id = 101;
        zone.component_ids = {1, 2};
        if (perimeter_path_v2)
            zone.sidewall_options.modulation_mode = TextureMappingModulationMode::PerimeterPathV2;
        TextureMappingManager texture;
        REQUIRE(texture.try_replace_zones({zone}, texture_mapping_id_context(colors.size(), mixed)));
        REQUIRE(texture.runtime_id_for_stable_id(zone.stable_id).has_value());
        zone_id = *texture.runtime_id_for_stable_id(zone.stable_id);
        config.set("texture_mapping_definitions", texture.serialize_definitions());

        object = model.add_object();
        object->name = "bound-targets.stl";
        object->add_volume(make_cube(12, 12, 2));
        add_binding_projection(*object->volumes.front());
        object->add_instance();
        object->ensure_on_bed();
        object->config.set("extruder", int(mixed_id));
        object->config.set("wall_filament", int(zone_id));
        object->volumes.front()->config.set("wall_filament", int(zone_id));
        if (perimeter_path_v2 && !use_mode_defaults) {
            // Keep the original recipe for existing geometry regressions.
            object->config.set("texture_mapping_max_outer_wall_width", .95);
            object->config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
        }
        print.set_status_silent();
        print.set_no_check_flag(false);
    }

    ~BindingFixture()
    {
        set_temporary_dir(previous_directory);
        boost::system::error_code ignored;
        boost::filesystem::remove_all(directory, ignored);
    }

    void paint(unsigned int runtime_id)
    {
        ModelVolume &volume = *object->volumes.front();
        TriangleSelector selector(volume.mesh());
        for (size_t triangle = 0; triangle < volume.mesh().its.indices.size(); ++triangle)
            selector.set_facet(int(triangle), static_cast<EnforcerBlockerType>(runtime_id));
        volume.mmu_segmentation_facets.set(selector);
    }

    PrintObject &slice()
    {
        print.apply(model, config);
        REQUIRE(print.objects().size() == 1);
        PrintObject &printed = *const_cast<PrintObject *>(print.objects().front());
        print.process();
        return printed;
    }
};

void check_collection_tool(const ExtrusionEntityCollection &collection, int expected)
{
    CHECK(collection.texture_mapping_extruder_override == expected);
    for (const ExtrusionEntity *entity : collection.entities)
        if (const auto *nested = dynamic_cast<const ExtrusionEntityCollection *>(entity))
            check_collection_tool(*nested, expected);
}

} // namespace

TEST_CASE("Texture Mapping zones do not consume physical filament capacity",
          "[texture_mapping][layout][filament-capacity]")
{
    const TextureMappingLayout layout = checked_texture_mapping_layout(
        TextureMappingIdContext { kMaxPhysicalFilaments, 0 }, 1);

    REQUIRE(layout.executable());
    REQUIRE(layout.total_runtime_channels.has_value());
    CHECK(*layout.total_runtime_channels == kMaxPhysicalFilaments + 1);
    CHECK(layout.zone_id_for_index(0) == kMaxPhysicalFilaments + 1);
}

TEST_CASE("Object-bound texture treats mixed base and painted IDs as targets rather than printing tools", "[texture_mapping][object-binding]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    CAPTURE(perimeter_path_v2);
    BindingFixture fixture(perimeter_path_v2);
    SECTION("Mixed base") {}
    SECTION("Mixed paint") { fixture.paint(fixture.mixed_id); }
    SECTION("Physical paint outside the recipe palette") { fixture.paint(3); }
    SECTION("An object with no walls still routes fill through the recipe") { fixture.config.set("wall_loops", 0); }
    PrintObject &object = fixture.slice();
    REQUIRE_FALSE(object.layers().empty());
    bool has_fill = false;
    for (const Layer *layer : object.layers()) {
        const int expected_tool = int(layer->id() % 2);
        for (const LayerRegion *region : layer->regions()) {
            CHECK(region->region().config().wall_filament.value == int(fixture.zone_id));
            CHECK(region->region().config().sparse_infill_filament.value == 1);
            CHECK(region->region().config().solid_infill_filament.value == 1);
            check_collection_tool(region->perimeters, expected_tool);
            check_collection_tool(region->thin_fills, expected_tool);
            check_collection_tool(region->fills, expected_tool);
            has_fill |= !region->fills.entities.empty();
        }
    }
    CHECK(has_fill);
    CHECK((object.object_extruders() == std::vector<unsigned int>{0, 1}));
    // object_extruders() is zero-based; used_physical_extruders() exposes
    // one-based material IDs (it does not map them to the shared nozzle).
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2}));
    ToolOrdering ordering(object, 0);
    REQUIRE_FALSE(ordering.empty());
    for (const LayerTools &layer : ordering) {
        CHECK(layer.raw_mixed_filament_ids_0based.empty());
        CHECK(layer.mixed_sub_layer_groups.empty());
        for (unsigned int physical_tool : layer.extruders)
            CHECK(physical_tool < 2);
    }
}

TEST_CASE("Changing a bound target invalidates geometry even when executable region roles stay identical", "[texture_mapping][object-binding]")
{
    BindingFixture fixture;
    PrintObject &before = fixture.slice();
    REQUIRE(before.is_step_done(posSlice));
    SECTION("Selecting another target") { fixture.object->config.set("extruder", 3); }
    SECTION("Changing a physical target or recipe color") {
        fixture.config.set_key_value("filament_colour", new ConfigOptionStrings({"#0088FF", "#FF00FF", "#FFFF00"}));
    }
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE(fixture.print.objects().size() == 1);
    CHECK_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
}

TEST_CASE("Historical volume-only Texture Mapping still rejects FullSpectrum body on the same object layer", "[texture_mapping][object-binding]")
{
    BindingFixture fixture;
    fixture.object->config.erase("wall_filament");
    // Supply a valid historical surface source so processing reaches the body
    // routing invariant instead of failing earlier on missing image data.
    ModelVolume &volume = *fixture.object->volumes.front();
    volume.config.set("sparse_infill_filament", int(fixture.mixed_id));
    volume.config.set("solid_infill_filament", int(fixture.mixed_id));
    ImageTextureData texture;
    texture.image.width = texture.image.height = 1;
    texture.image.alpha_mode = RgbaRasterAlphaMode::Opaque;
    texture.image.pixels_rgba = {0, 255, 255, 255};
    texture.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : texture.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f)};
    }
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(texture), volume.mesh().its));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    CHECK_THROWS_WITH(fixture.print.process(),
        Catch::Matchers::Contains("conflicting_full_spectrum_body"));
}

TEST_CASE("A Texture Mapping recipe cannot be used as a bound target color", "[texture_mapping][object-binding]")
{
    BindingFixture fixture;
    SECTION("Generic base") { fixture.object->config.set("extruder", int(fixture.zone_id)); }
    SECTION("Painted facet") { fixture.paint(fixture.zone_id); }
    CHECK_THROWS_AS(fixture.print.apply(fixture.model, fixture.config), SlicingError);
}

TEST_CASE("Texture Mapping object binding is independent from wall filament",
          "[texture_mapping][object-binding][config]")
{
    BindingFixture fixture;
    TextureMappingManager texture_mapping;
    REQUIRE(texture_mapping.load_definitions(
        fixture.config.opt_string("texture_mapping_definitions"),
        TextureMappingIdContext {3, 1}).supported());

    fixture.object->config.set("wall_filament", 2);
    fixture.object->volumes.front()->config.erase("wall_filament");
    REQUIRE(set_texture_mapping_object_binding(
        fixture.object->config, uint64_t(101)));
    CHECK(texture_mapping_object_binding_stable_id(
              fixture.object->config) == std::optional<uint64_t>(101));
    REQUIRE(texture_mapping_object_zone(
                *fixture.object, texture_mapping) != nullptr);
    CHECK(fixture.object->config.opt_int("wall_filament") == 2);
    CHECK_FALSE(
        fixture.object->volumes.front()->config.has("wall_filament"));

    fixture.object->config.set("wall_filament", 3);
    CHECK(texture_mapping_object_binding_stable_id(
              fixture.object->config) == std::optional<uint64_t>(101));
    CHECK(fixture.object->config.opt_int("wall_filament") == 3);

    REQUIRE(set_texture_mapping_object_binding(
        fixture.object->config, std::nullopt));
    CHECK_FALSE(texture_mapping_object_binding_stable_id(
        fixture.object->config));
    CHECK(fixture.object->config.opt_int("wall_filament") == 3);
}

TEST_CASE("Legacy Texture Mapping object bindings migrate without becoming wall settings",
          "[texture_mapping][object-binding][config]")
{
    BindingFixture fixture;
    TextureMappingManager texture_mapping;
    REQUIRE(texture_mapping.load_definitions(
        fixture.config.opt_string("texture_mapping_definitions"),
        TextureMappingIdContext {3, 1}).supported());

    CHECK(migrate_legacy_texture_mapping_object_bindings(
              fixture.model, texture_mapping) == 1);
    CHECK(texture_mapping_object_binding_stable_id(
              fixture.object->config) == std::optional<uint64_t>(101));
    CHECK_FALSE(fixture.object->config.has("wall_filament"));
    CHECK_FALSE(
        fixture.object->volumes.front()->config.has("wall_filament"));
    CHECK(migrate_legacy_texture_mapping_object_bindings(
              fixture.model, texture_mapping) == 0);
}

TEST_CASE("Independent Texture Mapping binding normalizes execution without changing wall settings",
          "[texture_mapping][object-binding][config]")
{
    BindingFixture fixture;
    REQUIRE(set_texture_mapping_object_binding(
        fixture.object->config, uint64_t(101)));
    fixture.object->config.set("wall_filament", 3);
    fixture.object->volumes.front()->config.erase("wall_filament");

    PrintObject &object = fixture.slice();
    REQUIRE_FALSE(object.layers().empty());
    for (const Layer *layer : object.layers())
        for (const LayerRegion *region : layer->regions())
            CHECK(region->region().config().wall_filament.value ==
                  int(fixture.zone_id));

    CHECK(fixture.object->config.opt_int("wall_filament") == 3);
    CHECK_FALSE(
        fixture.object->volumes.front()->config.has("wall_filament"));
    CHECK(texture_mapping_object_binding_stable_id(
              fixture.object->config) == std::optional<uint64_t>(101));
}

TEST_CASE("Bound LineWidth background and paint complete G-code export using only recipe tools", "[texture_mapping][object-binding][gcode]")
{
    BindingFixture fixture;
    SECTION("Mixed background under a transparent projection") {}
    SECTION("Painted physical target outside the recipe palette") { fixture.paint(3); }
    fixture.print.apply(fixture.model, fixture.config);
    REQUIRE_NOTHROW(fixture.print.process());
    GCodeProcessorResult result;
    const auto output = fixture.directory / "bound-targets.gcode";
    REQUIRE_NOTHROW(fixture.print.export_gcode(output.string(), &result));
    REQUIRE_NOTHROW(fixture.print.wait_for_gcode_write());
    REQUIRE(boost::filesystem::exists(output));
    std::set<unsigned int> body_tools;
    for (const auto &move : result.moves) {
        if ((move.type == EMoveType::Extrude || move.type == EMoveType::Extrude_Alter) &&
            (is_perimeter(move.extrusion_role) || is_infill(move.extrusion_role))) {
            CHECK(move.extruder_id < 2);
            body_tools.insert(move.extruder_id);
        }
    }
    CHECK((body_tools == std::set<unsigned int>{0, 1}));
    for (const auto &usage : result.print_statistics.model_volumes_per_extruder)
        CHECK(usage.first < 2);
}
TEST_CASE("A single-component Texture Mapping zone exports with its remaining physical tool",
          "[texture_mapping][object-binding][gcode][single-component]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    const bool projected_image = GENERATE(false, true);
    CAPTURE(perimeter_path_v2, projected_image);
    BindingFixture fixture(perimeter_path_v2);
    fixture.config.set_key_value("filament_colour", new ConfigOptionStrings({"#00FFFF"}));
    fixture.config.set_key_value("filament_diameter", new ConfigOptionFloats({1.75}));
    fixture.config.set_key_value("filament_map", new ConfigOptionInts({1}));
    fixture.config.set_key_value("filament_map_2", new ConfigOptionInts({0}));
    fixture.config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats({0.}));
    fixture.config.set_key_value("flush_volumes_vector", new ConfigOptionFloats({0., 0.}));
    fixture.config.set("mixed_filament_definitions", std::string());
    TextureMappingZone zone;
    zone.stable_id = 101;
    zone.component_ids = {1};
    if (perimeter_path_v2)
        zone.sidewall_options.modulation_mode = TextureMappingModulationMode::PerimeterPathV2;
    TextureMappingManager texture;
    REQUIRE(texture.try_replace_zones({zone}, {1, 0}));
    fixture.zone_id = *texture.runtime_id_for_stable_id(zone.stable_id);
    fixture.config.set("texture_mapping_definitions", texture.serialize_definitions());
    fixture.object->config.set("extruder", 1);
    fixture.object->config.set("wall_filament", int(fixture.zone_id));
    fixture.object->volumes.front()->config.set("wall_filament", int(fixture.zone_id));
    if (projected_image) {
        ImageTextureData image;
        image.image.width = image.image.height = 1;
        image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
        image.image.pixels_rgba = {255, 0, 0, 255};
        image.triangle_uvs.resize(fixture.object->volumes.front()->mesh().its.indices.size());
        for (SurfaceTriangleUv &uv : image.triangle_uvs) {
            uv.valid = 1;
            uv.uv = {Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f), Vec2f(0.5f, 0.5f)};
        }
        REQUIRE(fixture.object->volumes.front()->surface_color_data.replace_image_texture(
            std::move(image), fixture.object->volumes.front()->mesh().its));
    }
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode(
        (fixture.directory / "single-component.gcode").string(), &result));
    size_t body_moves = 0;
    for (const auto &move : result.moves) {
        if ((move.type == EMoveType::Extrude || move.type == EMoveType::Extrude_Alter) &&
            (is_perimeter(move.extrusion_role) || is_infill(move.extrusion_role))) {
            ++body_moves;
            CHECK(move.extruder_id == 0);
            CHECK(std::isfinite(move.width));
            CHECK(move.width > 0.f);
        }
    }
    CHECK(body_moves > 0);
    for (const auto &usage : result.print_statistics.model_volumes_per_extruder)
        CHECK(usage.first == 0);
    // Losing the other components must not inflate a normal single-material
    // wall to the configured maximum modulation width.
    const auto mapped_volumes = result.print_statistics.model_volumes_per_extruder;
    fixture.config.set("texture_mapping_definitions", std::string());
    fixture.object->config.set("wall_filament", 1);
    fixture.object->volumes.front()->config.set("wall_filament", 1);
    Print ordinary_print;
    ordinary_print.set_status_silent();
    ordinary_print.set_no_check_flag(false);
    REQUIRE_NOTHROW(ordinary_print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(ordinary_print.process());
    GCodeProcessorResult ordinary;
    REQUIRE_NOTHROW(ordinary_print.export_gcode(
        (fixture.directory / "ordinary-single-material.gcode").string(), &ordinary));
    REQUIRE(mapped_volumes.size() == ordinary.print_statistics.model_volumes_per_extruder.size());
    for (const auto &usage : mapped_volumes)
        CHECK(usage.second == Approx(ordinary.print_statistics.model_volumes_per_extruder.at(usage.first)));

}


namespace {
void inherit_model_body_filament(BindingFixture &fixture)
{
    // Explicit global role IDs override a model's generic extruder selection.
    // Use inherited roles so the physical-to-Mixed edit changes execution.
    fixture.config.set("wall_filament", 0);
    fixture.config.set("sparse_infill_filament", 0);
    fixture.config.set("solid_infill_filament", 0);
}

ModelObject *add_independent_mixed_object(BindingFixture &fixture, double height)
{
    ModelObject *object = fixture.model.add_object();
    object->name = "independent-full-spectrum.stl";
    object->add_volume(make_cube(5, 5, height));
    object->add_instance()->set_offset(Vec3d(60, 20, 0));
    object->ensure_on_bed();
    object->config.set("extruder", int(fixture.mixed_id));
    return object;
}

PrintObject &printed_object_named(Print &print, const std::string &name)
{
    const auto found = std::find_if(print.objects().begin(), print.objects().end(),
        [&name](const PrintObject *object) { return object->model_object()->name == name; });
    REQUIRE(found != print.objects().end());
    return *const_cast<PrintObject *>(*found);
}

struct BodyLayerSummary {
    double length = 0.0, volume = 0.0, height_times_length = 0.0, width_times_length = 0.0;
    double non_bridge_length = 0.0, non_bridge_height_times_length = 0.0;
    std::set<unsigned int> tools;
};
struct BodySummary {
    std::map<int, BodyLayerSummary> layers; // Physical Z in 0.0001 mm units.
    std::set<unsigned int> tools;
};

BodySummary summarize_body(const GCodeProcessorResult &result, const BoundingBoxf3 &bounds)
{
    BodySummary summary;
    const auto inside_xy = [&bounds](const Vec3f &point) {
        constexpr double margin = 0.75;
        return point.x() >= bounds.min.x() - margin && point.x() <= bounds.max.x() + margin &&
               point.y() >= bounds.min.y() - margin && point.y() <= bounds.max.y() + margin;
    };
    for (size_t index = 1; index < result.moves.size(); ++index) {
        const auto &move = result.moves[index];
        const Vec3f &start = result.moves[index - 1].position;
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            (!is_perimeter(move.extrusion_role) && !is_infill(move.extrusion_role)) ||
            !inside_xy(start) || !inside_xy(move.position)) continue;
        const double length = (move.position.head<2>() - start.head<2>()).cast<double>().norm();
        if (length <= 1e-5) continue;
        REQUIRE(std::isfinite(move.mm3_per_mm));
        REQUIRE(std::isfinite(move.height));
        REQUIRE(std::isfinite(move.width));
        CHECK(move.mm3_per_mm > 0.f);
        CHECK(move.height > 0.f);
        CHECK(move.width > 0.f);
        BodyLayerSummary &layer = summary.layers[int(std::lround(double(move.position.z()) * 10000.0))];
        layer.length += length;
        layer.volume += length * move.mm3_per_mm;
        layer.height_times_length += length * move.height;
        layer.width_times_length += length * move.width;
        if (!is_bridge(move.extrusion_role)) {
            layer.non_bridge_length += length;
            layer.non_bridge_height_times_length += length * move.height;
        }
        layer.tools.insert(move.extruder_id);
        summary.tools.insert(move.extruder_id);
    }
    return summary;
}

void check_same_body(const BodySummary &combined, const BodySummary &isolated)
{
    REQUIRE_FALSE(isolated.layers.empty());
    REQUIRE(combined.layers.size() == isolated.layers.size());
    CHECK(combined.tools == isolated.tools);
    for (const auto &entry : isolated.layers) {
        CAPTURE(entry.first);
        const auto found = combined.layers.find(entry.first);
        REQUIRE(found != combined.layers.end());
        const BodyLayerSummary &reference = entry.second;
        const BodyLayerSummary &actual = found->second;
        REQUIRE(reference.length > 0.0);
        REQUIRE(actual.length > 0.0);
        // Permit seam/path-order rounding, never a missing or duplicated pass.
        CHECK(actual.length == Approx(reference.length).epsilon(0.01).margin(0.03));
        CHECK(actual.volume == Approx(reference.volume).epsilon(0.01).margin(0.002));
        CHECK(actual.height_times_length / actual.length ==
              Approx(reference.height_times_length / reference.length).margin(0.002));
        CHECK(actual.width_times_length / actual.length ==
              Approx(reference.width_times_length / reference.length).margin(0.002));
        CHECK(actual.tools == reference.tools);
    }
}

BodySummary export_isolated_body(bool texture_body, bool perimeter_path_v2,
                                 bool disjoint_palette, bool enable_sublayers, double mixed_height, bool by_object)
{
    BindingFixture fixture(perimeter_path_v2, disjoint_palette);
    inherit_model_body_filament(fixture);
    fixture.config.set("enable_mixed_color_sublayer", enable_sublayers);
    // Keep the zero-volume flush fixture out of automatic no-tower packing,
    // which regenerates sparse fill for the plate's material-change sequence.
    fixture.config.set("flush_into_infill", true);
    fixture.config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(
        by_object ? PrintSequence::ByObject : PrintSequence::ByLayer));
    fixture.object->instances.front()->set_offset(Vec3d(20, 20, 0));
    ModelObject *selected = fixture.object;
    if (!texture_body) {
        selected = add_independent_mixed_object(fixture, mixed_height);
        REQUIRE(fixture.model.delete_object(fixture.object));
        fixture.object = nullptr;
    }
    const BoundingBoxf3 bounds = selected->instance_bounding_box(0);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_FALSE(no_wipe_tower_no_purge_mode_enabled(fixture.print));
    // Validation normally assigns unique sequential instance orders.
    if (by_object) sort_object_instances_by_model_order(fixture.print, true);
    REQUIRE_NOTHROW(fixture.print.process());
    GCodeProcessorResult result;
    const auto output = fixture.directory / (texture_body ? "isolated-texture.gcode" : "isolated-mixed.gcode");
    REQUIRE_NOTHROW(fixture.print.export_gcode(output.string(), &result));
    return summarize_body(result, bounds);
}
} // namespace

TEST_CASE("Independent Texture and FullSpectrum objects preserve their bodies when sharing a plate", "[texture_mapping][object-binding][gcode][coexistence]")
{
    const bool disjoint_palette = GENERATE(false, true);
    const bool enable_sublayers = GENERATE(false, true);
    const bool perimeter_path_v2 = GENERATE(false, true);
    // Eight cases cover both collection orders and which object outlives the
    // other. Their layer heights match; only total object heights differ.
    const bool mixed_first = disjoint_palette != enable_sublayers;
    const double mixed_height = perimeter_path_v2 ? 1.4 : 2.6;
    // Exercise sequential-object export once, without doubling the matrix.
    const bool by_object = !disjoint_palette && !enable_sublayers && !perimeter_path_v2;
    CAPTURE(disjoint_palette, enable_sublayers, perimeter_path_v2, mixed_first, mixed_height, by_object);
    const BodySummary isolated_texture = export_isolated_body(
        true, perimeter_path_v2, disjoint_palette, enable_sublayers, mixed_height, by_object);
    const BodySummary isolated_mixed = export_isolated_body(
        false, perimeter_path_v2, disjoint_palette, enable_sublayers, mixed_height, by_object);
    BindingFixture fixture(perimeter_path_v2, disjoint_palette);
    inherit_model_body_filament(fixture);
    fixture.config.set("enable_mixed_color_sublayer", enable_sublayers);
    // Keep the zero-volume flush fixture out of automatic no-tower packing,
    // which regenerates sparse fill for the plate's material-change sequence.
    fixture.config.set("flush_into_infill", true);
    fixture.config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(
        by_object ? PrintSequence::ByObject : PrintSequence::ByLayer));
    fixture.object->instances.front()->set_offset(Vec3d(20, 20, 0));
    // Reproduce an incremental edit: A already has generated Texture paths,
    // then B is added with a physical material and changed to real Mixed.
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    ModelObject *mixed_object = add_independent_mixed_object(fixture, mixed_height);
    mixed_object->config.set("extruder", 1);
    const BoundingBoxf3 texture_bounds = fixture.object->instance_bounding_box(0);
    const BoundingBoxf3 mixed_bounds = mixed_object->instance_bounding_box(0);
    if (mixed_first) std::reverse(fixture.model.objects.begin(), fixture.model.objects.end());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 2);
    mixed_object->config.set("extruder", int(fixture.mixed_id));
    Print::ApplyStatus target_change = Print::APPLY_STATUS_UNCHANGED;
    REQUIRE_NOTHROW(target_change = fixture.print.apply(fixture.model, fixture.config));
    CHECK(target_change != Print::APPLY_STATUS_UNCHANGED);
    REQUIRE_FALSE(no_wipe_tower_no_purge_mode_enabled(fixture.print));
    // Match the sequential ordering initialized by the normal validation path.
    if (by_object) sort_object_instances_by_model_order(fixture.print, true);
    REQUIRE_NOTHROW(fixture.print.process());
    PrintObject &texture = printed_object_named(fixture.print, fixture.object->name);
    PrintObject &mixed = printed_object_named(fixture.print, mixed_object->name);
    REQUIRE_FALSE(texture.layers().empty());
    REQUIRE_FALSE(mixed.layers().empty());
    CHECK(texture.layers().size() != mixed.layers().size());
    for (const Layer *layer : texture.layers()) {
        const int expected = int(layer->id() % 2);
        for (const LayerRegion *region : layer->regions()) {
            check_collection_tool(region->perimeters, expected);
            check_collection_tool(region->thin_fills, expected);
            check_collection_tool(region->fills, expected);
        }
    }
    for (const Layer *layer : mixed.layers())
        for (const LayerRegion *region : layer->regions()) {
            CHECK(region->region().config().wall_filament.value == int(fixture.mixed_id));
            check_collection_tool(region->perimeters, -1);
            check_collection_tool(region->thin_fills, -1);
            check_collection_tool(region->fills, -1);
        }
    ToolOrdering texture_ordering(texture, 0);
    REQUIRE_FALSE(texture_ordering.empty());
    for (const LayerTools &layer : texture_ordering) {
        CHECK(layer.raw_mixed_filament_ids_0based.empty());
        CHECK(layer.mixed_sub_layer_groups.empty());
    }
    ToolOrdering mixed_ordering(mixed, 0);
    REQUIRE_FALSE(mixed_ordering.empty());
    bool contains_mixed_slot = false, contains_sublayers = false;
    for (const LayerTools &layer : mixed_ordering) {
        contains_mixed_slot |= std::find(layer.raw_mixed_filament_ids_0based.begin(),
            layer.raw_mixed_filament_ids_0based.end(), fixture.mixed_id - 1) !=
            layer.raw_mixed_filament_ids_0based.end();
        contains_sublayers |= !layer.mixed_sub_layer_groups.empty();
    }
    CHECK(contains_mixed_slot);
    CHECK(contains_sublayers == enable_sublayers);
    GCodeProcessorResult result;
    const auto output = fixture.directory / "coexisting-objects.gcode";
    REQUIRE_NOTHROW(fixture.print.export_gcode(output.string(), &result));
    REQUIRE_NOTHROW(fixture.print.wait_for_gcode_write());
    REQUIRE(boost::filesystem::exists(output));
    const BodySummary texture_result = summarize_body(result, texture_bounds);
    const BodySummary mixed_result = summarize_body(result, mixed_bounds);
    CAPTURE(mixed_bounds.min.x(), mixed_bounds.min.y(), mixed_bounds.max.x(), mixed_bounds.max.y());
    CHECK((texture_result.tools == std::set<unsigned int>{0, 1}));
    const std::set<unsigned int> expected_mixed_tools = disjoint_palette ?
        std::set<unsigned int>{2, 3} : std::set<unsigned int>{0, 2};
    CHECK(mixed_result.tools == expected_mixed_tools);
    check_same_body(texture_result, isolated_texture);
    check_same_body(mixed_result, isolated_mixed);
    // Ordinary A paths retain the full layer height while B prints thinner
    // sublayers. Bridge heights describe their thread diameter instead; the
    // complete body, including bridges, is checked against the solo baseline.
    for (const auto &entry : texture_result.layers) {
        const double physical_z = double(entry.first) / 10000.0;
        CAPTURE(physical_z);
        REQUIRE(entry.second.non_bridge_length > 0.0);
        CHECK(entry.second.non_bridge_height_times_length / entry.second.non_bridge_length ==
              Approx(0.2).margin(0.002));
        const int object_layer = int(std::lround(double(entry.first) / 2000.0)) - 1;
        REQUIRE(object_layer >= 0);
        CHECK((entry.second.tools == std::set<unsigned int>{unsigned(object_layer % 2)}));
    }
    const size_t physical_count = fixture.config.option<ConfigOptionFloats>("filament_diameter")->values.size();
    for (const auto &move : result.moves)
        if ((move.type == EMoveType::Extrude || move.type == EMoveType::Extrude_Alter) &&
            (is_perimeter(move.extrusion_role) || is_infill(move.extrusion_role)))
            CHECK(size_t(move.extruder_id) < physical_count);
    for (const auto &usage : result.print_statistics.model_volumes_per_extruder)
        CHECK(usage.first < physical_count);
}
namespace {

void use_nondefault_binding_shrinkage(BindingFixture &fixture)
{
    fixture.config.set_key_value("filament_shrink", new ConfigOptionPercents({98., 98., 98.}));
    fixture.config.set_key_value("filament_shrinkage_compensation_z", new ConfigOptionPercents({97., 97., 97.}));
}

Vec3d binding_shrinkage_scale()
{
#ifdef CLOUD_SKIP_MESHBOOLEAN
    return Vec3d::Ones();
#else
    return {100. / 98., 100. / 98., 100. / 97.};
#endif
}

void require_binding_shrinkage_and_transform(Print &print, const Vec3d &expected)
{
    Vec3d actual = Vec3d::Zero();
    REQUIRE_NOTHROW(actual = print.shrinkage_compensation());
    REQUIRE(actual.allFinite());
    for (int axis = 0; axis < 3; ++axis)
        CHECK(actual[axis] == Approx(expected[axis]));
    REQUIRE_FALSE(print.objects().empty());
    for (const PrintObject *object : print.objects())
        for (int axis = 0; axis < 3; ++axis)
            CHECK(object->trafo().linear().col(axis).norm() == Approx(expected[axis]));
}

void require_binding_physical_inventory(Print &print, const std::set<unsigned int> &expected)
{
    std::set<unsigned int> configured;
    REQUIRE_NOTHROW(configured = print.configured_physical_extruders());
    CHECK(configured == expected);
    require_binding_shrinkage_and_transform(print, binding_shrinkage_scale());
}

void configure_forced_support_binding_shrinkage(BindingFixture &fixture)
{
    inherit_model_body_filament(fixture);
    // Body palettes use F1/F2 only. F3 has different shrinkage so omitting
    // forced support changes the actual instance transform, not just inventory.
    fixture.config.set_key_value("filament_shrink", new ConfigOptionPercents({98., 98., 90.}));
    fixture.config.set_key_value("filament_shrinkage_compensation_z", new ConfigOptionPercents({97., 97., 91.}));
    fixture.object->config.set("extruder", 1);
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, {"#00FFFF", "#FF00FF", "#FFFF00"});
    REQUIRE(mixed.virtual_count() == 1);
    fixture.config.set("mixed_filament_definitions", mixed.serialize_custom_entries());
    add_independent_mixed_object(fixture, 2.0);
    fixture.config.set("enable_support", false);
    fixture.config.set("raft_layers", 0);
    fixture.config.set("enforce_support_layers", 0);
    fixture.config.set("support_filament", 3);
    fixture.config.set("support_interface_filament", 3);
}

void require_binding_slicing_shrinkage(Print &print, const Vec3d &expected)
{
    require_binding_shrinkage_and_transform(print, expected);
    REQUIRE(print.objects().size() == 2);
    for (const PrintObject *object : print.objects()) {
        REQUIRE(object->slicing_parameters().valid);
        CHECK(object->slicing_parameters().object_shrinkage_compensation_z == Approx(expected.z()));
    }
}

void require_processed_wall_assignment(Print &print, const ModelObject &model_object,
                                       unsigned int expected_runtime_id)
{
    const PrintObject &object = printed_object_named(print, model_object.name);
    REQUIRE(object.is_step_done(posSlice));
    REQUIRE_FALSE(object.layers().empty());
    for (const Layer *layer : object.layers())
        for (const LayerRegion *region : layer->regions())
            CHECK(region->region().config().wall_filament.value == int(expected_runtime_id));
}

void remap_binding_fixture_wall_overrides(Model &model, const std::vector<unsigned int> &remap)
{
    // These fixtures have wall bindings only. Removing a zone erases its
    // override; a surviving zone follows its stable identity to the new slot.
    const auto remap_wall = [&remap](ModelConfig &config) {
        if (!config.has("wall_filament"))
            return;
        const int old_id = config.opt_int("wall_filament");
        if (old_id <= 0)
            return; // Inherited zero and invalid negative values are not slots.
        REQUIRE(size_t(old_id) <= remap.size());
        const unsigned int new_id = remap[size_t(old_id - 1)];
        if (new_id == 0)
            config.erase("wall_filament");
        else
            config.set("wall_filament", int(new_id));
    };
    for (ModelObject *object : model.objects) {
        remap_wall(object->config);
        for (ModelVolume *volume : object->volumes)
            remap_wall(volume->config);
    }
}

} // namespace

TEST_CASE("Deleting and readding a bound Texture Mapping zone reuses the same Print safely",
          "[texture_mapping][object-binding][namespace-edit]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    const bool initially_processed = GENERATE(false, true);
    CAPTURE(perimeter_path_v2, initially_processed);
    BindingFixture fixture(perimeter_path_v2);
    use_nondefault_binding_shrinkage(fixture);
    fixture.object->config.set("extruder", 1);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_physical_inventory(fixture.print, {1, 2});
    if (initially_processed) {
        REQUIRE_NOTHROW(fixture.print.process());
        require_processed_wall_assignment(fixture.print, *fixture.object, fixture.zone_id);
    } else {
        REQUIRE_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
    }

    const TextureMappingIdContext context{3, 1};
    const TextureMappingManager original = fixture.print.texture_mapping_manager();
    TextureMappingManager removed = original;
    REQUIRE(removed.try_replace_zones({}, context));
    const auto removal_remap = build_texture_mapping_runtime_id_remap(context, original, removed);
    REQUIRE(removal_remap.has_value());
    REQUIRE(removal_remap->size() >= fixture.zone_id);
    CHECK((*removal_remap)[fixture.zone_id - 1] == 0);
    remap_binding_fixture_wall_overrides(fixture.model, *removal_remap);
    fixture.config.set("texture_mapping_definitions", removed.serialize_definitions());
    REQUIRE_FALSE(fixture.object->config.has("wall_filament"));
    REQUIRE_FALSE(fixture.object->volumes.front()->config.has("wall_filament"));

    // The Print still owns regions from the old namespace at apply entry.
    // Shrinkage and instance transforms must use the incoming physical roles.
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    CHECK(fixture.print.texture_mapping_manager().zone_count() == 0);
    require_binding_physical_inventory(fixture.print, {1});
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, 1);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1}));

    TextureMappingZone replacement = original.zones().front();
    replacement.stable_id = 202;
    TextureMappingManager added = removed;
    REQUIRE(added.try_replace_zones({replacement}, context));
    const auto replacement_id = added.runtime_id_for_stable_id(replacement.stable_id);
    REQUIRE(replacement_id.has_value());
    CHECK(*replacement_id == fixture.zone_id); // Same numeric slot, different identity.
    fixture.config.set("texture_mapping_definitions", added.serialize_definitions());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    CHECK(fixture.print.texture_mapping_manager().zone_from_stable_id(101) == nullptr);
    REQUIRE(fixture.print.texture_mapping_manager().zone_from_stable_id(202) != nullptr);
    require_binding_physical_inventory(fixture.print, {1});
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, 1);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1}));

    fixture.object->config.set("wall_filament", int(*replacement_id));
    fixture.object->volumes.front()->config.set("wall_filament", int(*replacement_id));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_physical_inventory(fixture.print, {1, 2});
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, *replacement_id);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2}));
}

TEST_CASE("Deleting one Texture Mapping zone preserves another object's stable binding",
          "[texture_mapping][object-binding][namespace-edit]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    CAPTURE(perimeter_path_v2);
    BindingFixture fixture(perimeter_path_v2);
    use_nondefault_binding_shrinkage(fixture);
    fixture.object->config.set("extruder", 1);
    const TextureMappingIdContext context{3, 1};
    TextureMappingManager original;
    REQUIRE(original.load_definitions(fixture.config.opt_string("texture_mapping_definitions"), context).supported());
    TextureMappingZone survivor = original.zones().front();
    survivor.stable_id = 303;
    survivor.component_ids = {2, 3};
    REQUIRE(original.try_replace_zones({original.zones().front(), survivor}, context));
    const auto old_survivor_id = original.runtime_id_for_stable_id(303);
    REQUIRE(old_survivor_id.has_value());
    ModelObject *second = fixture.model.add_object();
    second->name = "surviving-texture-binding.stl";
    second->add_volume(make_cube(5, 5, 2));
    add_binding_projection(*second->volumes.front());
    second->add_instance()->set_offset(Vec3d(30, 0, 0));
    second->ensure_on_bed();
    second->config.set("extruder", 1);
    second->config.set("wall_filament", int(*old_survivor_id));
    second->volumes.front()->config.set("wall_filament", int(*old_survivor_id));
    fixture.config.set("texture_mapping_definitions", original.serialize_definitions());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_physical_inventory(fixture.print, {1, 2, 3});

    TextureMappingManager removed = original;
    REQUIRE(removed.try_replace_zones({survivor}, context));
    const auto survivor_id = removed.runtime_id_for_stable_id(303);
    REQUIRE(survivor_id.has_value());
    CHECK(*survivor_id == fixture.zone_id);
    CHECK(*survivor_id != *old_survivor_id);
    const auto removal_remap = build_texture_mapping_runtime_id_remap(context, original, removed);
    REQUIRE(removal_remap.has_value());
    CHECK((*removal_remap)[fixture.zone_id - 1] == 0);
    CHECK((*removal_remap)[*old_survivor_id - 1] == *survivor_id);
    remap_binding_fixture_wall_overrides(fixture.model, *removal_remap);
    fixture.config.set("texture_mapping_definitions", removed.serialize_definitions());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_physical_inventory(fixture.print, {1, 2, 3});
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, 1);
    require_processed_wall_assignment(fixture.print, *second, *survivor_id);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2, 3}));

    TextureMappingZone replacement = original.zones().front();
    replacement.stable_id = 404;
    TextureMappingManager added = removed;
    REQUIRE(added.try_replace_zones({survivor, replacement}, context));
    const auto replacement_id = added.runtime_id_for_stable_id(404);
    REQUIRE(replacement_id.has_value());
    CHECK(added.runtime_id_for_stable_id(303) == survivor_id);
    fixture.config.set("texture_mapping_definitions", added.serialize_definitions());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_physical_inventory(fixture.print, {1, 2, 3});
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, 1);
    require_processed_wall_assignment(fixture.print, *second, *survivor_id);

    fixture.object->config.set("wall_filament", int(*replacement_id));
    fixture.object->volumes.front()->config.set("wall_filament", int(*replacement_id));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, *replacement_id);
    require_processed_wall_assignment(fixture.print, *second, *survivor_id);
    CHECK(fixture.print.texture_mapping_manager().runtime_id_for_stable_id(303) == survivor_id);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2, 3}));
}

TEST_CASE("Incoming shrinkage counts FullSpectrum body and support but not custom tool changes",
          "[texture_mapping][object-binding][namespace-edit][shrinkage]")
{
    // The third path also checks independently inherited raft/support keys.
    const int dependency = GENERATE(0, 1, 2, 3);
    CAPTURE(dependency);
    const bool uses_support = dependency != 0;
    BindingFixture fixture;
    inherit_model_body_filament(fixture);
    use_nondefault_binding_shrinkage(fixture);
    fixture.config.set_key_value("filament_shrink", new ConfigOptionPercents({98., 98., 90.}));
    fixture.config.set_key_value("filament_shrinkage_compensation_z", new ConfigOptionPercents({97., 97., 91.}));
    fixture.object->config.set("extruder", 1);
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, {"#00FFFF", "#FF00FF", "#FFFF00"});
    REQUIRE(mixed.virtual_count() == 1);
    fixture.config.set("mixed_filament_definitions", mixed.serialize_custom_entries());
    ModelObject *mixed_object = add_independent_mixed_object(fixture, 2.0);
    if (uses_support) {
        fixture.config.set("enable_support", dependency != 2);
        fixture.config.set("support_filament", 3);
        fixture.config.set("support_interface_filament", 3);
        if (dependency == 2) {
            fixture.config.set("raft_layers", 1);
            fixture.object->config.set("enable_support", false);
            mixed_object->config.set("enable_support", false);
        } else if (dependency == 3) {
            // An explicit zero means automatic support along the body tools,
            // not inheritance of the different global physical support ID.
            for (ModelObject *object : fixture.model.objects) {
                object->config.set("support_filament", 0);
                object->config.set("support_interface_filament", 0);
            }
        }
    } else {
        auto &events = fixture.model.plates_custom_gcodes[0];
        events.mode = CustomGCode::Mode::MultiExtruder;
        events.gcodes.push_back({0.4, CustomGCode::Type::ToolChange, 3, "", ""});
    }
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 2);
    require_binding_shrinkage_and_transform(fixture.print,
        (dependency == 1 || dependency == 2) ? Vec3d::Ones().eval() : binding_shrinkage_scale());
}

TEST_CASE("Forced initial support participates in incoming Texture Mapping shrinkage",
          "[texture_mapping][object-binding][shrinkage][forced-support]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    const bool object_override = GENERATE(false, true);
    CAPTURE(perimeter_path_v2, object_override);
    BindingFixture fixture(perimeter_path_v2);
    configure_forced_support_binding_shrinkage(fixture);
    if (object_override) {
        for (ModelObject *object : fixture.model.objects)
            object->config.set("enforce_support_layers", 1);
    } else {
        fixture.config.set("enforce_support_layers", 1);
    }

    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_slicing_shrinkage(fixture.print, Vec3d::Ones());
    for (const PrintObject *object : fixture.print.objects()) {
        CHECK(object->config().enforce_support_layers.value == 1);
        CHECK(object->has_support_material());
    }
}

TEST_CASE("Object zero overrides inherited forced support for Texture Mapping shrinkage",
          "[texture_mapping][object-binding][shrinkage][forced-support]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    CAPTURE(perimeter_path_v2);
    BindingFixture fixture(perimeter_path_v2);
    configure_forced_support_binding_shrinkage(fixture);
    fixture.config.set("enforce_support_layers", 1);
    for (ModelObject *object : fixture.model.objects)
        object->config.set("enforce_support_layers", 0);

    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_slicing_shrinkage(fixture.print, binding_shrinkage_scale());
    for (const PrintObject *object : fixture.print.objects()) {
        CHECK(object->config().enforce_support_layers.value == 0);
        CHECK_FALSE(object->has_support_material());
    }
}

TEST_CASE("One object's inherited forced support still participates in shared shrinkage",
          "[texture_mapping][object-binding][shrinkage][forced-support]")
{
    const bool perimeter_path_v2 = GENERATE(false, true);
    CAPTURE(perimeter_path_v2);
    BindingFixture fixture(perimeter_path_v2);
    configure_forced_support_binding_shrinkage(fixture);
    fixture.config.set("enforce_support_layers", 1);
    fixture.object->config.set("enforce_support_layers", 0);

    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    require_binding_slicing_shrinkage(fixture.print, Vec3d::Ones());
    const PrintObject &disabled = printed_object_named(fixture.print, fixture.object->name);
    CHECK(disabled.config().enforce_support_layers.value == 0);
    CHECK_FALSE(disabled.has_support_material());
    const PrintObject &inherited = printed_object_named(fixture.print, "independent-full-spectrum.stl");
    CHECK(inherited.config().enforce_support_layers.value == 1);
    CHECK(inherited.has_support_material());
}

TEST_CASE("A failed Texture Mapping apply can be cleared and repaired without replacing the Model",
          "[texture_mapping][object-binding][namespace-edit][apply-recovery]")
{
    BindingFixture fixture;
    fixture.object->config.set("extruder", 1);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    const std::string valid_definitions = fixture.config.opt_string("texture_mapping_definitions");
    const ObjectID object_id = fixture.object->id();
    SECTION("Malformed definitions remain an error") {
        fixture.config.set("texture_mapping_definitions", std::string("{not-json"));
    }
    SECTION("An unavailable runtime assignment remains an error") {
        fixture.object->config.set("wall_filament", 99);
        fixture.object->volumes.front()->config.set("wall_filament", 99);
    }
    CHECK_THROWS_AS(fixture.print.apply(fixture.model, fixture.config), SlicingError);
    REQUIRE_NOTHROW(fixture.print.clear());
    CHECK(fixture.print.objects().empty());
    REQUIRE(fixture.model.objects.size() == 1);
    CHECK(fixture.object->id() == object_id);
    fixture.config.set("texture_mapping_definitions", valid_definitions);
    fixture.object->config.set("wall_filament", int(fixture.zone_id));
    fixture.object->volumes.front()->config.set("wall_filament", int(fixture.zone_id));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    require_processed_wall_assignment(fixture.print, *fixture.object, fixture.zone_id);
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2}));
}

namespace {

ImageTextureData binding_removal_image(const ModelVolume &volume, uint32_t rgba, bool generated)
{
    ImageTextureData image;
    image.image.width = image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    image.image.pixels_rgba = {uint8_t(rgba >> 24), uint8_t(rgba >> 16),
                              uint8_t(rgba >> 8), uint8_t(rgba)};
    image.uv_map_generator_version = generated ? 1 : 0;
    image.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : image.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    }
    return image;
}

ModelVolume *add_binding_removal_volume(ModelObject &object)
{
    return object.add_volume(make_cube(2, 2, 2));
}

void require_binding_target_rgb(const TextureMappingTargetColorResolver &resolver,
                                const SolverColorRGB &expected)
{
    REQUIRE(resolver.valid());
    const auto sample = resolver.sample_barycentric(0, Vec3d(1. / 3., 1. / 3., 1. / 3.));
    REQUIRE(sample.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(sample.raw_channels == 0);
    for (size_t channel = 0; channel < expected.size(); ++channel)
        CHECK(sample.rgb[channel] == Approx(expected[channel]));
}

} // namespace

TEST_CASE("Removing a Texture Mapping clears only its generated images and restores painted targets",
          "[texture_mapping][object-binding][projection-removal]")
{
    const bool painted_background = GENERATE(false, true);
    CAPTURE(painted_background);
    const TextureMappingIdContext context{3, 0};
    TextureMappingZone deleted_zone;
    deleted_zone.stable_id = 501;
    deleted_zone.component_ids = {1, 2};
    TextureMappingZone surviving_zone;
    surviving_zone.stable_id = 502;
    surviving_zone.component_ids = {2, 3};
    TextureMappingManager before;
    REQUIRE(before.try_replace_zones({deleted_zone, surviving_zone}, context));
    const unsigned int deleted_id = *before.runtime_id_for_stable_id(501);
    const unsigned int surviving_id = *before.runtime_id_for_stable_id(502);
    TextureMappingManager after = before;
    REQUIRE(after.try_replace_zones({surviving_zone}, context));

    Model model;
    ModelObject *mapped = model.add_object();
    mapped->name = "removed-projection";
    mapped->config.set("extruder", 1);
    mapped->config.set("wall_filament", int(deleted_id));
    ModelVolume *projected = add_binding_removal_volume(*mapped);
    // Both a missing override and explicit zero inherit the object's binding.
    if (painted_background)
        projected->config.set("wall_filament", 0);
    REQUIRE(projected->surface_color_data.replace_image_texture(
        binding_removal_image(*projected, 0xFF0000FFu, true), projected->mesh().its));
    if (painted_background) {
        TriangleSelector selector(projected->mesh());
        for (size_t triangle = 0; triangle < projected->mesh().its.indices.size(); ++triangle)
            selector.set_facet(int(triangle), EnforcerBlockerType(2));
        REQUIRE(projected->mmu_segmentation_facets.set(selector));
    }
    const auto paint_timestamp = projected->mmu_segmentation_facets.timestamp();
    const std::string painted_triangle = projected->mmu_segmentation_facets.get_triangle_as_string(0);
    const auto projection_timestamp = projected->surface_color_data.timestamp();
    const auto old_payload = projected->surface_color_data.image_texture_shared();
    REQUIRE(old_payload);

    // Import textures are persistent model appearance, even on the same object.
    ModelVolume *imported = add_binding_removal_volume(*mapped);
    REQUIRE(imported->surface_color_data.replace_image_texture(
        binding_removal_image(*imported, 0x0000FFFFu, false), imported->mesh().its));
    const auto imported_payload = imported->surface_color_data.image_texture_shared();
    const auto imported_timestamp = imported->surface_color_data.timestamp();
    // A legacy per-volume override belongs to the surviving zone, not the
    // deleted object's default wall assignment.
    ModelVolume *overridden = add_binding_removal_volume(*mapped);
    overridden->config.set("wall_filament", int(surviving_id));
    REQUIRE(overridden->surface_color_data.replace_image_texture(
        binding_removal_image(*overridden, 0x00FF00FFu, true), overridden->mesh().its));
    const auto override_payload = overridden->surface_color_data.image_texture_shared();
    ModelVolume *negative_wall = add_binding_removal_volume(*mapped);
    negative_wall->config.set("wall_filament", -1);
    REQUIRE(negative_wall->surface_color_data.replace_image_texture(
        binding_removal_image(*negative_wall, 0xFFFF00FFu, true), negative_wall->mesh().its));
    const auto negative_payload = negative_wall->surface_color_data.image_texture_shared();
    const auto negative_timestamp = negative_wall->surface_color_data.timestamp();
    ModelVolume *modifier = mapped->add_volume(make_cube(2, 2, 2), ModelVolumeType::PARAMETER_MODIFIER);
    REQUIRE(modifier->surface_color_data.replace_image_texture(
        binding_removal_image(*modifier, 0xFFFF00FFu, true), modifier->mesh().its));
    const auto modifier_payload = modifier->surface_color_data.image_texture_shared();
    const auto modifier_timestamp = modifier->surface_color_data.timestamp();

    ModelVolume *rgba_volume = add_binding_removal_volume(*mapped);
    RgbaFacetsData rgba;
    rgba.triangles_to_split.push_back({0, 0, 0});
    rgba.bitstream = {false, false, false, false};
    rgba.colors_rgba = {0x336699FFu};
    REQUIRE(rgba_volume->surface_color_data.replace_rgba_facets(rgba, rgba_volume->mesh().its));
    const auto rgba_timestamp = rgba_volume->surface_color_data.timestamp();
    ModelVolume *vertex_volume = add_binding_removal_volume(*mapped);
    VertexColorData vertices;
    vertices.colors_rgba.resize(vertex_volume->mesh().its.vertices.size(), 0x996633FFu);
    REQUIRE(vertex_volume->surface_color_data.replace_vertex_colors(vertices, vertex_volume->mesh().its));
    const auto vertex_timestamp = vertex_volume->surface_color_data.timestamp();

    // Raw controls have no generated-image provenance and must remain intact.
    ModelVolume *raw_volume = add_binding_removal_volume(*mapped);
    RawAtlasInput raw;
    raw.width = raw.height = 1;
    raw.channels = 2;
    raw.channel_semantics = {"C", "M"};
    raw.bytes = {32, 128};
    raw.triangle_uvs = binding_removal_image(*raw_volume, 0, false).triangle_uvs;
    REQUIRE(raw_volume->surface_color_data.replace_raw_atlas(raw, raw_volume->mesh().its));

    ModelObject *survivor = model.add_object();
    survivor->name = "surviving-projection";
    survivor->config.set("extruder", 1);
    survivor->config.set("wall_filament", int(surviving_id));
    ModelVolume *surviving_image = add_binding_removal_volume(*survivor);
    REQUIRE(surviving_image->surface_color_data.replace_image_texture(
        binding_removal_image(*surviving_image, 0x00FF00FFu, true), surviving_image->mesh().its));
    const auto survivor_payload = surviving_image->surface_color_data.image_texture_shared();
    const auto survivor_timestamp = surviving_image->surface_color_data.timestamp();

    ModelObject *legacy = model.add_object();
    legacy->config.set("extruder", 1);
    ModelVolume *legacy_image = add_binding_removal_volume(*legacy);
    legacy_image->config.set("wall_filament", int(deleted_id));
    REQUIRE(legacy_image->surface_color_data.replace_image_texture(
        binding_removal_image(*legacy_image, 0xFF0000FFu, true), legacy_image->mesh().its));

    const std::vector<std::string> colors{"#00FFFF", "#FF00FF", "#FFFF00"};
    MixedFilamentManager mixed;
    TextureMappingTargetColorResolver worker_before(*mapped, *projected, mixed, colors);
    require_binding_target_rgb(worker_before, SolverColorRGB{{1.f, 0.f, 0.f}});
    // Model/Undo and a second project snapshot share immutable pixels, not the
    // editable active-source selection. Clearing one must not mutate the other.
    const Model snapshot = model;
    CHECK(snapshot.objects.front()->volumes.front()->surface_color_data.image_texture_shared() == old_payload);
    const auto selected = collect_removed_texture_mapping_projections(model, before, after);
    REQUIRE(selected.size() == 2);
    CHECK(std::find(selected.begin(), selected.end(), projected) != selected.end());
    CHECK(std::find(selected.begin(), selected.end(), legacy_image) != selected.end());
    const auto remap = build_texture_mapping_runtime_id_remap(context, before, after);
    REQUIRE(remap.has_value());
    remap_binding_fixture_wall_overrides(model, *remap);
    CHECK(clear_texture_mapping_projected_images(selected) == 2);
    CHECK(clear_texture_mapping_projected_images(selected) == 0);
    CHECK_FALSE(projected->surface_color_data.has_active_source());
    CHECK_FALSE(legacy_image->surface_color_data.has_active_source());
    CHECK(projected->surface_color_data.timestamp() != projection_timestamp);
    CHECK(projected->mmu_segmentation_facets.timestamp() == paint_timestamp);
    CHECK(projected->mmu_segmentation_facets.get_triangle_as_string(0) == painted_triangle);
    CHECK(mapped->config.extruder() == 1);
    CHECK(imported->surface_color_data.image_texture_shared() == imported_payload);
    CHECK(imported->surface_color_data.timestamp() == imported_timestamp);
    CHECK(overridden->surface_color_data.image_texture_shared() == override_payload);
    CHECK(negative_wall->surface_color_data.image_texture_shared() == negative_payload);
    CHECK(negative_wall->surface_color_data.timestamp() == negative_timestamp);
    CHECK(negative_wall->config.opt_int("wall_filament") == -1);
    CHECK(modifier->surface_color_data.image_texture_shared() == modifier_payload);
    CHECK(modifier->surface_color_data.timestamp() == modifier_timestamp);
    REQUIRE(rgba_volume->surface_color_data.rgba_facets());
    CHECK(*rgba_volume->surface_color_data.rgba_facets() == rgba);
    CHECK(rgba_volume->surface_color_data.timestamp() == rgba_timestamp);
    REQUIRE(vertex_volume->surface_color_data.vertex_colors());
    CHECK(*vertex_volume->surface_color_data.vertex_colors() == vertices);
    CHECK(vertex_volume->surface_color_data.timestamp() == vertex_timestamp);
    CHECK(surviving_image->surface_color_data.image_texture_shared() == survivor_payload);
    CHECK(surviving_image->surface_color_data.timestamp() == survivor_timestamp);
    REQUIRE(raw_volume->surface_color_data.raw_atlas());
    CHECK(*raw_volume->surface_color_data.raw_atlas() == raw);

    const SolverColorRGB expected_background = painted_background ?
        SolverColorRGB{{1.f, 0.f, 1.f}} : SolverColorRGB{{0.f, 1.f, 1.f}};
    TextureMappingZone new_zone = deleted_zone;
    new_zone.stable_id = 503;
    REQUIRE(after.try_replace_zones({surviving_zone, new_zone}, context));
    const auto new_id = after.runtime_id_for_stable_id(503);
    REQUIRE(new_id.has_value());
    mapped->config.set("wall_filament", int(*new_id));
    projected->config.set("wall_filament", int(*new_id));
    TextureMappingTargetColorResolver rebound(*mapped, *projected, mixed, colors);
    require_binding_target_rgb(rebound, expected_background);
    require_binding_target_rgb(worker_before, SolverColorRGB{{1.f, 0.f, 0.f}});
    REQUIRE(snapshot.objects.front()->volumes.front()->surface_color_data.image_texture());
    CHECK(*snapshot.objects.front()->volumes.front()->surface_color_data.image_texture() == *old_payload);

    model = snapshot;
    const ModelObject &restored = *model.objects.front();
    CHECK(restored.config.opt_int("wall_filament") == int(deleted_id));
    REQUIRE(restored.volumes.front()->surface_color_data.image_texture());
    CHECK(*restored.volumes.front()->surface_color_data.image_texture() == *old_payload);
    CHECK(restored.volumes.front()->mmu_segmentation_facets.timestamp() == paint_timestamp);
    TextureMappingTargetColorResolver undone(restored, *restored.volumes.front(), mixed, colors);
    require_binding_target_rgb(undone, SolverColorRGB{{1.f, 0.f, 0.f}});
}

TEST_CASE("Reordering or disabling Texture Mapping zones does not erase their projections",
          "[texture_mapping][object-binding][projection-removal]")
{
    const bool disable = GENERATE(false, true);
    CAPTURE(disable);
    const TextureMappingIdContext context{3, 0};
    TextureMappingZone first;
    first.stable_id = 601;
    first.component_ids = {1, 2};
    TextureMappingZone second = first;
    second.stable_id = 602;
    TextureMappingManager before;
    REQUIRE(before.try_replace_zones({first, second}, context));
    Model model;
    for (uint64_t stable_id : {uint64_t(601), uint64_t(602)}) {
        ModelObject *object = model.add_object();
        object->config.set("wall_filament", int(*before.runtime_id_for_stable_id(stable_id)));
        ModelVolume *volume = add_binding_removal_volume(*object);
        REQUIRE(volume->surface_color_data.replace_image_texture(
            binding_removal_image(*volume, 0xFF0000FFu, true), volume->mesh().its));
    }
    const Model snapshot = model;
    TextureMappingManager after = before;
    if (disable) {
        first.enabled = false;
        REQUIRE(after.try_replace_zones({first, second}, context));
    } else {
        REQUIRE(after.try_replace_zones({second, first}, context));
    }
    const auto selected = collect_removed_texture_mapping_projections(model, before, after);
    CHECK(selected.empty());
    CHECK(clear_texture_mapping_projected_images(selected) == 0);
    for (size_t index = 0; index < model.objects.size(); ++index)
        CHECK(model.objects[index]->volumes.front()->surface_color_data.equals(
            snapshot.objects[index]->volumes.front()->surface_color_data));
}

namespace {

void configure_constant_cyan_seam_fixture(BindingFixture &fixture, double radius, double seam_gap_mm)
{
    fixture.object->clear_volumes();
    fixture.object->add_volume(make_cylinder(radius, 2., double(PI) / 90.));
    add_binding_projection(*fixture.object->volumes.front());
    fixture.object->instances.front()->set_offset(Vec3d(20., 20., 0.));
    fixture.object->ensure_on_bed();
    fixture.object->config.set("extruder", 1);
    fixture.object->volumes.front()->config.set("wall_filament", int(fixture.zone_id));
    fixture.config.set("wall_loops", 1);
    fixture.config.set("detect_thin_wall", false);
    fixture.config.set("enable_arc_fitting", false);
    fixture.config.set_key_value("seam_position", new ConfigOptionEnum<SeamPosition>(spAligned));
    fixture.config.set_key_value("seam_gap", new ConfigOptionFloatOrPercent(seam_gap_mm, false));
    fixture.config.set("texture_mapping_min_outer_wall_width", 0.32);
    fixture.config.set("texture_mapping_max_outer_wall_width", 0.95);
    fixture.config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
    // Retain an explicitly enabled legacy setting, rather than relying on a
    // changed default to remove the artificial full-width seam guard.
    fixture.config.set("texture_mapping_definitions", std::string(
        R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"line_width","protect_seams":true,"protect_small_perimeters":true,"protect_top_visible_walls":true},"solver_options":{"dithering_enabled":false}}]})"));
}

struct ConstantTargetExtrusion {
    Vec3d start, end;
    double width;
};

std::vector<ConstantTargetExtrusion> constant_target_external_layer(const GCodeProcessorResult &result,
                                                                  double print_z_mm)
{
    std::vector<ConstantTargetExtrusion> segments;
    for (size_t i = 1; i < result.moves.size(); ++i) {
        const auto &move = result.moves[i];
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f ||
            std::abs(double(move.position.z()) - print_z_mm) > 1e-4)
            continue;
        REQUIRE(move.extruder_id == 1); // The cyan target has no magenta component.
        const Vec3d start = result.moves[i - 1].position.cast<double>();
        const Vec3d end = move.position.cast<double>();
        if ((end - start).norm() <= 1e-6)
            continue;
        segments.push_back({start, end, double(move.width)});
    }
    REQUIRE_FALSE(segments.empty());
    return segments;
}

void collect_constant_target_source(const ExtrusionEntity &entity, const Vec2d &shift,
                                    double print_z_mm, std::vector<ConstantTargetExtrusion> &segments)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            collect_constant_target_source(*child, shift, print_z_mm, segments);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths)
            collect_constant_target_source(path, shift, print_z_mm, segments);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths)
            collect_constant_target_source(path, shift, print_z_mm, segments);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->role() != erExternalPerimeter)
            return;
        for (size_t i = 1; i < path->polyline.points.size(); ++i) {
            const Vec2d a = path->polyline.points[i - 1].cast<double>() * SCALING_FACTOR + shift;
            const Vec2d b = path->polyline.points[i].cast<double>() * SCALING_FACTOR + shift;
            if ((b - a).norm() > 1e-6)
                segments.push_back({Vec3d(a.x(), a.y(), print_z_mm),
                                    Vec3d(b.x(), b.y(), print_z_mm), double(path->width)});
        }
    }
}

std::vector<ConstantTargetExtrusion> constant_target_source_layer(const BindingFixture &fixture,
                                                                double print_z_mm)
{
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &object = *fixture.print.objects().front();
    REQUIRE(object.instances().size() == 1);
    const Vec2d shift = object.instances().front().shift.cast<double>() * SCALING_FACTOR;
    std::vector<ConstantTargetExtrusion> segments;
    for (const Layer *layer : object.layers())
        if (std::abs(layer->print_z - print_z_mm) < 1e-4)
            for (const LayerRegion *region : layer->regions())
                collect_constant_target_source(region->perimeters, shift, print_z_mm, segments);
    REQUIRE_FALSE(segments.empty());
    return segments;
}

std::pair<double, double> constant_target_source_distance_and_width(
    const Vec3d &point, const std::vector<ConstantTargetExtrusion> &source)
{
    double distance = std::numeric_limits<double>::infinity();
    double width = 0.;
    for (const auto &segment : source) {
        const Vec2d a = segment.start.head<2>(), delta = (segment.end - segment.start).head<2>();
        const double t = std::clamp((point.head<2>() - a).dot(delta) / delta.squaredNorm(), 0., 1.);
        const double candidate = (point.head<2>() - a - t * delta).norm();
        if (candidate < distance) {
            distance = candidate;
            width = segment.width;
        }
    }
    return {distance, width};
}
void export_constant_cyan_seam_fixture(BindingFixture &fixture, GCodeProcessorResult &result)
{
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    const auto *zone = fixture.print.texture_mapping_manager().zone_from_stable_id(101);
    REQUIRE(zone != nullptr);
    REQUIRE(zone->sidewall_options.protect_seams);
    REQUIRE(zone->sidewall_options.protect_small_perimeters);
    REQUIRE(zone->sidewall_options.protect_top_visible_walls);
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE_NOTHROW(fixture.print.export_gcode(
        (fixture.directory / "constant-cyan-seam.gcode").string(), &result));
}

} // namespace

TEST_CASE("Mapping reserves its maximum width only while generating outer walls",
          "[texture_mapping][object-binding][mapping-flow][native-slice-repair]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set_key_value("outer_wall_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    fixture.config.set_key_value("initial_layer_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    definitions["zones"][0]["sidewall_options"]["modulation_mode"] = v2 ? "perimeter_path_v2" : "line_width";
    fixture.config.set("texture_mapping_definitions", definitions.dump());
    const PrintObject &printed = fixture.slice();
    REQUIRE(printed.layers().size() >= 2);
    for (size_t index : {size_t(0), size_t(1)}) {
        const Layer &layer = *printed.layers()[index];
        REQUIRE(layer.regions().size() == 1);
        const LayerRegion &region = *layer.regions().front();
        CHECK_FALSE(region.native_slices_repaired);
        // Native slicing/repair must see the configured physical wall width.
        CHECK(region.flow(frExternalPerimeter).width() == Approx(.42).margin(2e-5));
        // Mapping still reserves Wmax for the generated path and inner envelope.
        const auto paths = constant_target_source_layer(fixture, layer.print_z);
        for (const auto &path : paths)
            CHECK(path.width == Approx(.95).margin(2e-5));
    }
}

TEST_CASE("Mapping keeps the native repaired bottom without replacing additional valid slices",
          "[texture_mapping][object-binding][mapping-flow][native-slice-repair][gcode]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set("initial_layer_print_height", .14);
    fixture.config.set("layer_height", .12);
    fixture.config.set_key_value("outer_wall_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    fixture.config.set_key_value("initial_layer_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    fixture.object->clear_volumes();
    indexed_triangle_set tapered = its_make_cylinder(1., 2.);
    for (Vec3f &vertex : tapered.vertices) {
        const float radius = .01f + 2.3f * vertex.z();
        vertex.x() *= radius;
        vertex.y() *= radius;
    }
    ModelVolume *volume = fixture.object->add_volume(TriangleMesh(std::move(tapered)));
    add_binding_projection(*volume);
    fixture.object->ensure_on_bed();
    fixture.object->config.set("wall_filament", 1);
    volume->config.set("wall_filament", 1);
    // At slice_z .07 the radius is .171: native .42 mm walls need repair.
    // At slice_z .20 it is .47: native walls fit, but a Wmax/2 test would
    // incorrectly mark this additional, genuine source slice as empty too.
    struct NativeLayer {
        double slice_z;
        ExPolygons source;
        bool repaired;
    };
    std::vector<NativeLayer> baseline;
    const PrintObject &ordinary = fixture.slice();
    REQUIRE(ordinary.layers().size() > 5);
    for (const Layer *layer : ordinary.layers()) {
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE_FALSE(region.unmodulated_raw_slices.empty());
        baseline.push_back({layer->slice_z, region.unmodulated_raw_slices, region.native_slices_repaired});
    }
    REQUIRE(baseline.front().repaired);
    REQUIRE_FALSE(baseline[1].repaired);
    CHECK(baseline[0].slice_z == Approx(.07).margin(1e-6));
    CHECK(baseline[1].slice_z == Approx(.20).margin(1e-6));
    CHECK(baseline[0].source == baseline[1].source);
    for (size_t index = 1; index < baseline.size(); ++index)
        CHECK_FALSE(baseline[index].repaired);

    fixture.object->config.set("wall_filament", int(fixture.zone_id));
    volume->config.set("wall_filament", int(fixture.zone_id));
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    definitions["zones"][0]["sidewall_options"]["modulation_mode"] = v2 ? "perimeter_path_v2" : "line_width";
    fixture.config.set("texture_mapping_definitions", definitions.dump());
    const PrintObject &mapped = fixture.slice();
    REQUIRE(mapped.layers().size() == baseline.size());
    for (size_t index = 0; index < baseline.size(); ++index) {
        CAPTURE(index);
        const Layer &layer = *mapped.layers()[index];
        REQUIRE(layer.regions().size() == 1);
        const LayerRegion &region = *layer.regions().front();
        CHECK(layer.slice_z == Approx(baseline[index].slice_z).margin(1e-9));
        CHECK(region.native_slices_repaired == baseline[index].repaired);
        CHECK(region.unmodulated_raw_slices == baseline[index].source);
        if (baseline[index].repaired)
            CHECK(region.raw_slices == baseline[index].source);
    }
    const auto bottom_paths = constant_target_source_layer(fixture, mapped.layers().front()->print_z);
    for (const auto &path : bottom_paths)
        CHECK(path.width == Approx(.42).margin(2e-5));
    const LayerRegion &regular = *mapped.layers()[5]->regions().front();
    CHECK_FALSE(regular.native_slices_repaired);
    if (v2)
        CHECK(regular.raw_slices != baseline[5].source);
    const auto regular_paths = constant_target_source_layer(fixture, mapped.layers()[5]->print_z);
    for (const auto &path : regular_paths)
        CHECK(path.width == Approx(.95).margin(2e-5));

    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "native-repaired-bottom.gcode").string(), &result));
    size_t bottom_moves = 0;
    for (const auto &move : result.moves) {
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f ||
            std::abs(double(move.position.z()) - mapped.layers().front()->print_z) > 1e-4)
            continue;
        CHECK(move.extruder_id == 0);
        CHECK(double(move.width) == Approx(.42).margin(2e-4));
        ++bottom_moves;
    }
    CHECK(bottom_moves > 0);
}

TEST_CASE("V2 narrows only an island that cannot fit the mapped maximum wall width",
          "[texture_mapping][object-binding][mapping-flow][native-slice-repair][v2-thin-island]")
{
    BindingFixture fixture(true);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set_key_value("outer_wall_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    fixture.config.set_key_value("initial_layer_line_width", new ConfigOptionFloatsOrPercents({FloatOrPercent{.42, false}}));
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    definitions["zones"][0]["sidewall_options"]["modulation_mode"] = "perimeter_path_v2";
    fixture.config.set("texture_mapping_definitions", definitions.dump());
    fixture.object->clear_volumes();
    TriangleMesh mesh = make_cylinder(6., 2.);
    TriangleMesh small = make_cylinder(.40, 2.);
    small.translate(15.f, 0.f, 0.f);
    mesh.merge(small);
    ModelVolume *volume = fixture.object->add_volume(std::move(mesh));
    add_binding_projection(*volume);
    volume->config.set("wall_filament", int(fixture.zone_id));
    fixture.object->ensure_on_bed();
    const PrintObject &printed = fixture.slice();
    REQUIRE(printed.layers().size() >= 2);
    for (const Layer *layer : printed.layers())
        for (const LayerRegion *region : layer->regions())
            CHECK_FALSE(region->native_slices_repaired);
    const Layer &layer = *printed.layers()[1];
    REQUIRE(layer.regions().size() == 1);
    const LayerRegion &region = *layer.regions().front();
    const ExPolygons &source = region.unmodulated_raw_slices;
    REQUIRE(source.size() == 2);
    const size_t small_index = source[0].area() < source[1].area() ? 0 : 1;
    const auto center = [](const ExPolygon &polygon) {
        BoundingBox bounds;
        for (const Point &point : polygon.contour.points)
            bounds.merge(point);
        return Vec2d((bounds.min.cast<double>() + bounds.max.cast<double>()) * (.5 * SCALING_FACTOR));
    };
    const Vec2d shift = printed.instances().front().shift.cast<double>() * SCALING_FACTOR;
    const Vec2d small_center = center(source[small_index]) + shift;
    const Vec2d wide_center = center(source[1 - small_index]) + shift;
    CHECK(std::find(region.raw_slices.begin(), region.raw_slices.end(), source[small_index]) != region.raw_slices.end());
    size_t small_paths = 0, wide_paths = 0;
    for (const auto &path : constant_target_source_layer(fixture, layer.print_z)) {
        const Vec2d midpoint = .5 * (path.start + path.end).head<2>();
        if ((midpoint - small_center).squaredNorm() < (midpoint - wide_center).squaredNorm()) {
            CHECK(path.width == Approx(.42).margin(2e-5));
            ++small_paths;
        } else {
            CHECK(path.width == Approx(.95).margin(2e-5));
            ++wide_paths;
        }
    }
    CHECK(small_paths > 2);
    CHECK(wide_paths > 8);
}

TEST_CASE("V2 still rejects unmatched source geometry outside native repaired regions",
          "[texture_mapping][object-binding][native-slice-repair][sampling-error]")
{
    BindingFixture fixture(true);
    fixture.object->config.set("extruder", 1);
    fixture.config.set("xy_contour_compensation", .8);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 1);
    PrintObject &printed = *const_cast<PrintObject *>(fixture.print.objects().front());
    REQUIRE_NOTHROW(printed.slice());
    for (const Layer *layer : printed.layers())
        for (const LayerRegion *region : layer->regions())
            CHECK_FALSE(region->native_slices_repaired);
    std::string failure;
    try {
        fixture.print.process();
    } catch (const SlicingError &error) {
        failure = error.what();
    }
    REQUIRE_FALSE(failure.empty());
    CHECK(failure.find("required surface segment was not found") != std::string::npos);
}

TEST_CASE("LineWidth maps constant-color seam endpoints despite the legacy seam protection flag",
          "[texture_mapping][object-binding][gcode][line-width-seam]")
{
    const double seam_gap_mm = GENERATE(0., 0.04);
    CAPTURE(seam_gap_mm);
    BindingFixture fixture;
    configure_constant_cyan_seam_fixture(fixture, 6., seam_gap_mm);
    GCodeProcessorResult result;
    export_constant_cyan_seam_fixture(fixture, result);
    // Layer 1 uses F2. A pure F1 target therefore requests the minimum F2 width.
    // It is below another layer, and its perimeter is too long for small-ring
    // protection. Every segment, including both seam ends, must be modulated.
    const auto segments = constant_target_external_layer(result, 0.4);
    REQUIRE(segments.size() > 32);
    const auto source = constant_target_source_layer(fixture, 0.4);
    for (size_t index = 0; index < segments.size(); ++index) {
        const auto &segment = segments[index];
        CAPTURE(index, segment.start, segment.end, segment.width);
        CHECK(segment.width == Approx(0.32).margin(2e-4));
        // Compare against the generated source wall, including its real
        // variable-width flow, rather than an ideal analytic circle. Check
        // geometry as well as WIDTH tags so a full-width seam spur cannot pass.
        for (const Vec3d &point : {segment.start, segment.end}) {
            const auto nearest = constant_target_source_distance_and_width(point, source);
            const double expected_inset = (0.95 - nearest.second) * 0.5 + (0.95 - 0.32) * 0.5;
            CAPTURE(nearest.first, nearest.second, expected_inset);
            const bool near_seam = index < 2 || index + 2 >= segments.size();
            if (near_seam) {
                // Seam placement splits a copy of this source loop, and the
                // smooth-end common frame can move its two end points slightly.
                // Bound that difference to 10 um and check nearby body agreement;
                // the former hard guard's 0.315 mm outward spur must still fail.
                const Vec3d &body_point = index < 2 ? segments[2].end : segments[segments.size() - 3].start;
                const double body_inset = constant_target_source_distance_and_width(body_point, source).first;
                CHECK(nearest.first == Approx(expected_inset).margin(0.01));
                CHECK(nearest.first == Approx(body_inset).margin(0.01));
            } else {
                // Two degrees per facet plus the G-code writer's 0.001 mm grid.
                CHECK(nearest.first == Approx(expected_inset).margin(0.003));
            }
        }
    }
    // This smooth cylindrical seam can share a mapping frame. Preserve the
    // configured source gap rather than silently closing or enlarging it.
    CHECK((segments.back().end - segments.front().start).head<2>().norm() ==
          Approx(seam_gap_mm).margin(0.002));
}

TEST_CASE("LineWidth still preserves the top-visible wall after removing the hard seam guard",
          "[texture_mapping][object-binding][gcode][line-width-seam][protection]")
{
    BindingFixture fixture;
    configure_constant_cyan_seam_fixture(fixture, 6., 0.04);
    GCodeProcessorResult result;
    export_constant_cyan_seam_fixture(fixture, result);
    const auto interior = constant_target_external_layer(result, 0.4);
    const auto top = constant_target_external_layer(result, 2.);
    for (const auto &segment : interior)
        CHECK(segment.width == Approx(0.32).margin(2e-4));
    for (const auto &segment : top)
        CHECK(segment.width == Approx(0.95).margin(2e-4));
}

TEST_CASE("LineWidth still preserves a small perimeter after removing the hard seam guard",
          "[texture_mapping][object-binding][gcode][line-width-seam][protection]")
{
    BindingFixture fixture;
    configure_constant_cyan_seam_fixture(fixture, 1., 0.04);
    GCodeProcessorResult result;
    export_constant_cyan_seam_fixture(fixture, result);
    // Its centerline circumference is below the existing small-perimeter
    // threshold max(2 mm, 5 * reference width), and this is not the top layer.
    const auto small = constant_target_external_layer(result, 0.4);
    const auto source = constant_target_source_layer(fixture, 0.4);
    for (const auto &segment : small) {
        const auto nearest = constant_target_source_distance_and_width(segment.end, source);
        CHECK(segment.width == Approx(nearest.second).margin(2e-4));
        CHECK(segment.width > 0.9);
        CHECK(nearest.first <= 0.0015);
    }
}


namespace {

ModelVolume *add_binding_target_modifier(BindingFixture &fixture, int target)
{
    ModelVolume *modifier = fixture.object->add_volume(make_cube(6, 12, 2), ModelVolumeType::PARAMETER_MODIFIER);
    modifier->config.set("extruder", target);
    return modifier;
}

void set_binding_target_height_range(BindingFixture &fixture, double lower, double upper, int target)
{
    ModelConfig &range = fixture.object->layer_config_ranges[{lower, upper}];
    // Native range profiles require a layer-height entry even when the only
    // user-facing edit being exercised is the regional material selection.
    range.set("layer_height", fixture.config.opt_float("layer_height"));
    range.set("extruder", target);
}

std::set<unsigned int> sliced_binding_targets(const PrintObject &object)
{
    std::set<unsigned int> targets;
    for (const Layer *layer : object.layers())
        for (const LayerRegion *region : layer->regions())
            if (!region->slices.surfaces.empty())
                targets.insert(region->region().texture_mapping_base_override());
    return targets;
}

void require_bound_target_execution(const BindingFixture &fixture, const PrintObject &object)
{
    for (const Layer *layer : object.layers())
        for (const LayerRegion *region : layer->regions()) {
            CHECK(region->region().config().wall_filament.value == int(fixture.zone_id));
            CHECK(region->region().config().sparse_infill_filament.value == 1);
            CHECK(region->region().config().solid_infill_filament.value == 1);
            const int expected_tool = int(layer->id() % 2);
            if (!region->perimeters.entities.empty())
                check_collection_tool(region->perimeters, expected_tool);
            if (!region->thin_fills.entities.empty())
                check_collection_tool(region->thin_fills, expected_tool);
            if (!region->fills.entities.empty())
                check_collection_tool(region->fills, expected_tool);
        }
    CHECK((object.object_extruders() == std::vector<unsigned int>{0, 1}));
}

} // namespace

TEST_CASE("Texture Mapping target color participates in region identity without becoming a config option",
          "[texture_mapping][object-binding][region-target]")
{
    PrintRegionConfig config;
    PrintRegion ordinary(config);
    PrintRegion same(config, config.hash(), 0, 0);
    PrintRegion cyan(config, config.hash(), 1, 1);
    PrintRegion magenta(config, config.hash(), 2, 2);
    CHECK(ordinary == same);
    CHECK(ordinary.texture_mapping_base_override() == 0);
    CHECK(cyan != ordinary);
    CHECK(cyan != magenta);
    CHECK(cyan.config() == magenta.config());
    CHECK(cyan.config_hash() == magenta.config_hash());
    CHECK(cyan.identity_hash() != magenta.identity_hash());
    CHECK_FALSE(cyan.config().has("texture_mapping_base_override"));
    PrintRegion copied = cyan;
    copied.set_config(config);
    CHECK(copied == cyan);
    copied.config_apply_only(config, {"wall_filament"});
    CHECK(copied.texture_mapping_base_override() == 1);
}

TEST_CASE("Bound height ranges and material modifiers retain distinct target regions and palette routing",
          "[texture_mapping][object-binding][region-target]")
{
    const bool v2 = GENERATE(false, true);
    BindingFixture fixture(v2);
    set_binding_target_height_range(fixture, 0.6, 1.4, 2);
    ModelVolume *modifier = add_binding_target_modifier(fixture, 3);
    unsigned int modifier_target = 3;
    SECTION("Modifier material selection") {}
    SECTION("Modifier material metadata overrides its generic selection") {
        ModelMaterial *material = fixture.model.add_material("regional-mixed-target");
        material->config.set("extruder", int(fixture.mixed_id));
        modifier->set_material_id("regional-mixed-target");
        modifier_target = fixture.mixed_id;
    }
    PrintObject &object = fixture.slice();
    CHECK((sliced_binding_targets(object) == std::set<unsigned int>{0, 2, modifier_target}));
    require_bound_target_execution(fixture, object);

    const PrintObjectRegions *shared = object.shared_regions();
    REQUIRE(shared != nullptr);
    bool overlapping_range = false;
    for (const auto &range : shared->layer_ranges) {
        for (const auto &region : range.volume_regions) {
            if (region.model_volume->id() == modifier->id()) {
                REQUIRE(region.parent >= 0);
                CHECK(region.region->texture_mapping_base_override() == modifier_target);
                if (range.config != nullptr && range.config->option("extruder") != nullptr) {
                    CHECK(shared->layer_ranges.size() > 1);
                    CHECK(range.volume_regions[region.parent].region->texture_mapping_base_override() == 2);
                    overlapping_range = true;
                }
            }
        }
    }
    CHECK(overlapping_range);
}

TEST_CASE("Nested bound modifiers inherit regional targets until a nonzero material selection overrides them",
          "[texture_mapping][object-binding][region-target]")
{
    BindingFixture fixture;
    set_binding_target_height_range(fixture, 0.0, 2.0, 2);
    ModelVolume *outer = add_binding_target_modifier(fixture, 3);
    ModelVolume *inner = fixture.object->add_volume(make_cube(3, 12, 2), ModelVolumeType::PARAMETER_MODIFIER);
    inner->config.set("extruder", 0);
    inner->config.set("wall_loops", 1);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    const PrintObjectRegions *shared = fixture.print.objects().front()->shared_regions();
    REQUIRE(shared != nullptr);
    bool inherited_outer = false;
    for (const auto &range : shared->layer_ranges)
        for (const auto &region : range.volume_regions)
            if (region.model_volume->id() == inner->id() && region.parent >= 0 &&
                range.volume_regions[region.parent].model_volume->id() == outer->id()) {
                CHECK(region.region->texture_mapping_base_override() == 3);
                inherited_outer = true;
            }
    CHECK(inherited_outer);
    inner->config.set("extruder", int(fixture.mixed_id));
    // No geometry has been generated yet; an apply-only edit need only report change.
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) != Print::APPLY_STATUS_UNCHANGED);
    shared = fixture.print.objects().front()->shared_regions();
    REQUIRE(shared != nullptr);
    bool found_inner = false;
    for (const auto &range : shared->layer_ranges)
        for (const auto &region : range.volume_regions)
            if (region.model_volume->id() == inner->id()) {
                CHECK(region.region->texture_mapping_base_override() == fixture.mixed_id);
                found_inner = true;
            }
    CHECK(found_inner);
}

TEST_CASE("Changing or removing a regional target rebuilds bound geometry with identical executable roles",
          "[texture_mapping][object-binding][region-target][incremental]")
{
    const bool v2 = GENERATE(false, true);
    const bool edit_range = GENERATE(false, true);
    BindingFixture fixture(v2);
    ModelVolume *modifier = nullptr;
    if (edit_range)
        set_binding_target_height_range(fixture, 0.6, 1.4, 3);
    else
        modifier = add_binding_target_modifier(fixture, 3);
    PrintObject &initial = fixture.slice();
    CHECK(sliced_binding_targets(initial).count(3) == 1);
    const auto change = [&](int target) {
        if (edit_range)
            fixture.object->layer_config_ranges.begin()->second.set("extruder", target);
        else
            modifier->config.set("extruder", target);
    };
    change(2);
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE(fixture.print.objects().size() == 1);
    CHECK_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
    REQUIRE_NOTHROW(fixture.print.process());
    const PrintObject &changed = *fixture.print.objects().front();
    CHECK(sliced_binding_targets(changed).count(3) == 0);
    CHECK(sliced_binding_targets(changed).count(2) == 1);
    require_bound_target_execution(fixture, changed);
    change(0);
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    const PrintObject &removed = *fixture.print.objects().front();
    CHECK((sliced_binding_targets(removed) == std::set<unsigned int>{0}));
    require_bound_target_execution(fixture, removed);
}

TEST_CASE("Painted and fuzzy children preserve their bound parent regional target",
          "[texture_mapping][object-binding][region-target]")
{
    BindingFixture fixture;
    fixture.paint(3);
    set_binding_target_height_range(fixture, 0.6, 1.4, 2);
    add_binding_target_modifier(fixture, int(fixture.mixed_id));
    ModelVolume &source = *fixture.object->volumes.front();
    TriangleSelector selector(source.mesh());
    selector.set_facet(0, EnforcerBlockerType::FUZZY_SKIN);
    source.fuzzy_skin_facets.set(selector);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    const PrintObjectRegions *shared = fixture.print.objects().front()->shared_regions();
    REQUIRE(shared != nullptr);
    size_t painted = 0, fuzzy = 0;
    for (const auto &range : shared->layer_ranges) {
        for (const auto &child : range.painted_regions) {
            REQUIRE(child.parent >= 0);
            CHECK(child.region->texture_mapping_base_override() ==
                  range.volume_regions[child.parent].region->texture_mapping_base_override());
            ++painted;
        }
        for (const auto &child : range.fuzzy_skin_painted_regions) {
            CHECK(child.region->texture_mapping_base_override() ==
                  child.parent_print_object_region(range)->texture_mapping_base_override());
            ++fuzzy;
        }
    }
    CHECK(painted > 0);
    CHECK(fuzzy > 0);
}

TEST_CASE("Unbound modifiers and height ranges keep ordinary material execution and no Mapping target identity",
          "[texture_mapping][object-binding][region-target]")
{
    BindingFixture fixture;
    fixture.object->config.erase("wall_filament");
    fixture.object->config.set("extruder", 1);
    fixture.object->volumes.front()->config.set("wall_filament", 1);
    set_binding_target_height_range(fixture, 0.0, 2.0, 2);
    add_binding_target_modifier(fixture, 3);
    const PrintObject &printed = fixture.slice();
    const PrintObjectRegions *shared = printed.shared_regions();
    REQUIRE(shared != nullptr);
    std::set<int> wall_materials;
    for (const auto &range : shared->layer_ranges)
        for (const auto &region : range.volume_regions) {
            REQUIRE(region.region != nullptr);
            CHECK(region.region->texture_mapping_base_override() == 0);
        }
    // Layer ranges outside the part retain default metadata but do not print.
    for (const Layer *layer : printed.layers())
        for (const LayerRegion *region : layer->regions())
            if (!region->slices.surfaces.empty())
                wall_materials.insert(region->region().config().wall_filament.value);
    CHECK((wall_materials == std::set<int>{2, 3}));
}


TEST_CASE("Bound object sharing separates height and material target identities",
          "[texture_mapping][object-binding][region-target][sharing]")
{
    const bool v2 = GENERATE(false, true);
    const bool material = GENERATE(false, true);
    BindingFixture fixture(v2);
    if (material) {
        ModelVolume *modifier = add_binding_target_modifier(fixture, 0);
        fixture.model.add_material("sharing-target-a")->config.set("extruder", 2);
        fixture.model.add_material("sharing-target-b")->config.set("extruder", 3);
        modifier->set_material_id("sharing-target-a");
    } else {
        set_binding_target_height_range(fixture, 0., 2., 2);
    }
    ModelObject *second = fixture.model.add_object(*fixture.object);
    second->instances.front()->set_offset(Vec3d(30, 0, 0));
    if (material)
        second->volumes.back()->set_material_id("sharing-target-b");
    else
        second->layer_config_ranges.begin()->second.set("extruder", 3);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 2);
    REQUIRE_NOTHROW(fixture.print.process());
    for (const PrintObject *printed : fixture.print.objects()) {
        const bool is_first = printed->model_object()->id() == fixture.object->id();
        const auto targets = sliced_binding_targets(*printed);
        CAPTURE(v2, material, is_first, targets);
        CHECK(printed->get_shared_object() == nullptr);
        CHECK(targets.count(is_first ? 2 : 3) == 1);
        CHECK(targets.count(is_first ? 3 : 2) == 0);
        require_bound_target_execution(fixture, *printed);
    }
}

TEST_CASE("Bound material ID and shared material color edits rebuild every affected regional target",
          "[texture_mapping][object-binding][region-target][incremental][material]")
{
    const bool v2 = GENERATE(false, true);
    BindingFixture fixture(v2);
    ModelVolume *modifier = add_binding_target_modifier(fixture, 0);
    ModelMaterial *material_a = fixture.model.add_material("incremental-target-a");
    ModelMaterial *material_b = fixture.model.add_material("incremental-target-b");
    material_a->attributes["label"] = "preserve-a";
    material_b->attributes["label"] = "preserve-b";
    material_a->config.set("extruder", 2);
    material_b->config.set("extruder", 3);
    modifier->set_material_id("incremental-target-a");
    ModelObject *second = fixture.model.add_object(*fixture.object);
    second->instances.front()->set_offset(Vec3d(30, 0, 0));

    const auto check_targets = [&](unsigned int first_target, unsigned int second_target) {
        REQUIRE(fixture.print.objects().size() == 2);
        for (const PrintObject *printed : fixture.print.objects()) {
            const bool is_first = printed->model_object()->id() == fixture.object->id();
            const unsigned int expected = is_first ? first_target : second_target;
            const auto targets = sliced_binding_targets(*printed);
            CHECK((targets == (expected == 0 ? std::set<unsigned int>{0} :
                                              std::set<unsigned int>{0, expected})));
            const ModelMaterial *stored = printed->model_object()->volumes.back()->material();
            REQUIRE(stored != nullptr);
            const bool using_a = printed->model_object()->volumes.back()->material_id() == "incremental-target-a";
            CHECK(stored->attributes.at("label") == (using_a ? "preserve-a" : "preserve-b"));
            require_bound_target_execution(fixture, *printed);
        }
        CHECK(material_a->attributes.at("label") == "preserve-a");
        CHECK(material_b->attributes.at("label") == "preserve-b");
    };
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(2, 2);

    // Changing only the material ID must copy the new reference into Print.
    modifier->set_material_id("incremental-target-b");
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(3, 2);

    // A shared material's key can change without touching any volume config.
    material_b->config.set("extruder", 1);
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(1, 2);
    modifier->set_material_id("incremental-target-a");
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(2, 2);
    material_a->config.set("extruder", 3);
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(3, 3);

    // Removing the material color restores the bound object's original base.
    material_a->config.erase("extruder");
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_targets(0, 0);
}


namespace {

void configure_merged_target_fixture(BindingFixture &fixture, int coverage)
{
    fixture.object->config.set("extruder", 1);
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set("precise_outer_wall", false);
    ModelVolume *modifier = fixture.object->add_volume(make_cube(7, 14, 2), ModelVolumeType::PARAMETER_MODIFIER);
    // add_volume centers the mesh and retains its original placement in the
    // volume offset. Translate that placement instead of replacing its center.
    modifier->set_offset(modifier->get_offset() + Vec3d(-1., -1., 0.));
    modifier->config.set("extruder", 2);
    BoundingBoxf3 modifier_bounds;
    for (const Vec3f &vertex : modifier->mesh().its.vertices)
        modifier_bounds.merge(modifier->get_matrix() * vertex.cast<double>());
    REQUIRE(modifier_bounds.min.isApprox(Vec3d(-1., -1., 0.), 1e-8));
    REQUIRE(modifier_bounds.max.isApprox(Vec3d(6., 13., 2.), 1e-8));
    // Both ends of the exported left-wall test window are truly inside the
    // modifier, with a full millimeter of margin beyond the source surface.
    REQUIRE(modifier_bounds.contains(Vec3d(0., 5., 0.3)));
    REQUIRE(modifier_bounds.contains(Vec3d(0., 7., 0.3)));
    REQUIRE_FALSE(modifier_bounds.contains(Vec3d(12., 6., 0.3)));
    if (coverage != 0) {
        ModelVolume &part = *fixture.object->volumes.front();
        REQUIRE(part.surface_color_data.replace_image_texture(
            binding_removal_image(part, coverage == 1 ? 0xFF00FF00u : 0xFF00FFFFu, true), part.mesh().its));
    }
}

void collect_merged_target_paths(const ExtrusionEntity &entity,
                                std::vector<const ExtrusionPath *> &paths, size_t &loops)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            collect_merged_target_paths(*child, paths, loops);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        if (std::any_of(loop->paths.begin(), loop->paths.end(), [](const ExtrusionPath &path) {
                return path.role() == erExternalPerimeter;
            }))
            ++loops;
        for (const ExtrusionPath &path : loop->paths)
            collect_merged_target_paths(path, paths, loops);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multi->paths)
            collect_merged_target_paths(path, paths, loops);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->role() == erExternalPerimeter)
            paths.push_back(path);
    }
}

struct MergedTargetLayer {
    const Layer *layer = nullptr;
    const LayerRegion *owner = nullptr;
    const LayerRegion *modifier = nullptr;
    Point left, right, left_surface, right_surface;
};

MergedTargetLayer require_merged_target_layer(const PrintObject &object, bool v2)
{
    MergedTargetLayer result;
    for (const Layer *layer : object.layers())
        if (layer->id() == 1)
            result.layer = layer;
    REQUIRE(result.layer != nullptr);
    std::vector<const ExtrusionPath *> external_paths;
    size_t loop_count = 0;
    for (const LayerRegion *region : result.layer->regions()) {
        if (region->region().texture_mapping_base_override() == 2 && !region->slices.empty())
            result.modifier = region;
        std::vector<const ExtrusionPath *> paths;
        collect_merged_target_paths(region->perimeters, paths, loop_count);
        if (!paths.empty()) {
            REQUIRE(result.owner == nullptr);
            result.owner = region;
            external_paths = std::move(paths);
        }
    }
    REQUIRE(result.owner != nullptr);
    REQUIRE(result.modifier != nullptr);
    CHECK(result.owner != result.modifier);
    CHECK(result.modifier->perimeters.entities.empty());
    CHECK(const_cast<Layer *>(result.layer)->is_perimeter_compatible(result.owner->region(), result.modifier->region()));
    // A color-only modifier must not turn its interior clipping face into a wall.
    REQUIRE(loop_count == 1);
    REQUIRE_FALSE(external_paths.empty());
    BoundingBox bounds;
    for (const ExtrusionPath *path : external_paths)
        for (const Point &point : path->polyline.points)
            bounds.merge(point);
    const coord_t middle_y = coord_t((int64_t(bounds.min.y()) + int64_t(bounds.max.y())) / 2);
    result.left = Point(bounds.min.x(), middle_y);
    result.right = Point(bounds.max.x(), middle_y);
    BoundingBoxf3 source_bounds;
    for (const ModelVolume *volume : object.model_object()->volumes)
        if (volume->is_model_part()) {
            const Transform3d transform = object.trafo_centered() * volume->get_matrix();
            for (const Vec3f &vertex : volume->mesh().its.vertices)
                source_bounds.merge(transform * vertex.cast<double>());
        }
    const double source_middle_y = 0.5 * (source_bounds.min.y() + source_bounds.max.y());
    result.left_surface = Point::new_scale(source_bounds.min.x(), source_middle_y);
    result.right_surface = Point::new_scale(source_bounds.max.x(), source_middle_y);
    // LineWidth generates the ordinary rectangular source wall before offset;
    // V2 intentionally modulates that outline earlier in the slicing pipeline.
    if (!v2) for (const ExtrusionPath *path : external_paths)
        for (const Point &point : path->polyline.points) {
            const coord_t edge_distance = std::min({std::abs(point.x() - bounds.min.x()),
                std::abs(point.x() - bounds.max.x()), std::abs(point.y() - bounds.min.y()),
                std::abs(point.y() - bounds.max.y())});
            CHECK(unscale<double>(edge_distance) < 0.001);
        }
    return result;
}

TextureMappingOffsetContext merged_target_context(const BindingFixture &fixture, const Layer &layer)
{
    const auto *zone = fixture.print.texture_mapping_manager().zone_from_stable_id(101);
    REQUIRE(zone != nullptr);
    TextureMappingOffsetContext context;
    context.mode = TextureMappingSidewallExecutionMode::LineWidth;
    context.sidewall_options = zone->sidewall_options;
    context.solver_options = zone->solver_options;
    context.active_component_index = 1; // The fixture's second layer executes F2.
    context.layer_index = layer.id();
    context.base_outer_width_mm = fixture.config.opt_float("texture_mapping_max_outer_wall_width");
    context.maximum_outer_width_mm = context.base_outer_width_mm;
    context.minimum_outer_width_mm = fixture.config.opt_float("texture_mapping_min_outer_wall_width");
    context.layer_height_mm = layer.height;
    context.global_strength = fixture.config.opt_float("texture_mapping_global_strength") / 100.;
    for (unsigned int id : zone->component_ids) {
        const auto rgb = resolve_texture_mapping_target_color(id, fixture.print.mixed_filament_manager(),
            fixture.print.config().filament_colour.values);
        REQUIRE(rgb.has_value());
        context.component_colors.push_back(*rgb);
    }
    return context;
}

double merged_target_width(const TextureMappingOffsetContext &context, const Point &point,
                           const TextureMappingRgbSampleResult &weights)
{
    TextureMappingSurfaceSample sample;
    sample.local_point_scaled = point;
    sample.local_position_mm = point.cast<double>() * SCALING_FACTOR;
    sample.world_position_mm = Vec3d(sample.local_position_mm.x(), sample.local_position_mm.y(), 0.3);
    sample.layer_index = context.layer_index;
    const auto inset = texture_mapping_surface_inset_mm(context, sample, weights);
    REQUIRE(inset.has_value());
    return context.maximum_outer_width_mm - *inset;
}

} // namespace

TEST_CASE("Merged outer walls sample spatial modifier targets through transparent image coverage",
          "[texture_mapping][object-binding][region-target][merged-regional-target]")
{
    const int coverage = GENERATE(0, 1, 2); // Default transparent, explicit transparent, opaque image.
    const bool v2 = GENERATE(false, true);
    CAPTURE(coverage, v2);
    BindingFixture fixture(v2);
    configure_merged_target_fixture(fixture, coverage);
    const PrintObject &object = fixture.slice();
    const MergedTargetLayer merged = require_merged_target_layer(object, v2);
    const auto context = merged_target_context(fixture, *merged.layer);
    TextureMappingSurfaceSamplerOptions options;
    options.sampling_resolution_mm = 0.08;
    options.line_width_mm = context.maximum_outer_width_mm;
    TextureMappingSurfaceSampler source(object, *merged.owner, options);
    TextureMappingLineWidthWeightField field(object, *merged.owner, context, options);
    REQUIRE(source.ready());
    REQUIRE(field.ready());
    const SolverColorRGB magenta {{1.f, 0.f, 1.f}}, cyan {{0.f, 1.f, 1.f}};
    const auto left_rgb = source.sample(merged.left_surface), right_rgb = source.sample(merged.right_surface);
    REQUIRE(left_rgb.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(right_rgb.outcome == TextureMappingSampleOutcome::Hit);
    CHECK(left_rgb.rgb == magenta);
    CHECK(right_rgb.rgb == (coverage == 2 ? magenta : cyan));
    const auto left = field.sample(merged.left), right = field.sample(merged.right);
    REQUIRE(left.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(right.outcome == TextureMappingSampleOutcome::Hit);
    REQUIRE(left.component_channels == 2);
    REQUIRE(right.component_channels == 2);
    CHECK(merged_target_width(context, merged.left, left) == Approx(0.95).margin(2e-5));
    CHECK(merged_target_width(context, merged.right, right) == Approx(coverage == 2 ? 0.95 : 0.32).margin(2e-5));
}

TEST_CASE("Exported merged outer walls keep regional color widths without new modifier boundary walls",
          "[texture_mapping][object-binding][region-target][merged-regional-target][gcode]")
{
    const bool opaque = GENERATE(false, true);
    const bool v2 = GENERATE(false, true);
    CAPTURE(opaque, v2);
    BindingFixture fixture(v2);
    configure_merged_target_fixture(fixture, opaque ? 2 : 1);
    const PrintObject &object = fixture.slice();
    const MergedTargetLayer merged = require_merged_target_layer(object, v2);
    REQUIRE(object.instances().size() == 1);
    const Vec2d shift = object.instances().front().shift.cast<double>() * SCALING_FACTOR;
    const Vec2d left = merged.left.cast<double>() * SCALING_FACTOR + shift;
    const Vec2d right = merged.right.cast<double>() * SCALING_FACTOR + shift;
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "merged-regional-target.gcode").string(), &result));
    double left_length = 0., right_length = 0.;
    for (size_t i = 1; i < result.moves.size(); ++i) {
        const auto &move = result.moves[i];
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f ||
            std::abs(double(move.position.z()) - merged.layer->print_z) > 1e-4)
            continue;
        REQUIRE(move.extruder_id == 1);
        const Vec2d a = result.moves[i - 1].position.head<2>().cast<double>();
        const Vec2d b = move.position.head<2>().cast<double>();
        const Vec2d mid = 0.5 * (a + b);
        // Measure the central 6 mm of each straight wall, away from joins and
        // modifier boundaries. Collinear G-code simplification may emit this
        // same coverage as one long move or as many short samples.
        if (std::abs(a.x() - b.x()) > 1e-4)
            continue;
        const double covered = std::max(0.,
            std::min(std::max(a.y(), b.y()), left.y() + 3.) -
            std::max(std::min(a.y(), b.y()), left.y() - 3.));
        if (covered <= 0.)
            continue;
        if (mid.x() < 0.5 * (left.x() + right.x()) - 2.) {
            CHECK(move.width == Approx(0.95).margin(2e-4));
            left_length += covered;
        }
        if (mid.x() > 0.5 * (left.x() + right.x()) + 2.) {
            CHECK(move.width == Approx(v2 || opaque ? 0.95 : 0.32).margin(2e-4));
            right_length += covered;
        }
    }
    CHECK(left_length > 5.);
    CHECK(right_length > 5.);
}

TEST_CASE("Repeated Mapping geometry warnings stay bounded across objects and reslicing",
          "[texture_mapping][object-binding][mapping-warning]")
{
    const bool concurrent = GENERATE(false, true);
    CAPTURE(concurrent);
    BindingFixture fixture(true);
    ModelObject *other = fixture.model.add_object(*fixture.object);
    other->name = "second-warning-object.stl";
    other->instances.front()->set_offset(Vec3d(30., 0., 0.));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 2);

    const auto fallback_id = PrintStateBase::SlicingTextureMappingGeometryFallback;
    const std::string summary =
        "Texture Mapping kept the original sidewall geometry in some areas because the modulated geometry could not be validated.";
    const std::string ordinary = "An unrelated default slicing warning remains visible.";
    const std::string support = "An unrelated support warning remains visible.";
    std::mutex callback_mutex;
    std::vector<PrintBase::SlicingStatus> callbacks;
    PrintObject *active = nullptr;
    bool submitted = false;
    size_t reporting_passes = 0;

    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        if ((status.flags & PrintBase::SlicingStatus::UPDATE_PRINT_OBJECT_STEP_WARNINGS) != 0) {
            std::lock_guard<std::mutex> lock(callback_mutex);
            callbacks.push_back(status);
            return;
        }
        if ((status.flags & PrintBase::SlicingStatus::RELOAD_SCENE) == 0 ||
            active == nullptr || submitted)
            return;
        // slice() starts the real PrintObject milestone before this callback.
        // No test-only access to protected state or substitute warning store.
        if (active->step_state_with_timestamp(posSlice).state != PrintStateBase::STARTED)
            throw std::runtime_error("Warning test did not enter the real slicing milestone");
        submitted = true;
        ++reporting_passes;
        const auto report = [&] {
            active->report_step_warning(posSlice, PrintStateBase::WarningLevel::NON_CRITICAL,
                                               summary, fallback_id);
        };
        if (concurrent) {
            std::mutex failure_mutex;
            std::exception_ptr failure;
            std::vector<std::thread> workers;
            const auto join_workers = [&] {
                for (std::thread &worker : workers)
                    if (worker.joinable())
                        worker.join();
            };
            try {
                for (size_t worker = 0; worker < 4; ++worker)
                    workers.emplace_back([&, worker] {
                        try {
                            for (size_t layer = worker; layer < 175; layer += 4)
                                report();
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(failure_mutex);
                            if (!failure)
                                failure = std::current_exception();
                        }
                    });
            } catch (...) {
                join_workers();
                throw;
            }
            join_workers();
            if (failure)
                std::rethrow_exception(failure);
        } else {
            for (size_t layer = 0; layer < 175; ++layer)
                report();
        }
        // The new category must not suppress default or other typed warnings.
        active->report_step_warning(posSlice, PrintStateBase::WarningLevel::NON_CRITICAL, ordinary);
        active->report_step_warning(posSlice, PrintStateBase::WarningLevel::CRITICAL,
                                           support, PrintStateBase::SlicingNeedSupportOn);
    });

    struct SilenceStatusOnExit {
        Print &print;
        ~SilenceStatusOnExit() { print.set_status_silent(); }
    } silence_status {fixture.print};
    std::vector<ObjectID> object_ids;
    for (const PrintObject *object : fixture.print.objects())
        object_ids.push_back(object->id());
    REQUIRE(object_ids[0] != object_ids[1]);

    const auto check_warnings = [&](const PrintObject &object, size_t expected_callbacks) {
        const auto state = object.step_state_with_warnings(posSlice);
        REQUIRE(state.state == PrintStateBase::DONE);
        REQUIRE(state.warnings.size() == 3);
        for (const auto &warning : state.warnings)
            CHECK(warning.current);
        CHECK(std::count_if(state.warnings.begin(), state.warnings.end(), [&](const auto &warning) {
            return warning.message_id == int(fallback_id) && warning.message == summary &&
                   warning.level == PrintStateBase::WarningLevel::NON_CRITICAL;
        }) == 1);
        CHECK(std::count_if(state.warnings.begin(), state.warnings.end(), [&](const auto &warning) {
            return warning.message_id == 0 && warning.message == ordinary;
        }) == 1);
        CHECK(std::count_if(state.warnings.begin(), state.warnings.end(), [&](const auto &warning) {
            return warning.message_id == int(PrintStateBase::SlicingNeedSupportOn) &&
                   warning.message == support && warning.level == PrintStateBase::WarningLevel::CRITICAL;
        }) == 1);
        std::lock_guard<std::mutex> lock(callback_mutex);
        CHECK(size_t(std::count_if(callbacks.begin(), callbacks.end(), [&](const auto &status) {
            return status.warning_object_id == object.id() && status.warning_step == int(posSlice) &&
                   status.message_type == fallback_id && status.text == summary;
        })) == expected_callbacks);
    };
    const auto slice_all = [&] {
        for (const PrintObject *object : fixture.print.objects()) {
            active = const_cast<PrintObject *>(object);
            submitted = false;
            REQUIRE_NOTHROW(active->slice());
            REQUIRE(submitted);
            REQUIRE_FALSE(active->layers().empty());
            active = nullptr;
        }
    };
    slice_all();
    REQUIRE(reporting_passes == 2);
    for (const PrintObject *object : fixture.print.objects())
        check_warnings(*object, 1);
    REQUIRE(callbacks.size() == 6);

    // Repeated processing of an already-done milestone adds no warnings/events.
    for (const PrintObject *object : fixture.print.objects())
        REQUIRE_NOTHROW(const_cast<PrintObject *>(object)->slice());
    CHECK(reporting_passes == 2);
    CHECK(callbacks.size() == 6);

    // Real config application invalidates the existing objects. The same
    // summary must become current and notify again in the new slicing run.
    fixture.config.set("layer_height", 0.25);
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE(fixture.print.objects().size() == 2);
    for (size_t index = 0; index < object_ids.size(); ++index) {
        const PrintObject &object = *fixture.print.objects()[index];
        REQUIRE(object.id() == object_ids[index]);
        REQUIRE_FALSE(object.is_step_done(posSlice));
        const auto state = object.step_state_with_warnings(posSlice);
        REQUIRE(state.warnings.size() == 3);
        for (const auto &warning : state.warnings)
            CHECK_FALSE(warning.current);
    }
    slice_all();
    CHECK(reporting_passes == 4);
    for (const PrintObject *object : fixture.print.objects())
        check_warnings(*object, 2);
    CHECK(callbacks.size() == 12);
    fixture.print.set_status_silent();
}


TEST_CASE("V2 top protection preserves real ledges without protecting vertical quantization slivers",
          "[texture_mapping][object-binding][v2-top-protection]")
{
    const bool stepped = GENERATE(false, true);
    CAPTURE(stepped);
    BindingFixture fixture(true);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    // Use the ordinary 360-sided primitive. Adjacent slice planes can express
    // its vertical edges with different integer collinear points; that is not
    // a real top-facing ledge and must not suppress the cyan target's inset.
    fixture.object->clear_volumes();
    if (stepped) {
        fixture.object->add_volume(make_cylinder(6., 1.2), ModelVolumeType::MODEL_PART, false, false);
        TriangleMesh upper = make_cylinder(4., 0.8);
        upper.translate(0.f, 0.f, 1.2f);
        fixture.object->add_volume(std::move(upper), ModelVolumeType::MODEL_PART, false, false);
    } else {
        fixture.object->add_volume(make_cylinder(6., 2.), ModelVolumeType::MODEL_PART, false, false);
    }
    fixture.object->ensure_on_bed();
    for (ModelVolume *volume : fixture.object->volumes) {
        volume->config.set("wall_filament", int(fixture.zone_id));
        add_binding_projection(*volume);
        REQUIRE(volume->mmu_segmentation_facets.empty());
    }
    const auto set_top_protection = [&](bool enabled) {
        fixture.config.set("texture_mapping_definitions", std::string(
            R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"perimeter_path_v2","protect_seams":false,"protect_small_perimeters":false,"protect_top_visible_walls":)") +
            (enabled ? "true" : "false") +
            R"(},"solver_options":{"dithering_enabled":false}}]})");
    };
    const auto area_mm2 = [](const ExPolygons &polygons) {
        double area = 0.;
        for (const ExPolygon &polygon : polygons)
            area += polygon.area() * SCALING_FACTOR * SCALING_FACTOR;
        return area;
    };
    struct ProtectedLayer {
        double print_z;
        ExPolygons source;
        ExPolygons mapped;
    };
    std::vector<ProtectedLayer> protected_layers;
    set_top_protection(true);
    const PrintObject &protected_object = fixture.slice();
    REQUIRE(protected_object.layers().size() == 10);
    for (const Layer *layer : protected_object.layers()) {
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE_FALSE(region.unmodulated_raw_slices.empty());
        protected_layers.push_back({layer->print_z, region.unmodulated_raw_slices, region.raw_slices});
    }

    // Same Print, same model/palette/solver: this is the only changed setting.
    set_top_protection(false);
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &unprotected_object = *fixture.print.objects().front();
    REQUIRE(unprotected_object.layers().size() == protected_layers.size());
    size_t inset_interior_layers = 0, genuine_protected_layers = 0;
    for (const Layer *layer : unprotected_object.layers()) {
        const size_t index = layer->id();
        CAPTURE(index, layer->print_z);
        REQUIRE(index < protected_layers.size());
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        const ProtectedLayer &previous = protected_layers[index];
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE_FALSE(region.raw_slices.empty());
        CHECK(layer->print_z == Approx(previous.print_z).margin(1e-9));
        CHECK(region.unmodulated_raw_slices == previous.source);
        const bool real_ledge = stepped && index == 5;
        const bool final_top = index == 9;
        const double source_area = area_mm2(previous.source);
        const double mapped_area = area_mm2(region.raw_slices);
        if (real_ledge || final_top) {
            ++genuine_protected_layers;
            CHECK(layer->print_z == Approx(real_ledge ? 1.2 : 2.).margin(1e-6));
            CHECK(previous.mapped == previous.source);
            CHECK(mapped_area < source_area * .85);
        } else {
            // Compare actual geometry, not only area: a false microscopic top
            // mask used to alter the entire modulation/smoothing near that edge.
            CHECK(previous.mapped == region.raw_slices);
            if (index % 2 == 1) {
                ++inset_interior_layers;
                const double radius = stepped && index > 5 ? 4. : 6.;
                // Cyan has zero magenta visibility on odd layers, requesting a
                // constant .95-.32 = .63 mm inset in perimeter-path mode.
                const double expected_area = source_area * std::pow((radius - .63) / radius, 2.);
                CHECK(mapped_area == Approx(expected_area).margin(.1));
                CHECK(mapped_area < source_area * .85);
            }
        }
    }
    CHECK(inset_interior_layers >= 2);
    CHECK(genuine_protected_layers == (stepped ? 2u : 1u));
}


TEST_CASE("V2 top protection keeps mapping gently shrinking sidewalls",
          "[texture_mapping][object-binding][v2-top-protection]")
{
    BindingFixture fixture(true);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    fixture.object->clear_volumes();
    indexed_triangle_set tapered = its_make_cylinder(6., 2.);
    for (Vec3f &vertex : tapered.vertices) {
        const float radial_scale = 1.f - 0.15f * vertex.z() / 2.f;
        vertex.x() *= radial_scale;
        vertex.y() *= radial_scale;
    }
    ModelVolume *volume = fixture.object->add_volume(TriangleMesh(std::move(tapered)));
    add_binding_projection(*volume);
    volume->config.set("wall_filament", int(fixture.zone_id));
    fixture.object->ensure_on_bed();
    // Like a sphere's upper sidewall, this contour contracts at each layer.
    // The .09 mm retreat is well inside the nominal external-wall centerline,
    // so line-width mode still considers every nonfinal layer covered.
    const auto set_top_protection = [&](bool enabled) {
        fixture.config.set("texture_mapping_definitions", std::string(
            R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"perimeter_path_v2","protect_seams":false,"protect_small_perimeters":false,"protect_top_visible_walls":)") +
            (enabled ? "true" : "false") +
            R"(},"solver_options":{"dithering_enabled":false}}]})");
    };
    struct ProtectedLayer {
        ExPolygons source;
        ExPolygons mapped;
    };
    std::vector<ProtectedLayer> protected_layers;
    set_top_protection(true);
    const PrintObject &protected_object = fixture.slice();
    REQUIRE(protected_object.layers().size() == 10);
    for (const Layer *layer : protected_object.layers()) {
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE_FALSE(region.unmodulated_raw_slices.empty());
        protected_layers.push_back({region.unmodulated_raw_slices, region.raw_slices});
    }

    set_top_protection(false);
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &unprotected_object = *fixture.print.objects().front();
    REQUIRE(unprotected_object.layers().size() == protected_layers.size());
    size_t mapped_sidewall_layers = 0;
    for (const Layer *layer : unprotected_object.layers()) {
        const size_t index = layer->id();
        CAPTURE(index, layer->print_z);
        REQUIRE(index < protected_layers.size());
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        const ProtectedLayer &previous = protected_layers[index];
        CHECK(region.unmodulated_raw_slices == previous.source);
        if (layer->upper_layer == nullptr) {
            CHECK(previous.mapped == previous.source);
            continue;
        }
        // Enabling protection must not erase the image on a covered slope.
        CHECK(previous.mapped == region.raw_slices);
        if (index % 2 == 1) {
            CHECK(previous.mapped != previous.source);
            ++mapped_sidewall_layers;
        }
    }
    CHECK(mapped_sidewall_layers == 4);
}

TEST_CASE("V2 maps the whole constant-color loop despite the legacy fixed-start protection flag",
          "[texture_mapping][object-binding][gcode][v2-seam-protection]")
{
    const bool percentage_gap = GENERATE(false, true);
    CAPTURE(percentage_gap);
    BindingFixture fixture(true);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.);
    if (percentage_gap)
        fixture.config.set_key_value("seam_gap", new ConfigOptionFloatOrPercent(10., true));
    const double expected_gap_mm = percentage_gap ? 0.04 : 0.; // 10% of the 0.4 mm nozzle.
    const auto set_legacy_seam_flag = [&](bool enabled) {
        fixture.config.set("texture_mapping_definitions", std::string(
            R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"perimeter_path_v2","protect_seams":)") +
            (enabled ? "true" : "false") +
            R"(,"protect_small_perimeters":true,"protect_top_visible_walls":true},"solver_options":{"dithering_enabled":false}}]})");
    };
    const auto source_distance_mm = [](const Point &point, const ExPolygon &source) {
        double distance = std::numeric_limits<double>::infinity();
        const Vec2d query = point.cast<double>() * SCALING_FACTOR;
        for (size_t edge = 0; edge < source.contour.points.size(); ++edge) {
            const Vec2d a = source.contour.points[edge].cast<double>() * SCALING_FACTOR;
            const Vec2d b = source.contour.points[(edge + 1) % source.contour.points.size()].cast<double>() * SCALING_FACTOR;
            const Vec2d delta = b - a;
            if (delta.squaredNorm() == 0.)
                continue;
            const double t = std::clamp((query - a).dot(delta) / delta.squaredNorm(), 0., 1.);
            distance = std::min(distance, (query - a - t * delta).norm());
        }
        return distance;
    };
    struct LoopLayer {
        ExPolygons source;
        ExPolygons mapped;
    };
    std::vector<LoopLayer> legacy_layers;
    set_legacy_seam_flag(true);
    GCodeProcessorResult result;
    export_constant_cyan_seam_fixture(fixture, result);
    const PrintObject &legacy_object = *fixture.print.objects().front();
    REQUIRE(legacy_object.layers().size() == 10);
    size_t uniformly_inset_layers = 0;
    for (const Layer *layer : legacy_object.layers()) {
        CAPTURE(layer->id(), layer->print_z);
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE(region.unmodulated_raw_slices.size() == 1);
        REQUIRE(region.raw_slices.size() == 1);
        REQUIRE(region.unmodulated_raw_slices.front().holes.empty());
        REQUIRE(region.raw_slices.front().holes.empty());
        legacy_layers.push_back({region.unmodulated_raw_slices, region.raw_slices});
        if (layer->id() == 9) {
            // Removing the artificial anchor must not disable the real top mask.
            CHECK(region.raw_slices == region.unmodulated_raw_slices);
        } else if (layer->id() % 2 == 1) {
            ++uniformly_inset_layers;
            // F2 has zero visibility for the pure cyan target. Check the whole
            // contour, including the deterministic start, rather than its area:
            // a surviving zero-inset anchor or a faded guard would fail here.
            REQUIRE(region.raw_slices.front().contour.points.size() > 32);
            for (const Point &point : region.raw_slices.front().contour.points) {
                const double distance = source_distance_mm(point, region.unmodulated_raw_slices.front());
                CAPTURE(point, distance);
                CHECK(distance == Approx(0.95 - 0.32).margin(0.003));
            }
        }
    }
    REQUIRE(uniformly_inset_layers == 4);

    const auto emitted = constant_target_external_layer(result, 0.4);
    const auto generated = constant_target_source_layer(fixture, 0.4);
    REQUIRE(emitted.size() > 32);
    for (size_t index = 0; index < emitted.size(); ++index) {
        const auto &segment = emitted[index];
        CAPTURE(index, segment.start, segment.end, segment.width);
        // V2 changes the contour, keeping the normal outer-wall flow width.
        CHECK(segment.width == Approx(0.95).margin(2e-4));
        for (const Vec3d &point : {segment.start, segment.end}) {
            const auto nearest = constant_target_source_distance_and_width(point, generated);
            CHECK(nearest.first <= 0.002);
        }
        if (index != 0)
            CHECK((segment.start - emitted[index - 1].end).norm() <= 1e-4);
    }
    CHECK((emitted.back().end - emitted.front().start).head<2>().norm() ==
          Approx(expected_gap_mm).margin(0.002));

    // Only the obsolete legacy flag changes; there is no explicit seam mask.
    // The same Print must produce exactly the same contours, not merely areas.
    set_legacy_seam_flag(false);
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &unprotected = *fixture.print.objects().front();
    REQUIRE(unprotected.layers().size() == legacy_layers.size());
    for (const Layer *layer : unprotected.layers()) {
        CAPTURE(layer->id(), layer->print_z);
        REQUIRE(layer->id() < legacy_layers.size());
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        CHECK(region.unmodulated_raw_slices == legacy_layers[layer->id()].source);
        CHECK(region.raw_slices == legacy_layers[layer->id()].mapped);
    }
}


TEST_CASE("V2 aligns real extrusion seams independently of color-induced contour angles",
          "[texture_mapping][object-binding][gcode][v2-seam-alignment]")
{
    const SeamPosition seam = GENERATE(spAligned, spAlignedBack);
    const bool pattern = GENERATE(false, true);
    CAPTURE(seam, pattern);
    BindingFixture fixture(true);
    configure_constant_cyan_seam_fixture(fixture, 6., 0.04);
    fixture.object->clear_volumes();
    fixture.object->add_volume(make_cylinder(6., 4.8), ModelVolumeType::MODEL_PART, false, false);
    fixture.object->ensure_on_bed();
    ModelVolume &volume = *fixture.object->volumes.front();
    volume.config.set("wall_filament", int(fixture.zone_id));
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set_key_value("seam_position", new ConfigOptionEnum<SeamPosition>(seam));
    fixture.config.set("precise_outer_wall", false);
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set("texture_mapping_definitions", std::string(
        R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"perimeter_path_v2","protect_seams":true,"protect_small_perimeters":true,"protect_top_visible_walls":true},"solver_options":{"dithering_enabled":false}}]})"));
    if (pattern) {
        // The model remains a vertical circular cylinder. Only the target image
        // creates moving convex/concave candidates on its modulated perimeter.
        ImageTextureData image;
        image.image.width = 256;
        image.image.height = 1;
        image.image.alpha_mode = RgbaRasterAlphaMode::Opaque;
        for (size_t pixel = 0; pixel < 256; ++pixel) {
            const double u = double(pixel) / 255.;
            const double magenta = .5 + .5 * std::cos(6. * double(PI) * u);
            image.image.pixels_rgba.push_back(uint8_t(std::lround(255. * magenta)));
            image.image.pixels_rgba.push_back(uint8_t(std::lround(255. * (1. - magenta))));
            image.image.pixels_rgba.push_back(255);
            image.image.pixels_rgba.push_back(255);
        }
        image.triangle_uvs.resize(volume.mesh().its.indices.size());
        for (size_t triangle = 0; triangle < image.triangle_uvs.size(); ++triangle) {
            SurfaceTriangleUv &uv = image.triangle_uvs[triangle];
            uv.valid = 1;
            for (size_t corner = 0; corner < 3; ++corner) {
                const Vec3f &vertex = volume.mesh().its.vertices[volume.mesh().its.indices[triangle][corner]];
                uv.uv[corner] = Vec2f(float(std::clamp((double(vertex.x()) / 6. + 1.) * .5, 0., 1.)), .5f);
            }
        }
        REQUIRE(volume.surface_color_data.replace_image_texture(std::move(image), volume.mesh().its));
    } else {
        add_binding_projection(volume);
    }
    REQUIRE(volume.mmu_segmentation_facets.empty());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24); // More than one alignment string's minimum six layers.
    REQUIRE(printed.instances().size() == 1);
    const Vec2d shift = printed.instances().front().shift.cast<double>() * SCALING_FACTOR;
    for (const Layer *layer : printed.layers()) {
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE(region.unmodulated_raw_slices.size() == 1);
        REQUIRE(region.raw_slices.size() == 1);
        std::vector<const ExtrusionPath *> paths;
        size_t loops = 0;
        collect_merged_target_paths(region.perimeters, paths, loops);
        REQUIRE(loops == 1);
        REQUIRE_FALSE(paths.empty());
        if (pattern && layer->id() > 0 && layer->id() + 1 < printed.layers().size()) {
            double minimum_radius = std::numeric_limits<double>::infinity(), maximum_radius = 0.;
            for (const Point &point : region.raw_slices.front().contour.points) {
                const double radius = (point.cast<double>() * SCALING_FACTOR).norm();
                minimum_radius = std::min(minimum_radius, radius);
                maximum_radius = std::max(maximum_radius, radius);
            }
            // A silently ignored image would leave a circular contour and could
            // trivially pass the alignment check without exercising this bug.
            CHECK(maximum_radius - minimum_radius > 0.2);
        }
    }
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode(
        (fixture.directory / "v2-alignment.gcode").string(), &result));
    struct ActualSeam {
        Vec3d start = Vec3d::Zero(), end = Vec3d::Zero();
        size_t moves = 0;
        double maximum_discontinuity = 0.;
        double min_width = std::numeric_limits<double>::infinity(), max_width = 0.;
        bool valid_tool = true;
    };
    std::vector<ActualSeam> actual(printed.layers().size());
    bool invalid_layer_id = false;
    for (size_t index = 1; index < result.moves.size(); ++index) {
        const auto &move = result.moves[index];
        // Viewer Seam markers and negative-E wiping do not identify an actual
        // extrusion start. There is one body and no tower or additional island.
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f)
            continue;
        const Vec3d start = result.moves[index - 1].position.cast<double>();
        const Vec3d end = move.position.cast<double>();
        if ((end - start).head<2>().norm() <= 1e-6)
            continue;
        if (move.layer_id >= actual.size()) {
            invalid_layer_id = true;
            continue;
        }
        ActualSeam &entry = actual[move.layer_id];
        if (entry.moves == 0)
            entry.start = start;
        else
            entry.maximum_discontinuity = std::max(entry.maximum_discontinuity, (entry.end - start).norm());
        entry.end = end;
        ++entry.moves;
        entry.min_width = std::min(entry.min_width, double(move.width));
        entry.max_width = std::max(entry.max_width, double(move.width));
        entry.valid_tool &= move.extruder_id == move.layer_id % 2;
    }
    REQUIRE_FALSE(invalid_layer_id);
    std::vector<double> source_angles;
    double maximum_adjacent_jump_degrees = 0.;
    for (size_t index = 1; index + 1 < actual.size(); ++index) {
        CAPTURE(index);
        const ActualSeam &entry = actual[index];
        REQUIRE(entry.moves > 32);
        CHECK(entry.valid_tool);
        CHECK(entry.maximum_discontinuity <= 1e-4);
        CHECK(entry.min_width == Approx(.95).margin(2e-4));
        CHECK(entry.max_width == Approx(.95).margin(2e-4));
        CHECK((entry.end - entry.start).head<2>().norm() == Approx(.04).margin(.005));
        const LayerRegion &region = *printed.layers()[index]->regions().front();
        const Polygon &source = region.unmodulated_raw_slices.front().contour;
        const Vec2d query = entry.start.head<2>() - shift;
        double distance = std::numeric_limits<double>::infinity();
        Vec2d projected = Vec2d::Zero();
        BoundingBox bounds;
        for (const Point &point : source.points)
            bounds.merge(point);
        for (size_t edge = 0; edge < source.points.size(); ++edge) {
            const Vec2d a = source.points[edge].cast<double>() * SCALING_FACTOR;
            const Vec2d b = source.points[(edge + 1) % source.points.size()].cast<double>() * SCALING_FACTOR;
            const Vec2d delta = b - a;
            if (delta.squaredNorm() == 0.)
                continue;
            const double t = std::clamp((query - a).dot(delta) / delta.squaredNorm(), 0., 1.);
            const Vec2d candidate = a + t * delta;
            const double candidate_distance = (query - candidate).norm();
            if (candidate_distance < distance) {
                distance = candidate_distance;
                projected = candidate;
            }
        }
        REQUIRE(std::isfinite(distance));
        const Vec2d center = (bounds.min.cast<double>() + bounds.max.cast<double>()) * (.5 * SCALING_FACTOR);
        const double angle = std::atan2(projected.y() - center.y(), projected.x() - center.x()) * 180. / double(PI);
        if (!source_angles.empty())
            maximum_adjacent_jump_degrees = std::max(maximum_adjacent_jump_degrees,
                std::abs(std::remainder(angle - source_angles.back(), 360.)));
        source_angles.push_back(angle);
        if (seam == spAlignedBack)
            CHECK(projected.y() > center.y());
        // The seam must still split the actual modulated wall; using the old
        // reference contour for the physical extrusion would not be a fix.
        const auto generated = constant_target_source_layer(fixture, printed.layers()[index]->print_z);
        CHECK(constant_target_source_distance_and_width(entry.start, generated).first <= .002);
    }
    REQUIRE(source_angles.size() == 22);
    std::sort(source_angles.begin(), source_angles.end());
    double largest_empty_arc = 0.;
    for (size_t index = 0; index < source_angles.size(); ++index) {
        const double next = index + 1 < source_angles.size() ? source_angles[index + 1] : source_angles.front() + 360.;
        largest_empty_arc = std::max(largest_empty_arc, next - source_angles[index]);
    }
    const double covering_arc_degrees = 360. - largest_empty_arc;
    CAPTURE(covering_arc_degrees, maximum_adjacent_jump_degrees);
    // The unchanged-source prototype measured <=3.44 degrees total and <=2.54
    // degrees per layer. The former color-driven candidates gave >10 / >9.
    CHECK(covering_arc_degrees < 5.);
    CHECK(maximum_adjacent_jump_degrees < 4.);
}


namespace {

TriangleMesh v2_seam_annulus(double outer, double inner, double height, double top_scale = 1.)
{
    // A closed annulus allows an independent pillar inside its empty hole;
    // a negative volume would incorrectly remove that pillar as well.
    indexed_triangle_set mesh;
    constexpr int sides = 180;
    for (int i = 0; i < sides; ++i) {
        const double angle = 2. * double(PI) * double(i) / sides;
        for (const auto &rz : {std::make_pair(outer, 0.), std::make_pair(outer * top_scale, height),
                               std::make_pair(inner, 0.), std::make_pair(inner * top_scale, height)})
            mesh.vertices.emplace_back(float(std::cos(angle) * rz.first), float(std::sin(angle) * rz.first), float(rz.second));
    }
    for (int i = 0; i < sides; ++i) {
        const int a = 4 * i, b = 4 * ((i + 1) % sides);
        for (const Vec3i32 &face : {Vec3i32(a,b,b+1), Vec3i32(a,b+1,a+1), Vec3i32(a+2,a+3,b+3), Vec3i32(a+2,b+3,b+2),
                                  Vec3i32(a+1,b+1,b+3), Vec3i32(a+1,b+3,a+3), Vec3i32(a,b+2,b), Vec3i32(a,a+2,b+2)})
            mesh.indices.push_back(face);
    }
    return TriangleMesh(std::move(mesh));
}

void configure_v2_multi_ring_fixture(BindingFixture &fixture)
{
    configure_constant_cyan_seam_fixture(fixture, 6., .04);
    fixture.object->clear_volumes();
    fixture.object->instances.front()->set_offset(Vec3d(40., 40., 0.));
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    fixture.config.set("precise_outer_wall", false);
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set("texture_mapping_definitions", std::string(
        R"({"schema":1,"zones":[{"uid":101,"enabled":true,"components":{"component_ids":[1,2]},"sidewall_options":{"modulation_mode":"perimeter_path_v2","protect_seams":true,"protect_small_perimeters":true,"protect_top_visible_walls":true},"solver_options":{"dithering_enabled":false}}]})"));
}

void add_v2_seam_pattern(ModelVolume &volume)
{
    const BoundingBoxf3 bounds = volume.mesh().bounding_box();
    ImageTextureData image;
    image.image.width = 256;
    image.image.height = 1;
    image.image.alpha_mode = RgbaRasterAlphaMode::Opaque;
    for (size_t pixel = 0; pixel < 256; ++pixel) {
        const double magenta = .5 + .5 * std::cos(6. * double(PI) * double(pixel) / 255.);
        for (uint8_t channel : {uint8_t(std::lround(255. * magenta)), uint8_t(std::lround(255. * (1. - magenta))), uint8_t(255), uint8_t(255)})
            image.image.pixels_rgba.push_back(channel);
    }
    image.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (size_t triangle = 0; triangle < image.triangle_uvs.size(); ++triangle) {
        SurfaceTriangleUv &uv = image.triangle_uvs[triangle];
        uv.valid = 1;
        for (size_t corner = 0; corner < 3; ++corner) {
            const Vec3f &vertex = volume.mesh().its.vertices[volume.mesh().its.indices[triangle][corner]];
            uv.uv[corner] = Vec2f(float(std::clamp((double(vertex.x()) - bounds.min.x()) / bounds.size().x(), 0., 1.)), .5f);
        }
    }
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(image), volume.mesh().its));
}

struct V2PhysicalRing {
    Polygon source;
    Vec2d center;
    bool hole;
};

std::vector<V2PhysicalRing> v2_physical_rings(const LayerRegion &region)
{
    std::vector<V2PhysicalRing> rings;
    const auto append = [&](const Polygon &polygon, bool hole) {
        BoundingBox box;
        for (const Point &point : polygon.points)
            box.merge(point);
        rings.push_back({polygon, (box.min.cast<double>() + box.max.cast<double>()) * (.5 * SCALING_FACTOR), hole});
    };
    for (const ExPolygon &island : region.unmodulated_raw_slices) {
        append(island.contour, false);
        for (const Polygon &hole : island.holes)
            append(hole, true);
    }
    std::sort(rings.begin(), rings.end(), [](const V2PhysicalRing &a, const V2PhysicalRing &b) {
        if (std::abs(a.center.x() - b.center.x()) > .01) return a.center.x() < b.center.x();
        if (std::abs(a.center.y() - b.center.y()) > .01) return a.center.y() < b.center.y();
        return a.hole < b.hole;
    });
    return rings;
}

double v2_source_ring_distance(const Vec2d &query, const Polygon &ring)
{
    double distance = std::numeric_limits<double>::infinity();
    for (size_t edge = 0; edge < ring.points.size(); ++edge) {
        const Vec2d a = ring.points[edge].cast<double>() * SCALING_FACTOR;
        const Vec2d b = ring.points[(edge + 1) % ring.points.size()].cast<double>() * SCALING_FACTOR;
        const Vec2d delta = b - a;
        if (delta.squaredNorm() > 0.)
            distance = std::min(distance, (query - a - std::clamp((query - a).dot(delta) / delta.squaredNorm(), 0., 1.) * delta).norm());
    }
    return distance;
}

} // namespace

namespace {

void collect_v2_seam_loops(const ExtrusionEntity &entity, std::vector<const ExtrusionLoop *> &loops)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            collect_v2_seam_loops(*child, loops);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        loops.push_back(loop);
    }
}

} // namespace

TEST_CASE("V2 aligns actual seams across fully overhanging component layers",
          "[texture_mapping][object-binding][gcode][v2-overhang-seam]")
{
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    fixture.config.set("detect_overhang_wall", true);
    indexed_triangle_set mesh = make_cylinder(6., 4.8).its;
    for (Vec3f &point : mesh.vertices) {
        const double scale = 1. + double(point.z()) / 6.;
        point.x() = float(point.x() * scale);
        point.y() = float(point.y() * scale);
    }
    ModelVolume *volume = fixture.object->add_volume(TriangleMesh(std::move(mesh)), ModelVolumeType::MODEL_PART, false, false);
    volume->config.set("wall_filament", int(fixture.zone_id));
    add_binding_projection(*volume);
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24);
    REQUIRE(printed.instances().size() == 1);
    const Vec2d shift = printed.instances().front().shift.cast<double>() * SCALING_FACTOR;

    // The cone expands by .2 mm per layer. A full-width component following
    // an inset component grows by .2 + (.95 - .32) = .83 mm, exceeding the
    // .95/2 + .4/2 = .675 mm threshold for full overhang. The next narrow ring
    // remains supported. Source rings stay concentric without a topology break.
    std::vector<bool> entirely_overhanging(printed.layers().size());
    size_t overhanging_layers = 0, ordinary_layers = 0;
    std::vector<Vec2d> centers;
    std::vector<double> mapped_insets;
    for (const Layer *layer : printed.layers()) {
        CAPTURE(layer->id());
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        REQUIRE(region.raw_slices.size() == 1);
        const auto rings = v2_physical_rings(region);
        REQUIRE(rings.size() == 1);
        centers.push_back(rings.front().center);
        const double source_radius = std::sqrt(rings.front().source.area() * SCALING_FACTOR * SCALING_FACTOR / double(PI));
        const double mapped_radius = std::sqrt(region.raw_slices.front().contour.area() * SCALING_FACTOR * SCALING_FACTOR / double(PI));
        mapped_insets.push_back(source_radius - mapped_radius);
        std::vector<const ExtrusionLoop *> loops;
        collect_v2_seam_loops(region.perimeters, loops);
        REQUIRE(loops.size() == 1);
        REQUIRE_FALSE(loops.front()->paths.empty());
        entirely_overhanging[layer->id()] = std::all_of(loops.front()->paths.begin(), loops.front()->paths.end(),
            [](const ExtrusionPath &path) { return path.role() == erOverhangPerimeter; });
        overhanging_layers += entirely_overhanging[layer->id()];
        ordinary_layers += std::any_of(loops.front()->paths.begin(), loops.front()->paths.end(),
            [](const ExtrusionPath &path) { return path.role() == erExternalPerimeter; });
    }
    REQUIRE(overhanging_layers >= 8);
    REQUIRE(ordinary_layers >= 8);
    // Measure the modulation relative to each original layer, so the cone's
    // geometric growth cannot satisfy this check on its own.
    CHECK(*std::max_element(mapped_insets.begin(), mapped_insets.end()) -
          *std::min_element(mapped_insets.begin(), mapped_insets.end()) > .4);

    SeamPlacer seams;
    REQUIRE_NOTHROW(seams.init(fixture.print, [] {}));
    const auto &layers = seams.m_seam_per_object.at(&printed).layers;
    REQUIRE(layers.size() == printed.layers().size());
    std::optional<size_t> track;
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        CAPTURE(layer, entirely_overhanging[layer]);
        REQUIRE(layers[layer].perimeters.size() == 1);
        const auto &perimeter = layers[layer].perimeters.front();
        REQUIRE(perimeter.v2_reference.has_value());
        REQUIRE(perimeter.v2_track_id.has_value());
        if (!track)
            track = perimeter.v2_track_id;
        CHECK(perimeter.v2_track_id == track);
    }

    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "v2-overhang-seams.gcode").string(), &result));
    struct ActualRing {
        Vec3d start = Vec3d::Zero(), end = Vec3d::Zero();
        size_t moves = 0, overhang_moves = 0;
        double discontinuity = 0.;
    };
    std::vector<ActualRing> actual(printed.layers().size());
    for (size_t index = 1; index < result.moves.size(); ++index) {
        const auto &move = result.moves[index];
        // The actual continuous ring includes both roles. Preview Seam markers
        // may be absent and cannot serve as evidence that printing is aligned.
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            (move.extrusion_role != erExternalPerimeter && move.extrusion_role != erOverhangPerimeter) ||
            move.delta_extruder <= 0.f)
            continue;
        const Vec3d start = result.moves[index - 1].position.cast<double>(), end = move.position.cast<double>();
        if ((end - start).head<2>().norm() <= 1e-6)
            continue;
        REQUIRE(move.layer_id < actual.size());
        ActualRing &entry = actual[move.layer_id];
        if (entry.moves == 0)
            entry.start = start;
        else
            entry.discontinuity = std::max(entry.discontinuity, (entry.end - start).norm());
        entry.end = end;
        ++entry.moves;
        entry.overhang_moves += move.extrusion_role == erOverhangPerimeter;
        CHECK(move.extruder_id == move.layer_id % 2);
    }
    std::vector<double> angles;
    double maximum_jump = 0.;
    for (size_t layer = 1; layer + 1 < actual.size(); ++layer) {
        CAPTURE(layer, entirely_overhanging[layer]);
        const ActualRing &entry = actual[layer];
        REQUIRE(entry.moves > 24);
        CHECK(entry.discontinuity <= 1e-4);
        CHECK((entry.end - entry.start).head<2>().norm() == Approx(.04).margin(.005));
        if (entirely_overhanging[layer])
            CHECK(entry.overhang_moves == entry.moves);
        const Vec2d relative = entry.start.head<2>() - shift - centers[layer];
        const double angle = std::atan2(relative.y(), relative.x()) * 180. / double(PI);
        if (!angles.empty())
            maximum_jump = std::max(maximum_jump, std::abs(std::remainder(angle - angles.back(), 360.)));
        angles.push_back(angle);
    }
    REQUIRE(angles.size() == 22);
    std::sort(angles.begin(), angles.end());
    double largest_empty_arc = 0.;
    for (size_t index = 0; index < angles.size(); ++index) {
        const double next = index + 1 < angles.size() ? angles[index + 1] : angles.front() + 360.;
        largest_empty_arc = std::max(largest_empty_arc, next - angles[index]);
    }
    const double covering_arc = 360. - largest_empty_arc;
    CAPTURE(covering_arc, maximum_jump);
    CHECK(covering_arc < 5.);
    CHECK(maximum_jump < 4.);
}

TEST_CASE("V2 does not mistake fully overhanging inner walls for external reference rings",
          "[texture_mapping][object-binding][v2-overhang-seam]")
{
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    fixture.config.set("detect_overhang_wall", true);
    fixture.config.set("wall_loops", 3);
    TriangleMesh body = make_cylinder(3., 2.4);
    TriangleMesh ledge = make_cylinder(6., 2.4);
    ledge.translate(0., 0., 2.4);
    body.merge(ledge);
    ModelVolume *volume = fixture.object->add_volume(std::move(body), ModelVolumeType::MODEL_PART, false, false);
    volume->config.set("wall_filament", int(fixture.zone_id));
    add_binding_projection(*volume);
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24);
    // At this real outward ledge, both the external wall and the two internal
    // concentric walls are entirely unsupported. Extrusion role alone cannot
    // tell them apart; identify the true outside independently by geometry.
    const Layer &ledge_layer = *printed.layers()[12];
    REQUIRE(ledge_layer.print_z == Approx(2.6));
    REQUIRE(ledge_layer.regions().size() == 1);
    const LayerRegion &region = *ledge_layer.regions().front();
    REQUIRE(region.perimeter_path_modulation_v2_applied);
    std::vector<const ExtrusionLoop *> loops;
    collect_v2_seam_loops(region.perimeters, loops);
    REQUIRE(loops.size() == 3);
    std::sort(loops.begin(), loops.end(), [](const ExtrusionLoop *a, const ExtrusionLoop *b) {
        return std::abs(a->polygon().area()) > std::abs(b->polygon().area());
    });
    for (size_t loop = 0; loop < loops.size(); ++loop) {
        CAPTURE(loop);
        REQUIRE_FALSE(loops[loop]->paths.empty());
        REQUIRE(std::all_of(loops[loop]->paths.begin(), loops[loop]->paths.end(),
            [](const ExtrusionPath &path) { return path.role() == erOverhangPerimeter; }));
        CHECK(loops[loop]->external_perimeter_reference_width.has_value() == (loop == 0));
    }
    SeamPlacer seams;
    REQUIRE_NOTHROW(seams.init(fixture.print, [] {}));
    const auto &perimeters = seams.m_seam_per_object.at(&printed).layers[ledge_layer.id()].perimeters;
    REQUIRE(perimeters.size() == 1);
    REQUIRE(perimeters.front().v2_reference.has_value());
    // Exactly the real external loop is represented, not an inner ring or a
    // concatenated polygon assembled from all three overhang loops.
    CHECK(std::abs(perimeters.front().v2_reference->actual.area()) * SCALING_FACTOR * SCALING_FACTOR ==
          Approx(std::abs(loops.front()->polygon().area()) * SCALING_FACTOR * SCALING_FACTOR).margin(.001));
}

TEST_CASE("V2 aligns actual seams on neighboring islands holes and tapered rings",
          "[texture_mapping][object-binding][gcode][v2-multi-ring-seam]")
{
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    size_t expected_rings = 0;
    SECTION("Neighboring solid pillars with a slowly shrinking second island") {
        for (double center_x : {-7., 7.}) {
            indexed_triangle_set mesh = make_cylinder(6., 4.8).its;
            for (Vec3f &point : mesh.vertices) {
                const double scale = center_x > 0. ? 1. - .4 / 6. * double(point.z()) / 4.8 : 1.;
                point.x() = float(point.x() * scale + center_x);
                point.y() = float(point.y() * scale);
            }
            fixture.object->add_volume(TriangleMesh(std::move(mesh)), ModelVolumeType::MODEL_PART, false, false);
        }
        expected_rings = 2;
    }
    SECTION("Neighboring annuli with a slowly shrinking second island") {
        TriangleMesh left = v2_seam_annulus(6., 2.5, 4.8);
        TriangleMesh right = v2_seam_annulus(6., 2.5, 4.8, 5.6 / 6.);
        left.translate(-7., 0., 0.);
        right.translate(7., 0., 0.);
        fixture.object->add_volume(std::move(left), ModelVolumeType::MODEL_PART, false, false);
        fixture.object->add_volume(std::move(right), ModelVolumeType::MODEL_PART, false, false);
        expected_rings = 4;
    }
    SECTION("Independent material island nested inside another island's hole") {
        fixture.object->add_volume(v2_seam_annulus(14., 10., 4.8), ModelVolumeType::MODEL_PART, false, false);
        TriangleMesh pillar = make_cylinder(4., 4.8);
        pillar.translate(1.5, 0., 0.);
        fixture.object->add_volume(std::move(pillar), ModelVolumeType::MODEL_PART, false, false);
        expected_rings = 3;
    }
    TriangleMesh composite;
    for (const ModelVolume *volume : fixture.object->volumes)
        composite.merge(volume->mesh());
    fixture.object->clear_volumes();
    fixture.object->add_volume(std::move(composite), ModelVolumeType::MODEL_PART, false, false);
    for (ModelVolume *volume : fixture.object->volumes) {
        volume->config.set("wall_filament", int(fixture.zone_id));
        add_v2_seam_pattern(*volume);
    }
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24);
    REQUIRE(printed.instances().size() == 1);
    const Vec2d shift = printed.instances().front().shift.cast<double>() * SCALING_FACTOR;
    std::vector<std::vector<V2PhysicalRing>> physical;
    for (const Layer *layer : printed.layers()) {
        REQUIRE(layer->regions().size() == 1);
        const LayerRegion &region = *layer->regions().front();
        REQUIRE(region.perimeter_path_modulation_v2_applied);
        physical.push_back(v2_physical_rings(region));
        CAPTURE(layer->id(), physical.back().size(), expected_rings);
        std::ostringstream description;
        for (const auto &ring : physical.back()) description << " center=" << ring.center << " hole=" << ring.hole << " area=" << ring.source.area() * SCALING_FACTOR * SCALING_FACTOR;
        INFO(description.str());
        REQUIRE(physical.back().size() == expected_rings);
    }
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "v2-multi-ring.gcode").string(), &result));
    struct ActualRing {
        Vec3d start = Vec3d::Zero(), end = Vec3d::Zero();
        size_t moves = 0;
        double maximum_discontinuity = 0.;
        bool valid_tool = true;
    };
    std::vector<std::vector<ActualRing>> actual(24, std::vector<ActualRing>(expected_rings));
    for (size_t index = 1; index < result.moves.size(); ++index) {
        const auto &move = result.moves[index];
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f)
            continue;
        const Vec3d start = result.moves[index - 1].position.cast<double>(), end = move.position.cast<double>();
        if ((end - start).head<2>().norm() <= 1e-6) continue;
        REQUIRE(move.layer_id < physical.size());
        const auto &rings = physical[move.layer_id];
        const Vec2d middle = .5 * (start + end).head<2>() - shift;
        size_t nearest = 0;
        double distance = std::numeric_limits<double>::infinity(), next_distance = distance;
        for (size_t ring = 0; ring < rings.size(); ++ring) {
            const double candidate = v2_source_ring_distance(middle, rings[ring].source);
            if (candidate < distance) {
                next_distance = distance; nearest = ring; distance = candidate;
            } else next_distance = std::min(next_distance, candidate);
        }
        // Associate real moves by source boundary distance, independently of
        // emission order or internal seam IDs; nearby and nested rings coexist.
        REQUIRE(next_distance - distance > .4);
        ActualRing &entry = actual[move.layer_id][nearest];
        if (entry.moves == 0) entry.start = start;
        else entry.maximum_discontinuity = std::max(entry.maximum_discontinuity, (entry.end - start).norm());
        entry.end = end;
        ++entry.moves;
        entry.valid_tool &= move.extruder_id == move.layer_id % 2;
        CHECK(double(move.width) == Approx(.95).margin(2e-4));
    }
    size_t modulated_rings = 0;
    for (size_t ring = 0; ring < expected_rings; ++ring) {
        std::vector<double> angles;
        double maximum_jump = 0.;
        bool has_real_modulation = false;
        for (size_t layer = 1; layer + 1 < actual.size(); ++layer) {
            CAPTURE(ring, layer, physical[layer][ring].hole);
            const ActualRing &entry = actual[layer][ring];
            REQUIRE(entry.moves > 24);
            CHECK(entry.valid_tool);
            CHECK(entry.maximum_discontinuity <= 1e-4);
            CHECK((entry.end - entry.start).head<2>().norm() == Approx(.04).margin(.005));
            const Vec2d local = entry.start.head<2>() - shift;
            const Vec2d relative = local - physical[layer][ring].center;
            const double angle = std::atan2(relative.y(), relative.x()) * 180. / double(PI);
            if (!angles.empty()) maximum_jump = std::max(maximum_jump, std::abs(std::remainder(angle - angles.back(), 360.)));
            angles.push_back(angle);
            const auto generated = constant_target_source_layer(fixture, printed.layers()[layer]->print_z);
            CHECK(constant_target_source_distance_and_width(entry.start, generated).first <= .002);
            for (const auto &segment : generated) {
                const Vec2d point = segment.start.head<2>() - shift;
                if ((point - physical[layer][ring].center).norm() < 15. &&
                    v2_source_ring_distance(point, physical[layer][ring].source) < 1.2)
                    has_real_modulation |= v2_source_ring_distance(point, physical[layer][ring].source) > .65;
            }
        }
        REQUIRE(angles.size() == 22);
        std::sort(angles.begin(), angles.end());
        double largest_empty_arc = 0.;
        for (size_t i = 0; i < angles.size(); ++i) {
            const double next = i + 1 < angles.size() ? angles[i + 1] : angles.front() + 360.;
            largest_empty_arc = std::max(largest_empty_arc, next - angles[i]);
        }
        const double covering_arc = 360. - largest_empty_arc;
        CAPTURE(ring, covering_arc, maximum_jump);
        CHECK(covering_arc < 5.);
        CHECK(maximum_jump < 4.);
        modulated_rings += has_real_modulation;
    }
    CHECK(modulated_rings > 0);
}

TEST_CASE("V2 ends only the affected alignment tracks at real island splits and merges",
          "[texture_mapping][object-binding][v2-multi-ring-topology]")
{
    const bool merge = GENERATE(false, true);
    CAPTURE(merge);
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    for (double center_x : {-3.75, 3.75}) {
        indexed_triangle_set mesh = make_cylinder(merge ? 2.5 : 5., 6.4).its;
        for (Vec3f &point : mesh.vertices) {
            const double top_scale = merge ? 2. : .5;
            const double scale = 1. + (top_scale - 1.) * double(point.z()) / 6.4;
            point.x() = float(point.x() * scale + center_x);
            point.y() = float(point.y() * scale);
        }
        fixture.object->add_volume(TriangleMesh(std::move(mesh)), ModelVolumeType::MODEL_PART, false, false);
    }
    TriangleMesh stable = make_cylinder(4., 6.4);
    stable.translate(20., 0., 0.);
    fixture.object->add_volume(std::move(stable), ModelVolumeType::MODEL_PART, false, false);
    TriangleMesh composite;
    for (const ModelVolume *volume : fixture.object->volumes)
        composite.merge(volume->mesh());
    fixture.object->clear_volumes();
    fixture.object->add_volume(std::move(composite), ModelVolumeType::MODEL_PART, false, false);
    for (ModelVolume *volume : fixture.object->volumes) {
        volume->config.set("wall_filament", int(fixture.zone_id));
        add_v2_seam_pattern(*volume);
    }
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 32);
    const auto first_rings = v2_physical_rings(*printed.layers().front()->regions().front());
    const auto last_rings = v2_physical_rings(*printed.layers().back()->regions().front());
    REQUIRE(first_rings.size() == (merge ? 3 : 2));
    REQUIRE(last_rings.size() == (merge ? 2 : 3));
    const double stable_x = first_rings.back().center.x();
    SeamPlacer seams;
    REQUIRE_NOTHROW(seams.init(fixture.print, [] {}));
    REQUIRE(seams.m_seam_per_object.count(&printed) == 1);
    const auto &layers = seams.m_seam_per_object.at(&printed).layers;
    REQUIRE(layers.size() == 32);
    std::optional<size_t> stable_track;
    std::set<size_t> previous_moving;
    size_t topology_events = 0, local_fallback_layers = 0;
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        CAPTURE(layer);
        std::set<size_t> moving, unique;
        size_t stable_count = 0;
        bool local_fallback = false;
        for (const auto &perimeter : layers[layer].perimeters) {
            if (!perimeter.v2_reference.has_value()) {
                // A fallback may carry a reserved nonreference track marker.
                local_fallback = true;
                continue;
            }
            REQUIRE(perimeter.v2_track_id.has_value());
            REQUIRE(unique.insert(*perimeter.v2_track_id).second);
            BoundingBox bounds;
            for (const Point &point : perimeter.v2_reference->reference.points)
                bounds.merge(point);
            const double center_x = .5 * double(bounds.min.x() + bounds.max.x()) * SCALING_FACTOR;
            if (std::abs(center_x - stable_x) < .1) {
                ++stable_count;
                if (!stable_track) stable_track = perimeter.v2_track_id;
                CHECK(perimeter.v2_track_id == stable_track);
            } else moving.insert(*perimeter.v2_track_id);
        }
        // A topology change near the touching cones must not discard the
        // unrelated cylinder's reference or borrow its alignment track.
        REQUIRE(stable_count == 1);
        local_fallback_layers += local_fallback;
        if (!previous_moving.empty() && !moving.empty() && previous_moving.size() != moving.size()) {
            ++topology_events;
            for (size_t track : moving)
                CHECK(previous_moving.count(track) == 0);
        }
        if (!moving.empty()) previous_moving = std::move(moving);
    }
    CHECK(topology_events >= 1);
    // The varying inset separates/joins the actual cones earlier/later than
    // their original centerlines on some layers, exercising local ambiguity.
    CHECK(local_fallback_layers > 0);
}

TEST_CASE("V2 keeps per-ring references when Classic narrows only a small island's flow",
          "[texture_mapping][object-binding][gcode][v2-multi-ring-flow]")
{
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    TriangleMesh mesh = make_cylinder(6., 4.8);
    indexed_triangle_set narrow = make_cylinder(.72, 4.8).its;
    for (Vec3f &point : narrow.vertices) {
        const double scale = 1. - .04 / .72 * double(point.z()) / 4.8;
        point.x() = float(point.x() * scale + 15.);
        point.y() = float(point.y() * scale);
    }
    mesh.merge(TriangleMesh(std::move(narrow)));
    ModelVolume *volume = fixture.object->add_volume(std::move(mesh), ModelVolumeType::MODEL_PART, false, false);
    volume->config.set("wall_filament", int(fixture.zone_id));
    add_v2_seam_pattern(*volume);
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24);
    const Vec2d shift = printed.instances().front().shift.cast<double>() * SCALING_FACTOR;
    std::vector<std::vector<V2PhysicalRing>> rings;
    for (const Layer *layer : printed.layers()) {
        REQUIRE(layer->regions().size() == 1);
        rings.push_back(v2_physical_rings(*layer->regions().front()));
        REQUIRE(rings.back().size() == 2);
    }
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "v2-mixed-flow.gcode").string(), &result));
    struct Ring {
        size_t moves = 0;
        Vec3d start = Vec3d::Zero(), end = Vec3d::Zero();
        double min_width = std::numeric_limits<double>::infinity(), max_width = 0., discontinuity = 0.;
    };
    std::vector<std::array<Ring, 2>> actual(24);
    for (size_t index = 1; index < result.moves.size(); ++index) {
        const auto &move = result.moves[index];
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f) continue;
        const Vec3d start = result.moves[index - 1].position.cast<double>(), end = move.position.cast<double>();
        if ((end - start).head<2>().norm() <= 1e-6) continue;
        REQUIRE(move.layer_id < rings.size());
        const Vec2d local = .5 * (start + end).head<2>() - shift;
        const size_t identity = v2_source_ring_distance(local, rings[move.layer_id][0].source) <
                                v2_source_ring_distance(local, rings[move.layer_id][1].source) ? 0 : 1;
        Ring &ring = actual[move.layer_id][identity];
        if (ring.moves == 0) ring.start = start;
        else ring.discontinuity = std::max(ring.discontinuity, (ring.end - start).norm());
        ring.end = end;
        ++ring.moves;
        ring.min_width = std::min(ring.min_width, double(move.width));
        ring.max_width = std::max(ring.max_width, double(move.width));
        CHECK(move.extruder_id == move.layer_id % 2);
    }
    for (size_t layer = 1; layer + 1 < actual.size(); ++layer) {
        CAPTURE(layer);
        for (const Ring &ring : actual[layer]) {
            REQUIRE(ring.moves >= 3);
            CHECK(ring.discontinuity <= 1e-4);
            CHECK((ring.end - ring.start).head<2>().norm() == Approx(.04).margin(.005));
            CHECK(ring.max_width == Approx(ring.min_width).margin(2e-4));
        }
        CHECK(actual[layer][0].min_width == Approx(.95).margin(2e-4));
        CHECK(actual[layer][1].min_width > .3);
        CHECK(actual[layer][1].max_width < actual[layer][0].min_width - .02);
    }
    for (size_t ring = 0; ring < 2; ++ring) {
        std::vector<double> angles;
        double maximum_jump = 0.;
        for (size_t layer = 1; layer + 1 < actual.size(); ++layer) {
            const Vec2d relative = actual[layer][ring].start.head<2>() - shift - rings[layer][ring].center;
            const double angle = std::atan2(relative.y(), relative.x()) * 180. / double(PI);
            if (!angles.empty()) maximum_jump = std::max(maximum_jump, std::abs(std::remainder(angle - angles.back(), 360.)));
            angles.push_back(angle);
        }
        std::sort(angles.begin(), angles.end());
        double largest_empty_arc = 0.;
        for (size_t index = 0; index < angles.size(); ++index) {
            const double next = index + 1 < angles.size() ? angles[index + 1] : angles.front() + 360.;
            largest_empty_arc = std::max(largest_empty_arc, next - angles[index]);
        }
        const double covering_arc = 360. - largest_empty_arc;
        CAPTURE(ring, covering_arc, maximum_jump);
        CHECK(covering_arc < 5.);
        CHECK(maximum_jump < 4.);
    }
    SeamPlacer seams;
    REQUIRE_NOTHROW(seams.init(fixture.print, [] {}));
    const auto &layers = seams.m_seam_per_object.at(&printed).layers;
    std::array<std::optional<size_t>, 2> tracks;
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        CAPTURE(layer);
        REQUIRE(layers[layer].perimeters.size() == 2);
        std::set<size_t> unique;
        for (const auto &perimeter : layers[layer].perimeters) {
            REQUIRE(perimeter.v2_reference.has_value());
            REQUIRE(perimeter.v2_track_id.has_value());
            const Polygon &reference = perimeter.v2_reference->reference;
            const Vec2d query = reference.points.front().cast<double>() * SCALING_FACTOR;
            const size_t identity = v2_source_ring_distance(query, rings[layer][0].source) <
                                    v2_source_ring_distance(query, rings[layer][1].source) ? 0 : 1;
            if (!tracks[identity]) tracks[identity] = perimeter.v2_track_id;
            CHECK(perimeter.v2_track_id == tracks[identity]);
            CHECK(unique.insert(*perimeter.v2_track_id).second);
        }
    }
}

TEST_CASE("V2 restarts the parent track when one raw split child cannot generate a closed wall", "[texture_mapping][object-binding][v2-multi-ring-topology][v2-partial-split]")
{
    BindingFixture fixture(true);
    configure_v2_multi_ring_fixture(fixture);
    fixture.object->config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(0.));
    TriangleMesh body = make_cube(8., 3., 2.4);
    body.translate(-4., -1.5, 0.);
    TriangleMesh first = make_cylinder(1., 2.4);
    first.translate(-2., 0., 2.4);
    body.merge(first);
    // This real raw island is too small for a closed extrusion at the configured flow.
    TriangleMesh second = make_cylinder(.08, 2.4);
    second.translate(2., 0., 2.4);
    body.merge(second);
    TriangleMesh stable = make_cylinder(3., 4.8);
    stable.translate(12., 0., 0.);
    body.merge(stable);
    ModelVolume *volume = fixture.object->add_volume(std::move(body), ModelVolumeType::MODEL_PART, false, false);
    volume->config.set("wall_filament", int(fixture.zone_id));
    add_binding_projection(*volume);
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    fixture.print.apply(fixture.model, fixture.config);
    fixture.print.process();
    const PrintObject &printed = *fixture.print.objects().front();
    REQUIRE(printed.layers().size() == 24);
    REQUIRE(printed.layers().front()->regions().size() == 1);
    REQUIRE(printed.layers().back()->regions().size() == 1);
    REQUIRE(printed.layers().front()->regions().front()->unmodulated_raw_slices.size() == 2);
    REQUIRE(printed.layers().back()->regions().front()->unmodulated_raw_slices.size() == 3);
    SeamPlacer seams;
    seams.init(fixture.print, [] {});
    const auto &layers = seams.m_seam_per_object.at(&printed).layers;
    std::optional<size_t> stable_track, lower_track, upper_track;
    for (size_t layer = 0; layer < layers.size(); ++layer) {
        CAPTURE(layer);
        REQUIRE(layers[layer].perimeters.size() == 2);
        std::vector<const SeamPlacerImpl::Perimeter *> sorted;
        for (const auto &perimeter : layers[layer].perimeters) {
            REQUIRE(perimeter.v2_reference.has_value());
            REQUIRE(perimeter.v2_track_id.has_value());
            sorted.push_back(&perimeter);
        }
        const auto center_x = [](const SeamPlacerImpl::Perimeter *perimeter) {
            BoundingBox box;
            for (const Point &point : perimeter->v2_reference->reference.points) box.merge(point);
            return double(box.min.x() + box.max.x());
        };
        std::sort(sorted.begin(), sorted.end(), [&](const auto *a, const auto *b) { return center_x(a) < center_x(b); });
        if (!stable_track) stable_track = sorted[1]->v2_track_id;
        CHECK(sorted[1]->v2_track_id == stable_track);
        if (printed.layers()[layer]->print_z < 2.4 + .001) {
            if (!lower_track) lower_track = sorted[0]->v2_track_id;
            CHECK(sorted[0]->v2_track_id == lower_track);
        } else {
            REQUIRE(lower_track.has_value());
            CHECK(*sorted[0]->v2_track_id != *lower_track);
            if (!upper_track) upper_track = sorted[0]->v2_track_id;
            CHECK(sorted[0]->v2_track_id == upper_track);
        }
    }
    REQUIRE(upper_track.has_value());
}

namespace {

struct PrepareBodyPaletteFixture {
    const std::vector<std::string> colors {
        "#00FFFF", "#003399", "#FFFF00", "#FF0000", "#FFAA88", "#0000FF"
    };
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    MixedFilamentManager mixed;
    TextureMappingManager texture;
    Model model;
    ModelObject *object = nullptr;
    unsigned int zone_id = 0;

    PrepareBodyPaletteFixture()
    {
        config.set_key_value("filament_diameter", new ConfigOptionFloats(std::vector<double>(6, 1.75)));
        config.set_key_value("filament_colour", new ConfigOptionStrings(colors));
        config.set_key_value("filament_type", new ConfigOptionStrings(std::vector<std::string>(6, "PLA")));
        config.set_key_value("filament_soluble", new ConfigOptionBools(std::vector<unsigned char>(6, 0)));
        config.set_key_value("filament_is_support", new ConfigOptionBools(std::vector<unsigned char>(6, 0)));
        config.set("single_extruder_multi_material", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts(std::vector<int>(6, 1)));
        config.set_key_value("filament_map_2", new ConfigOptionInts(std::vector<int>(6, 0)));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.07}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(36, 0.0)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(12, 0.0)));
        config.set("wall_filament", 0);
        config.set("sparse_infill_filament", 0);
        config.set("solid_infill_filament", 0);
        config.set("enable_prime_tower", false);
        config.set("enable_support", false);
        config.set("raft_layers", 0);
        config.set("enforce_support_layers", 0);
        config.set("layer_height", 0.2);
        config.set("initial_layer_print_height", 0.2);
        mixed.add_custom_filament(1, 2, 50, colors);
        config.set("mixed_filament_definitions", mixed.serialize_custom_entries());
        TextureMappingZone zone;
        zone.stable_id = 101;
        zone.component_ids = {3, 4, 5, 6};
        REQUIRE(texture.try_replace_zones({zone}, texture_mapping_id_context(6, mixed)));
        REQUIRE(texture.runtime_id_for_stable_id(101).has_value());
        zone_id = *texture.runtime_id_for_stable_id(101);
        config.set("texture_mapping_definitions", texture.serialize_definitions());
        object = model.add_object();
        object->name = "prepare-mapping-inventory.stl";
        object->add_volume(make_cube(4, 4, 1));
        add_binding_projection(*object->volumes.front());
        object->add_instance();
        object->ensure_on_bed();
        object->config.set("extruder", 1);
    }

    std::vector<unsigned int> body() const
    {
        return collect_object_body_runtime_filaments(*object, config, texture);
    }

    std::vector<unsigned int> physical() const
    {
        const auto resolved = resolve_runtime_filament_candidates(body(), 6, mixed, texture);
        REQUIRE(resolved.complete());
        return resolved.physical_ids_1based;
    }
};

} // namespace

TEST_CASE("Prepare body inventory expands stable and legacy Mapping palettes instead of target colors",
          "[texture_mapping][object-binding][prepare-body-palette]")
{
    const bool legacy = GENERATE(false, true);
    const int target = GENERATE(1, 7); // F1 or FullSpectrum F1/F2, outside palette F3..F6.
    CAPTURE(legacy, target);
    PrepareBodyPaletteFixture fixture;
    fixture.object->config.set("extruder", target);
    if (legacy)
        fixture.object->config.set("wall_filament", int(fixture.zone_id));
    else {
        REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(101)));
        fixture.object->config.set("wall_filament", 2);
    }
    // Paint, volume overrides and height ranges remain regional target colors.
    ModelVolume *part = fixture.object->volumes.front();
    part->config.set("extruder", 2);
    TriangleSelector selector(part->mesh());
    for (size_t triangle = 0; triangle < part->mesh().its.indices.size(); ++triangle)
        selector.set_facet(int(triangle), static_cast<EnforcerBlockerType>(7));
    part->mmu_segmentation_facets.set(selector);
    fixture.object->layer_config_ranges[{0.2, 0.6}].set("extruder", 2);
    CHECK((fixture.body() == std::vector<unsigned int>{fixture.zone_id}));
    CHECK((fixture.physical() == std::vector<unsigned int>{3, 4, 5, 6}));
    CHECK(fixture.object->config.opt_int("extruder") == target);
    CHECK(fixture.object->config.opt_int("wall_filament") == int(legacy ? fixture.zone_id : 2));
}

TEST_CASE("Prepare body inventory preserves ordinary single and FullSpectrum tools",
          "[texture_mapping][object-binding][prepare-body-palette]")
{
    PrepareBodyPaletteFixture fixture;
    SECTION("Ordinary single-color object") {
        CHECK((fixture.body() == std::vector<unsigned int>{1}));
        CHECK((fixture.physical() == std::vector<unsigned int>{1}));
    }
    SECTION("Ordinary FullSpectrum object") {
        fixture.object->config.set("extruder", 7);
        CHECK((fixture.body() == std::vector<unsigned int>{7}));
        CHECK((fixture.physical() == std::vector<unsigned int>{1, 2}));
    }
    SECTION("Inactive role assignments do not invent material usage") {
        fixture.config.set("wall_loops", 0);
        fixture.config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
        fixture.config.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.0));
        fixture.config.set("top_shell_layers", 0);
        fixture.config.set("bottom_shell_layers", 0);
        fixture.config.set("wall_filament", 3);
        fixture.config.set("sparse_infill_filament", 4);
        fixture.config.set("solid_infill_filament", 5);
        CHECK((fixture.body() == std::vector<unsigned int>{1}));
    }
}

TEST_CASE("Prepare body inventory keeps ordinary material and range overrides but excludes nonbody volumes",
          "[texture_mapping][object-binding][prepare-body-palette]")
{
    PrepareBodyPaletteFixture fixture;
    fixture.object->config.set("wall_filament", 2);
    ModelVolume *modifier = fixture.object->add_volume(make_cube(2, 2, 1), ModelVolumeType::PARAMETER_MODIFIER);
    modifier->config.set("extruder", 3);
    fixture.model.add_material("inventory-material")->config.set("extruder", 4);
    modifier->set_material_id("inventory-material");
    fixture.object->layer_config_ranges[{0.2, 0.6}].set("extruder", 5);
    for (const ModelVolumeType type : {ModelVolumeType::NEGATIVE_VOLUME, ModelVolumeType::SUPPORT_ENFORCER}) {
        ModelVolume *nonbody = fixture.object->add_volume(make_cube(1, 1, 1), type);
        nonbody->config.set("extruder", 6);
        nonbody->config.set("wall_filament", 6);
    }
    CHECK((fixture.body() == std::vector<unsigned int>{1, 2, 3, 4, 5}));
    CHECK((fixture.physical() == std::vector<unsigned int>{1, 2, 3, 4, 5}));
}

TEST_CASE("Shared Mapping body inventory leaves support and current-plate custom tools independent",
          "[texture_mapping][object-binding][prepare-body-palette][inventory-scope]")
{
    const int independent = GENERATE(0, 1, 2, 3);
    CAPTURE(independent);
    PrepareBodyPaletteFixture fixture;
    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(101)));
    std::set<unsigned int> expected {3, 4, 5, 6};
    if ((independent & 1) != 0) {
        fixture.config.set("enable_support", true);
        fixture.config.set("support_filament", 2);
        fixture.config.set("support_interface_filament", 2);
        expected.insert(2);
    }
    if ((independent & 2) != 0) {
        auto &events = fixture.model.plates_custom_gcodes[0];
        events.mode = CustomGCode::Mode::MultiExtruder;
        events.gcodes.push_back({0.4, CustomGCode::Type::ToolChange, 1, "", ""});
        expected.insert(1);
    }
    CHECK((fixture.body() == std::vector<unsigned int>{fixture.zone_id}));
    Print print;
    print.set_status_silent();
    print.set_no_check_flag(false);
    REQUIRE_NOTHROW(print.apply(fixture.model, fixture.config));
    CHECK(print.configured_physical_extruders() == expected);
}

TEST_CASE("Prepare inventory does not pull tools from nonprintable objects or another plate custom schedule",
          "[texture_mapping][object-binding][prepare-body-palette][inventory-scope]")
{
    PrepareBodyPaletteFixture fixture;
    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(101)));
    ModelObject *hidden = fixture.model.add_object();
    hidden->name = "nonprintable-inventory.stl";
    hidden->add_volume(make_cube(2, 2, 1));
    hidden->add_instance()->printable = false;
    hidden->config.set("extruder", 2);
    auto &other_plate = fixture.model.plates_custom_gcodes[1];
    other_plate.mode = CustomGCode::Mode::MultiExtruder;
    other_plate.gcodes.push_back({0.4, CustomGCode::Type::ToolChange, 1, "", ""});
    Print print;
    print.set_status_silent();
    print.set_no_check_flag(false);
    REQUIRE_NOTHROW(print.apply(fixture.model, fixture.config));
    REQUIRE(print.objects().size() == 1);
    CHECK((print.configured_physical_extruders() == std::set<unsigned int>{3, 4, 5, 6}));
}
namespace {
TextureMappingManager scoped_mapping_zones(bool first_v2 = false)
{
    TextureMappingZone first;
    first.stable_id = 101;
    first.component_ids = {1, 2};
    TextureMappingZone second = first;
    second.stable_id = 202;
    second.component_ids = {2, 3};
    first.sidewall_options.modulation_mode = first_v2 ? TextureMappingModulationMode::PerimeterPathV2 :
                                                                     TextureMappingModulationMode::LineWidth;
    second.sidewall_options.modulation_mode = first_v2 ? TextureMappingModulationMode::LineWidth :
                                                                      TextureMappingModulationMode::PerimeterPathV2;
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({first, second}, {3, 1}));
    return manager;
}

void use_scoped_mapping_zone(BindingFixture &fixture, const TextureMappingManager &manager, uint64_t stable_id)
{
    fixture.config.set("texture_mapping_definitions", manager.serialize_definitions());
    fixture.object->config.erase("wall_filament");
    fixture.object->volumes.front()->config.erase("wall_filament");
    fixture.object->config.set("extruder", 1);
    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, stable_id));
    fixture.object->volumes.front()->set_mesh(make_cube(6, 6, 1));
    fixture.object->ensure_on_bed();
}

struct MappingCompletionSnapshot {
    const PrintObject *object = nullptr;
    const Layer *first_layer = nullptr;
    size_t layers = 0;
    PrintStateBase::TimeStamp slice = 0, perimeters = 0, gcode = 0;
};

MappingCompletionSnapshot mapping_completion(const Print &print)
{
    REQUIRE(print.objects().size() == 1);
    const PrintObject *object = print.objects().front();
    REQUIRE(object->is_step_done(posSlice));
    REQUIRE(object->is_step_done(posPerimeters));
    REQUIRE(print.is_step_done(psGCodeExport));
    REQUIRE_FALSE(object->layers().empty());
    return {object, object->layers().front(), object->layers().size(),
            object->step_state_with_timestamp(posSlice).timestamp,
            object->step_state_with_timestamp(posPerimeters).timestamp,
            print.step_state_with_timestamp(psGCodeExport).timestamp};
}

MappingCompletionSnapshot complete_scoped_mapping(BindingFixture &fixture, const std::string &name)
{
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    GCodeProcessorResult gcode;
    const auto output = fixture.directory / (name + ".gcode");
    REQUIRE_NOTHROW(fixture.print.export_gcode(output.string(), &gcode));
    REQUIRE_NOTHROW(fixture.print.wait_for_gcode_write());
    REQUIRE(boost::filesystem::exists(output));
    REQUIRE(std::any_of(gcode.moves.begin(), gcode.moves.end(), [](const auto &move) {
        return (move.type == EMoveType::Extrude || move.type == EMoveType::Extrude_Alter) &&
               is_perimeter(move.extrusion_role);
    }));
    return mapping_completion(fixture.print);
}

void check_mapping_completion_retained(const Print &print, const MappingCompletionSnapshot &before)
{
    REQUIRE(print.objects().size() == 1);
    const PrintObject *object = print.objects().front();
    CHECK(object == before.object);
    CHECK(object->is_step_done(posSlice));
    CHECK(object->is_step_done(posPerimeters));
    CHECK(print.is_step_done(psGCodeExport));
    CHECK(object->step_state_with_timestamp(posSlice).timestamp == before.slice);
    CHECK(object->step_state_with_timestamp(posPerimeters).timestamp == before.perimeters);
    CHECK(print.step_state_with_timestamp(psGCodeExport).timestamp == before.gcode);
    REQUIRE(object->layers().size() == before.layers);
    CHECK(object->layers().front() == before.first_layer);
}

void check_mapping_geometry_invalidated(const Print &print)
{
    REQUIRE(print.objects().size() == 1);
    CHECK_FALSE(print.objects().front()->is_step_done(posSlice));
    CHECK_FALSE(print.objects().front()->is_step_done(posPerimeters));
    CHECK_FALSE(print.is_step_done(psGCodeExport));
}

std::string changed_scoped_mapping_mode(TextureMappingManager &manager, size_t index)
{
    auto zones = manager.zones();
    REQUIRE(index < zones.size());
    auto &mode = zones[index].sidewall_options.modulation_mode;
    mode = mode == TextureMappingModulationMode::LineWidth ? TextureMappingModulationMode::PerimeterPathV2 :
                                                           TextureMappingModulationMode::LineWidth;
    REQUIRE(manager.try_replace_zones(std::move(zones), {3, 1}));
    return manager.serialize_definitions();
}
} // namespace

TEST_CASE("Changing one Mapping zone preserves completed work on another plate and synchronizes its baseline",
          "[texture_mapping][object-binding][mapping-dependency-scope]")
{
    const bool first_v2 = GENERATE(false, true);
    CAPTURE(first_v2);
    auto manager = scoped_mapping_zones(first_v2);
    BindingFixture first, second;
    use_scoped_mapping_zone(first, manager, 101);
    use_scoped_mapping_zone(second, manager, 202);
    complete_scoped_mapping(first, "first-before");
    const auto second_before = complete_scoped_mapping(second, "second-before");

    const auto definitions = changed_scoped_mapping_mode(manager, 0);
    first.config.set("texture_mapping_definitions", definitions);
    second.config.set("texture_mapping_definitions", definitions);
    CHECK(first.print.apply(first.model, first.config) == Print::APPLY_STATUS_INVALIDATED);
    check_mapping_geometry_invalidated(first.print);
    CHECK(second.print.apply(second.model, second.config) != Print::APPLY_STATUS_INVALIDATED);
    check_mapping_completion_retained(second.print, second_before);
    CHECK(second.print.texture_mapping_manager().serialize_definitions() == definitions);
    CHECK(first.print.apply(first.model, first.config) == Print::APPLY_STATUS_UNCHANGED);
    CHECK(second.print.apply(second.model, second.config) == Print::APPLY_STATUS_UNCHANGED);
    check_mapping_completion_retained(second.print, second_before);

    const auto first_after = complete_scoped_mapping(first, "first-after");
    const auto second_definitions = changed_scoped_mapping_mode(manager, 1);
    first.config.set("texture_mapping_definitions", second_definitions);
    second.config.set("texture_mapping_definitions", second_definitions);
    CHECK(first.print.apply(first.model, first.config) != Print::APPLY_STATUS_INVALIDATED);
    check_mapping_completion_retained(first.print, first_after);
    CHECK(second.print.apply(second.model, second.config) == Print::APPLY_STATUS_INVALIDATED);
    check_mapping_geometry_invalidated(second.print);
}

TEST_CASE("Mapping zone edits invalidate every completed plate that shares the edited zone",
          "[texture_mapping][object-binding][mapping-dependency-scope]")
{
    auto manager = scoped_mapping_zones();
    BindingFixture first, second;
    use_scoped_mapping_zone(first, manager, 101);
    use_scoped_mapping_zone(second, manager, 101);
    complete_scoped_mapping(first, "shared-first");
    complete_scoped_mapping(second, "shared-second");
    const auto definitions = changed_scoped_mapping_mode(manager, 0);
    for (BindingFixture *fixture : {&first, &second}) {
        fixture->config.set("texture_mapping_definitions", definitions);
        CHECK(fixture->print.apply(fixture->model, fixture->config) == Print::APPLY_STATUS_INVALIDATED);
        check_mapping_geometry_invalidated(fixture->print);
    }
}

TEST_CASE("Used Mapping palettes namespace edits and global geometry controls still invalidate completed work",
          "[texture_mapping][object-binding][mapping-dependency-scope]")
{
    const int edit = GENERATE(0, 1, 2, 3, 4, 5);
    CAPTURE(edit);
    auto manager = scoped_mapping_zones();
    BindingFixture fixture;
    use_scoped_mapping_zone(fixture, manager, 101);
    complete_scoped_mapping(fixture, "dependency-before");
    auto zones = manager.zones();
    if (edit == 0) zones.front().component_ids = {2, 3};
    if (edit == 1) std::reverse(zones.begin(), zones.end());
    if (edit == 2) {
        TextureMappingZone extra = zones.back();
        extra.stable_id = 303;
        zones.push_back(extra);
    }
    if (edit <= 2) {
        REQUIRE(manager.try_replace_zones(std::move(zones), {3, 1}));
        fixture.config.set("texture_mapping_definitions", manager.serialize_definitions());
    }
    if (edit == 3) fixture.config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(65.0));
    if (edit == 4) fixture.config.set("texture_mapping_max_outer_wall_width", 0.8);
    if (edit == 5) fixture.config.set("texture_mapping_min_outer_wall_width", 0.28);
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    check_mapping_geometry_invalidated(fixture.print);
}

TEST_CASE("Mapping disk caches depend on their used zone while retaining namespace and geometry guards",
          "[texture_mapping][object-binding][mapping-dependency-cache]")
{
    const bool first_v2 = GENERATE(false, true);
    const int edit = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    CAPTURE(first_v2, edit);
    auto manager = scoped_mapping_zones(first_v2);
    BindingFixture fixture;
    use_scoped_mapping_zone(fixture, manager, 101);
    complete_scoped_mapping(fixture, "cache-source");
    const auto source_layers = fixture.print.objects().front()->layers().size();
    const auto cache = fixture.directory / "used-zone-cache";
    REQUIRE(fixture.print.export_cached_data(cache.string()) == 0);
    if (edit == 7) {
        // Fingerprints exported by the frozen pre-scope v6 library (750C8AAF),
        // using this same fixture; keep valid cached paths but restore its old root identity.
        for (const auto &entry : boost::filesystem::directory_iterator(cache)) {
            if (entry.path().filename().string().find("obj_") != 0) continue;
            std::ifstream input(entry.path().string());
            nlohmann::json document;
            input >> document;
            input.close();
            document.at("texture_mapping_fingerprint_v1") = first_v2 ?
                "6c3f797affbad7d7302c314df18c8898" : "a401885d8522aac038ee44c26c3f8182";
            std::ofstream output(entry.path().string());
            output << document;
            REQUIRE(output.good());
        }
    }
    auto config = fixture.config;
    if (edit == 1 || edit == 2)
        config.set("texture_mapping_definitions", changed_scoped_mapping_mode(manager, edit == 1 ? 1 : 0));
    if (edit == 3) {
        auto zones = manager.zones();
        std::reverse(zones.begin(), zones.end());
        REQUIRE(manager.try_replace_zones(std::move(zones), {3, 1}));
        config.set("texture_mapping_definitions", manager.serialize_definitions());
    }
    if (edit == 4) config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(65.0));
    if (edit == 5) config.set("texture_mapping_max_outer_wall_width", 0.8);
    if (edit == 6) config.set_key_value("filament_colour", new ConfigOptionStrings({"#0088FF", "#FF00FF", "#FFFF00"}));
    Print loaded;
    loaded.set_status_silent();
    loaded.set_no_check_flag(false);
    REQUIRE_NOTHROW(loaded.apply(fixture.model, config));
    REQUIRE(loaded.objects().size() == 1);
    REQUIRE(loaded.objects().front()->layers().empty());
    const int result = loaded.load_cached_data(cache.string());
    if (edit <= 1) {
        REQUIRE(result == 0);
        REQUIRE(loaded.objects().front()->layers().size() == source_layers);
        const Layer *source = fixture.print.objects().front()->layers().front();
        const Layer *restored = loaded.objects().front()->layers().front();
        CHECK(restored->print_z == source->print_z);
        REQUIRE(restored->regions().size() == source->regions().size());
        for (size_t index = 0; index < source->regions().size(); ++index) {
            std::vector<const ExtrusionPath *> expected, actual;
            size_t expected_loops = 0, actual_loops = 0;
            collect_merged_target_paths(source->regions()[index]->perimeters, expected, expected_loops);
            collect_merged_target_paths(restored->regions()[index]->perimeters, actual, actual_loops);
            REQUIRE_FALSE(expected.empty());
            REQUIRE(actual.size() == expected.size());
            CHECK(actual_loops == expected_loops);
            for (size_t path = 0; path < expected.size(); ++path) {
                CHECK(actual[path]->polyline.points == expected[path]->polyline.points);
                CHECK(actual[path]->width == expected[path]->width);
                CHECK(actual[path]->mm3_per_mm == expected[path]->mm3_per_mm);
            }
        }
    } else {
        CHECK(result == CLI_IMPORT_CACHE_DATA_CAN_NOT_USE);
        CHECK(loaded.objects().front()->layers().empty());
    }
}

TEST_CASE("Mapping dependency signatures keep complete namespace identity and fail closed on unreadable dependencies",
          "[texture_mapping][object-binding][mapping-dependency-signature]")
{
    auto manager = scoped_mapping_zones();
    const auto first = manager.slicing_dependency_signature({101});
    REQUIRE(first.has_value());
    CHECK(manager.slicing_dependency_signature({101, 101}) == first);
    CHECK(manager.slicing_dependency_signature({202, 101}) == manager.slicing_dependency_signature({101, 202}));
    CHECK_FALSE(manager.slicing_dependency_signature({999}).has_value());
    changed_scoped_mapping_mode(manager, 1);
    CHECK(manager.slicing_dependency_signature({101}) == first);
    auto zones = manager.zones();
    zones.back().enabled = false;
    REQUIRE(manager.try_replace_zones(zones, {3, 1}));
    CHECK(manager.slicing_dependency_signature({101}) == first);
    CHECK_FALSE(manager.slicing_dependency_signature({202}).has_value());
    std::reverse(zones.begin(), zones.end());
    REQUIRE(manager.try_replace_zones(std::move(zones), {3, 1}));
    REQUIRE(manager.slicing_dependency_signature({101}).has_value());
    CHECK(manager.slicing_dependency_signature({101}) != first);
    TextureMappingManager shifted = scoped_mapping_zones();
    REQUIRE(shifted.rebuild_layout({3, 2}));
    CHECK(shifted.slicing_dependency_signature({101}) != first);
    auto broken_document = nlohmann::json::parse(scoped_mapping_zones().serialize_definitions());
    broken_document["zones"][1]["components"]["component_ids"] = std::vector<unsigned int>{0};
    TextureMappingManager broken;
    REQUIRE(broken.load_definitions(broken_document.dump(), {3, 1}).supported());
    REQUIRE(broken.zone_from_stable_id(202) != nullptr);
    REQUIRE_FALSE(broken.zone_from_stable_id(202)->definition_executable());
    CHECK(broken.slicing_dependency_signature({101}) == first);
    CHECK_FALSE(broken.slicing_dependency_signature({202}).has_value());
    TextureMappingManager protected_document;
    REQUIRE(protected_document.load_definitions("{", {3, 1}).read_only());
    CHECK_FALSE(protected_document.slicing_dependency_signature({101}).has_value());
}
TEST_CASE("An unrelated Mapping edit cannot preserve work after the current object is rebound or its mesh replaced",
          "[texture_mapping][object-binding][mapping-dependency-scope][mapping-model-sync]")
{
    const bool rebind = GENERATE(false, true);
    CAPTURE(rebind);
    auto manager = scoped_mapping_zones();
    auto zones = manager.zones();
    TextureMappingZone third = zones.back();
    third.stable_id = 303;
    zones.push_back(third);
    REQUIRE(manager.try_replace_zones(std::move(zones), {3, 1}));
    BindingFixture fixture;
    use_scoped_mapping_zone(fixture, manager, 202);
    complete_scoped_mapping(fixture, "model-sync-before");
    fixture.config.set("texture_mapping_definitions", changed_scoped_mapping_mode(manager, 0));
    if (rebind) {
        REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(303)));
    } else {
        // Mesh replacement receives a new volume identity, as in the normal model synchronization path.
        fixture.object->delete_volume(0);
        fixture.object->add_volume(make_cube(7, 6, 1));
        fixture.object->ensure_on_bed();
    }
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    check_mapping_geometry_invalidated(fixture.print);
}

TEST_CASE("Mapping dependency cancellation holds the Print state mutex before observing completed objects",
          "[texture_mapping][object-binding][mapping-dependency-scope][mapping-cancel-lock]")
{
    struct MutexVisiblePrint : Print { using Print::state_mutex; };
    auto manager = scoped_mapping_zones();
    BindingFixture fixture;
    use_scoped_mapping_zone(fixture, manager, 202);
    MutexVisiblePrint print;
    print.set_status_silent();
    print.set_no_check_flag(false);
    REQUIRE_NOTHROW(print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(print.process());
    GCodeProcessorResult gcode;
    REQUIRE_NOTHROW(print.export_gcode((fixture.directory / "cancel-lock-before.gcode").string(), &gcode));
    const auto completed = mapping_completion(print);
    std::vector<bool> lock_acquired;
    print.set_cancel_callback([&] {
        // Trying the mutex from its current owner would be undefined. A distinct
        // thread can probe it without waiting or altering the Print's state.
        lock_acquired.push_back(std::async(std::launch::async, [&] {
            std::unique_lock<std::mutex> probe(print.state_mutex(), std::try_to_lock);
            return probe.owns_lock();
        }).get());
    });
    fixture.config.set("texture_mapping_definitions", changed_scoped_mapping_mode(manager, 0));
    CHECK(print.apply(fixture.model, fixture.config) != Print::APPLY_STATUS_INVALIDATED);
    print.set_cancel_callback([] {});
    REQUIRE_FALSE(lock_acquired.empty());
    CHECK(std::none_of(lock_acquired.begin(), lock_acquired.end(), [](bool acquired) { return acquired; }));
    check_mapping_completion_retained(print, completed);
}

namespace {

void configure_tower_inventory_fixture(BindingFixture &fixture, bool mapping)
{
    fixture.config.set("printer_model", std::string("Creality K2 Plus"));
    fixture.config.set("enable_prime_tower", true);
    fixture.config.set("wipe_tower_filament", 4);
    fixture.config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
    fixture.config.set("spiral_mode", false);
    fixture.print.set_is_BBL_printer(false);
    fixture.object->config.set("extruder", 1);
    if (mapping) {
        TextureMappingManager manager;
        REQUIRE(manager.load_definitions(fixture.config.opt_string("texture_mapping_definitions"), {4, 1}).supported());
        auto zones = manager.zones();
        REQUIRE(zones.size() == 1);
        zones.front().component_ids = {1, 2, 3};
        REQUIRE(manager.try_replace_zones(std::move(zones), {4, 1}));
        fixture.config.set("texture_mapping_definitions", manager.serialize_definitions());
        REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(101)));
        // Stable binding owns execution; legacy wall-zone assignments would
        // instead be interpreted as forbidden regional target colors.
        fixture.object->config.erase("wall_filament");
        fixture.object->volumes.front()->config.erase("wall_filament");
    } else {
        fixture.object->config.erase("wall_filament");
        fixture.object->volumes.front()->config.erase("wall_filament");
        fixture.config.set("wall_filament", 0);
        fixture.config.set("sparse_infill_filament", 0);
        fixture.config.set("solid_infill_filament", 0);
    }
}

void apply_tower_inventory_fixture(BindingFixture &fixture)
{
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 1);
    REQUIRE_FALSE(fixture.print.is_step_done(posPerimeters));
}

} // namespace

TEST_CASE("An explicit Creality tower wall tool cannot recursively determine its own eligibility",
          "[texture_mapping][object-binding][wipe-tower-tool-inventory]")
{
    BindingFixture fixture(false, true);
    configure_tower_inventory_fixture(fixture, true);
    apply_tower_inventory_fixture(fixture);
    REQUIRE(fixture.print.config().enable_prime_tower.value);
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0, 1, 2}));
    CHECK(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 4);
    CHECK((fixture.print.extruders() == std::vector<unsigned int>{0, 1, 2, 3}));
    CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0, 1, 2, 3}));
    // Repeated UI validation queries must remain stable before any walls exist.
    CHECK(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 4);
}

TEST_CASE("A tower-only material cannot turn a single model material into a multicolor tower",
          "[texture_mapping][object-binding][wipe-tower-tool-inventory]")
{
    BindingFixture fixture(false, true);
    configure_tower_inventory_fixture(fixture, false);
    fixture.config.set("wipe_tower_filament", 2);
    apply_tower_inventory_fixture(fixture);
    // Normalization already disables a single-material tower. Restore the
    // requested flag to verify the public eligibility query independently too.
    const_cast<PrintConfig &>(fixture.print.config()).enable_prime_tower.value = true;
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));
    CHECK_FALSE(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 0);
    CHECK((fixture.print.extruders() == std::vector<unsigned int>{0}));
    CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0}));
}

TEST_CASE("Pre-perimeter tower inventory retains independent support and custom tool changes",
          "[texture_mapping][object-binding][wipe-tower-tool-inventory]")
{
    const bool custom = GENERATE(false, true);
    CAPTURE(custom);
    BindingFixture fixture(false, true);
    configure_tower_inventory_fixture(fixture, false);
    if (custom) {
        auto &events = fixture.model.plates_custom_gcodes[0];
        events.mode = CustomGCode::Mode::MultiExtruder;
        events.gcodes.push_back({0.4, CustomGCode::Type::ToolChange, 2, "", ""});
        // A different plate's event must not enter this tower's tool set.
        fixture.model.plates_custom_gcodes[1].gcodes.push_back(
            {0.4, CustomGCode::Type::ToolChange, 3, "", ""});
    } else {
        fixture.config.set("enable_support", true);
        fixture.config.set("support_filament", 2);
        fixture.config.set("support_interface_filament", 0);
    }
    apply_tower_inventory_fixture(fixture);
    REQUIRE(fixture.print.config().enable_prime_tower.value);
    CHECK(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 4);
    CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0, 1, 3}));
    CHECK(fixture.print.extruders(false) == (custom ?
        std::vector<unsigned int>{0, 3} : std::vector<unsigned int>{0, 1, 3}));
    if (!custom)
        CHECK((fixture.print.support_material_extruders() == std::vector<unsigned int>{0, 1}));
}

TEST_CASE("Fixing tower recursion preserves conservative FullSpectrum candidates before perimeters",
          "[texture_mapping][object-binding][wipe-tower-tool-inventory]")
{
    BindingFixture fixture(false, true);
    configure_tower_inventory_fixture(fixture, false);
    const auto colors = fixture.config.option<ConfigOptionStrings>("filament_colour")->values;
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 0, colors);
    mixed.mixed_filaments().back().ratio_a = 1;
    mixed.mixed_filaments().back().ratio_b = 0;
    fixture.config.set("mixed_filament_definitions", mixed.serialize_custom_entries());
    fixture.object->config.set("extruder", int(fixture.mixed_id));
    apply_tower_inventory_fixture(fixture);
    const_cast<PrintConfig &>(fixture.print.config()).enable_prime_tower.value = true;
    // Active usage excludes the zero-ratio component, whereas the established
    // pre-perimeter machine-tool inventory intentionally keeps its candidate.
    CHECK((fixture.print.configured_physical_extruders() == std::set<unsigned int>{1}));
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0, 1}));
    CHECK(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 4);
    CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0, 1, 3}));
}

TEST_CASE("After Mapping perimeters tower eligibility uses actual tools before adding the wall material",
          "[texture_mapping][object-binding][wipe-tower-tool-inventory]")
{
    const bool single_layer = GENERATE(false, true);
    CAPTURE(single_layer);
    BindingFixture fixture(false, true);
    configure_tower_inventory_fixture(fixture, true);
    if (single_layer) {
        fixture.object->clear_volumes();
        fixture.object->add_volume(make_cube(12, 12, 0.2));
        add_binding_projection(*fixture.object->volumes.front());
        fixture.object->ensure_on_bed();
    }
    apply_tower_inventory_fixture(fixture);
    REQUIRE(fixture.print.has_wipe_tower());
    PrintObject &object = *const_cast<PrintObject *>(fixture.print.objects().front());
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.is_step_done(posPerimeters));
    REQUIRE_FALSE(object.layers().empty());
    if (single_layer) {
        REQUIRE(object.layers().size() == 1);
        // Shared mode queries remain configuration-only even when this
        // one-layer model executes only the first palette component.
        CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2, 3}));
        CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));
        CHECK_FALSE(fixture.print.has_wipe_tower());
        CHECK(fixture.print.creality_wipe_tower_filament() == 0);
        CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0}));
    } else {
        CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2, 3}));
        CHECK(fixture.print.has_wipe_tower());
        CHECK(fixture.print.creality_wipe_tower_filament() == 4);
        CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0, 1, 2, 3}));
        // Verify actual positive-width tower paths, including the selected F4
        // wall, rather than merely the tools admitted by the inventory API.
        std::set<unsigned int> tower_tools;
        for (const auto &layer : fixture.print.wipe_tower_data().tool_changes)
            for (const auto &change : layer)
                for (const auto &extrusion : change.extrusions)
                    if (extrusion.width > 0.f)
                        tower_tools.insert(extrusion.tool);
        CHECK((tower_tools == std::set<unsigned int>{0, 1, 2, 3}));
    }
    // A subsequent geometry edit puts this completed Print back into the
    // pre-perimeter inventory path used by automatic parameter validation.
    fixture.config.set("layer_height", 0.16);
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_FALSE(fixture.print.is_step_done(posPerimeters));
    CHECK(fixture.print.has_wipe_tower());
    CHECK(fixture.print.creality_wipe_tower_filament() == 4);
    CHECK((fixture.print.extruders(true) == std::vector<unsigned int>{0, 1, 2, 3}));
}

namespace {

void configure_fill_mode_inventory_fixture(BindingFixture &fixture)
{
    configure_tower_inventory_fixture(fixture, true);
    fixture.config.set("enable_prime_tower", false);
    fixture.config.set("flush_into_solid_skeleton", false);
    fixture.config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
    fixture.config.set("time_lapse_gcode", std::string());
    for (const char *key : {"flush_into_objects", "flush_into_infill", "flush_into_support", "flush_into_skeleton"})
        fixture.object->config.set(key, false);
    fixture.object->clear_volumes();
    fixture.object->add_volume(make_cube(12, 12, 0.2));
    add_binding_projection(*fixture.object->volumes.front());
    fixture.object->ensure_on_bed();
}

void check_configured_fill_mode_inventory(const Print &print,
                                          const std::set<unsigned int> &expected,
                                          bool no_wipe)
{
    CHECK(print.configured_physical_extruders() == expected);
    CHECK(print.used_physical_extruders() == expected);
    CHECK(print.used_physical_extruders_count() == expected.size());
    CHECK(no_wipe_tower_no_purge_mode_enabled(print) == no_wipe);
}

} // namespace

TEST_CASE("Shared physical tool queries are independent of partially rebuilt Mapping paths",
          "[texture_mapping][object-binding][configured-tool-inventory]")
{
    BindingFixture fixture(false, true);
    configure_fill_mode_inventory_fixture(fixture);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, true);
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, true);

    PrintObject &object = *const_cast<PrintObject *>(fixture.print.objects().front());
    REQUIRE(object.layers().size() == 1);
    ExtrusionEntityCollection *fills = nullptr;
    for (LayerRegion *region : object.layers().front()->regions())
        if (!region->fills.empty()) {
            fills = &region->fills;
            break;
        }
    REQUIRE(fills != nullptr);
    // Model a writer's successive valid collection states without a race or
    // invalid pointers. Only the explicit execution inventory may see F4.
    const int original_override = fills->texture_mapping_extruder_override;
    fills->texture_mapping_extruder_override = 3;
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0, 3}));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, true);
    fills->clear();
    fills->texture_mapping_extruder_override = original_override;
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, true);
}

TEST_CASE("Unused Mapping palette tools still enforce no-wipe material restrictions",
          "[texture_mapping][object-binding][configured-tool-inventory]")
{
    const int restricted = GENERATE(0, 1, 2);
    CAPTURE(restricted);
    BindingFixture fixture(false, true);
    configure_fill_mode_inventory_fixture(fixture);
    if (restricted != 0) {
        const char *key = restricted == 1 ? "filament_soluble" : "filament_is_support";
        fixture.config.set_key_value(key, new ConfigOptionBools(std::vector<unsigned char>{0, 0, 1, 0}));
    }
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, restricted == 0);
    REQUIRE_NOTHROW(fixture.print.process());
    // F3 has no actual path on a one-layer model. Mode eligibility must still
    // apply its configured safety restriction, including during filling.
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, restricted == 0);
}

TEST_CASE("Deleting Mapping keeps ordinary fill mode queries single-material on the same Print",
          "[texture_mapping][object-binding][configured-tool-inventory][namespace-edit]")
{
    BindingFixture fixture(false, true);
    configure_fill_mode_inventory_fixture(fixture);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_configured_fill_mode_inventory(fixture.print, {1, 2, 3}, true);

    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, std::nullopt));
    fixture.config.set("texture_mapping_definitions", std::string());
    fixture.config.set("wall_filament", 1);
    fixture.config.set("sparse_infill_filament", 1);
    fixture.config.set("solid_infill_filament", 1);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    CHECK(fixture.print.texture_mapping_manager().zone_count() == 0);
    check_configured_fill_mode_inventory(fixture.print, {1}, false);
    REQUIRE_NOTHROW(fixture.print.process());
    check_configured_fill_mode_inventory(fixture.print, {1}, false);
    CHECK((fixture.print.object_extruders() == std::vector<unsigned int>{0}));

    // Invalidate filling once more after deletion so the query remains safe
    // both while collections are absent and after ordinary paths are rebuilt.
    fixture.config.set_key_value("sparse_infill_density", new ConfigOptionPercent(20.0));
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    check_configured_fill_mode_inventory(fixture.print, {1}, false);
    REQUIRE_NOTHROW(fixture.print.process());
    check_configured_fill_mode_inventory(fixture.print, {1}, false);
}


namespace {

void configure_unprojected_binding(BindingFixture &fixture)
{
    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, uint64_t(101)));
    fixture.object->config.erase("wall_filament");
    fixture.object->config.set("extruder", 3);
    for (ModelVolume *volume : fixture.object->volumes) {
        volume->config.erase("wall_filament");
        volume->config.set("extruder", 3);
        volume->surface_color_data.clear();
    }
    fixture.config.set("wall_filament", 0);
    fixture.config.set("sparse_infill_filament", 0);
    fixture.config.set("solid_infill_filament", 0);
}

void check_binding_execution(Print &print, unsigned int wall,
                             const std::set<unsigned int> &physical)
{
    REQUIRE(print.objects().size() == 1);
    const PrintObject &object = *print.objects().front();
    REQUIRE_FALSE(object.all_regions().empty());
    for (const PrintRegion &region : object.all_regions())
        CHECK(region.config().wall_filament.value == int(wall));
    CHECK(print.configured_physical_extruders() == physical);
    CHECK(print.used_physical_extruders() == physical);
}

} // namespace

TEST_CASE("An object binding without a projection preserves ordinary slicing and painting",
          "[texture_mapping][object-binding][projection-activation][gcode]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_unprojected_binding(fixture);
    SECTION("Only the binding is stored") {}
    SECTION("Legacy wall bindings remain stored but do not select recipe tools") {
        REQUIRE(set_texture_mapping_object_binding(fixture.object->config, std::nullopt));
        fixture.object->config.set("wall_filament", int(fixture.zone_id));
        fixture.object->volumes.front()->config.set("wall_filament", int(fixture.zone_id));
    }
    SECTION("Ordinary MMU paint does not activate ImageMap") { fixture.paint(3); }
    SECTION("Vertex colors do not activate ImageMap") {
        ModelVolume &volume = *fixture.object->volumes.front();
        VertexColorData colors;
        colors.colors_rgba.assign(volume.mesh().its.vertices.size(), 0xFF0000FFu);
        REQUIRE(volume.surface_color_data.replace_vertex_colors(std::move(colors), volume.mesh().its));
    }
    SECTION("An image on a modifier does not activate the model body") {
        ModelVolume *modifier = fixture.object->add_volume(make_cube(2, 2, 1), ModelVolumeType::PARAMETER_MODIFIER);
        add_binding_projection(*modifier);
    }
    const ModelConfig saved_object_config = fixture.object->config;
    const ModelConfig saved_volume_config = fixture.object->volumes.front()->config;
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK(fixture.object->config.get() == saved_object_config.get());
    CHECK(fixture.object->volumes.front()->config.get() == saved_volume_config.get());
    check_binding_execution(fixture.print, 3, {3});
    const TextureMappingManager &manager = fixture.print.texture_mapping_manager();
    CHECK(texture_mapping_object_zone(*fixture.object, manager) != nullptr);
    CHECK(active_texture_mapping_object_zone(*fixture.object, manager) == nullptr);
    const auto dependencies = texture_mapping_used_zone_ids(*fixture.print.objects().front(), manager);
    REQUIRE(dependencies.has_value());
    CHECK(dependencies->empty());
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "inactive-binding.gcode").string(), &result));
    size_t body_moves = 0;
    for (const auto &move : result.moves) {
        if ((move.type == EMoveType::Extrude || move.type == EMoveType::Extrude_Alter) &&
            (is_perimeter(move.extrusion_role) || is_infill(move.extrusion_role))) {
            CHECK(move.extruder_id == 2);
            ++body_moves;
        }
    }
    CHECK(body_moves > 0);
}

TEST_CASE("Applying and clearing a top-only projection switches existing slicing state",
          "[texture_mapping][object-binding][projection-activation][incremental]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_unprojected_binding(fixture);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, 3, {3});
    REQUIRE(fixture.print.objects().front()->is_step_done(posSlice));

    ModelVolume &volume = *fixture.object->volumes.front();
    add_binding_projection(volume, true);
    const Model projected_snapshot = fixture.model;
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    CHECK_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, fixture.zone_id, {1, 2});
    auto dependencies = texture_mapping_used_zone_ids(*fixture.print.objects().front(), fixture.print.texture_mapping_manager());
    REQUIRE(dependencies.has_value());
    CHECK(*dependencies == std::vector<uint64_t>{101});

    volume.surface_color_data.clear();
    REQUIRE(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    CHECK_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, 3, {3});
    CHECK(texture_mapping_object_binding_stable_id(fixture.object->config) == std::optional<uint64_t>{101});

    // Restoring a model snapshot must reactivate mapping without another GUI projection action.
    REQUIRE(fixture.print.apply(projected_snapshot, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, fixture.zone_id, {1, 2});
}

TEST_CASE("A projection activates only its bound object on a shared plate",
          "[texture_mapping][object-binding][projection-activation][multi-object]")
{
    BindingFixture fixture;
    configure_unprojected_binding(fixture);
    ModelObject *unprojected = fixture.model.add_object(*fixture.object);
    unprojected->name = "bound-without-projection";
    unprojected->instances.front()->set_offset(Vec3d(30., 0., 0.));
    add_binding_projection(*fixture.object->volumes.front(), true);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 2);
    for (const PrintObject *printed : fixture.print.objects()) {
        const bool projected = printed->model_object()->id() == fixture.object->id();
        for (const PrintRegion &region : printed->all_regions())
            CHECK(region.config().wall_filament.value == int(projected ? fixture.zone_id : 3));
        CHECK(printed->object_extruders() == (projected ? std::vector<unsigned int>{0, 1} : std::vector<unsigned int>{2}));
    }
    CHECK((fixture.print.used_physical_extruders() == std::set<unsigned int>{1, 2, 3}));
}

TEST_CASE("A top-only projection activates ImageMap after saving and reopening a 3MF",
          "[texture_mapping][object-binding][projection-activation][3mf]")
{
    BindingFixture fixture;
    configure_unprojected_binding(fixture);
    add_binding_projection(*fixture.object->volumes.front(), true);
    const ImageTextureData original = *fixture.object->volumes.front()->surface_color_data.image_texture();
    // Project constraints need one row per physical filament, excluding virtual colors.
    fixture.config.set_num_filaments(static_cast<unsigned int>(fixture.config.option<ConfigOptionStrings>("filament_colour")->size()));
    const std::string filename = (fixture.directory / "top-projection.3mf").string();
    StoreParams store;
    store.path = filename.c_str();
    store.model = &fixture.model;
    store.config = &fixture.config;
    store.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(store));

    Model reopened;
    DynamicPrintConfig config;
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Disable};
    PlateDataPtrs plates;
    std::vector<Preset *> presets;
    bool is_bbl = false;
    Semver version;
    const bool loaded = load_bbs_3mf(filename.c_str(), &config, &substitutions, &reopened,
        &plates, &presets, &is_bbl, &version, nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig);
    for (PlateData *plate : plates)
        delete plate;
    REQUIRE(loaded);
    REQUIRE(reopened.objects.size() == 1);
    REQUIRE(reopened.objects.front()->volumes.size() == 1);
    const ModelObject &object = *reopened.objects.front();
    const ImageTextureData *image = object.volumes.front()->surface_color_data.image_texture();
    REQUIRE(image != nullptr);
    CHECK(image->uv_map_generator_version == original.uv_map_generator_version);
    CHECK(image->triangle_uvs == original.triangle_uvs);
    CHECK(image->image == original.image);
    CHECK(texture_mapping_object_binding_stable_id(object.config) == std::optional<uint64_t>{101});
    Print print;
    print.set_status_silent();
    REQUIRE_NOTHROW(print.apply(reopened, config));
    REQUIRE_NOTHROW(print.process());
    check_binding_execution(print, fixture.zone_id, {1, 2});
}

TEST_CASE("An inactive legacy binding preserves an independent part wall filament",
          "[texture_mapping][object-binding][projection-activation][legacy-binding]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_unprojected_binding(fixture);
    REQUIRE(set_texture_mapping_object_binding(fixture.object->config, std::nullopt));
    fixture.object->config.set("wall_filament", int(fixture.zone_id));
    ModelVolume &volume = *fixture.object->volumes.front();
    volume.config.set("wall_filament", 2);

    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, 2, {2, 3});
    for (const PrintRegion &region : fixture.print.objects().front()->all_regions()) {
        CHECK(region.config().sparse_infill_filament.value == 3);
        CHECK(region.config().solid_infill_filament.value == 3);
    }

    CHECK(fixture.object->config.opt_int("wall_filament") == int(fixture.zone_id));
    CHECK(volume.config.opt_int("wall_filament") == 2);
    CHECK(volume.config.opt_int("extruder") == 3);
}

TEST_CASE("A committed projection with mismatched geometry still fails source validation",
          "[texture_mapping][object-binding][projection-activation][invalid-source]")
{
    const bool v2 = GENERATE(false, true);
    CAPTURE(v2);
    BindingFixture fixture(v2);
    configure_unprojected_binding(fixture);
    ModelVolume &volume = *fixture.object->volumes.front();
    add_binding_projection(volume, true);
    // Simulate persisted UVs belonging to the old mesh. Presence must activate
    // the mapping so its existing source validator can report the mismatch.
    volume.set_mesh(make_cylinder(6., 2., double(PI) / 12.));
    volume.calculate_convex_hull();
    fixture.object->invalidate_bounding_box();
    fixture.object->ensure_on_bed();
    REQUIRE(volume.surface_color_data.validate_for_mesh(volume.mesh().its) ==
            SurfaceColorValidationStatus::MeshMismatch);
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    for (const PrintRegion &region : fixture.print.objects().front()->all_regions())
        CHECK(region.config().wall_filament.value == int(fixture.zone_id));
    // Path modulation samples while processing; line-width modulation samples
    // later during G-code emission. Both must reach their existing validators.
    if (v2) {
        CHECK_THROWS_AS(fixture.print.process(), SlicingError);
    } else {
        REQUIRE_NOTHROW(fixture.print.process());
        CHECK_THROWS_AS(fixture.print.export_gcode(
            (fixture.directory / "invalid-projection.gcode").string(), nullptr), SlicingError);
    }

    volume.surface_color_data.clear();
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_binding_execution(fixture.print, 3, {3});
}

namespace {
void configure_shared_mode_fixture(BindingFixture &fixture)
{
    fixture.object->config.set("extruder", 1); // Cyan gives alternating visible/hidden walls.
    fixture.config.set("layer_height", .12);
    fixture.config.set("initial_layer_print_height", .12);
    fixture.config.set("top_shell_layers", 0);
    fixture.config.set("bottom_shell_layers", 0);
    fixture.config.set("enable_arc_fitting", false);
    fixture.config.set("detect_overhang_wall", false);
    fixture.config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    auto &options = definitions["zones"][0]["sidewall_options"];
    options["td_calibration_mode"] = "none";
    options["protect_seams"] = options["protect_small_perimeters"] = options["protect_top_visible_walls"] = false;
    fixture.config.set("texture_mapping_definitions", definitions.dump());
}

void check_shared_mode_geometry(const PrintObject &object, double width, double maximum_retreat = -1.)
{
    size_t walls = 0, hidden = 0;
    for (const Layer *layer : object.layers()) {
        if (layer->id() == 0) continue;
        for (const LayerRegion *region : layer->regions()) {
            std::vector<const ExtrusionPath *> paths;
            size_t loops = 0;
            collect_merged_target_paths(region->perimeters, paths, loops);
            for (const ExtrusionPath *path : paths) {
                CHECK(path->width == Approx(width).margin(2e-5));
                CHECK(path->mm3_per_mm == Approx(Flow(path->width, path->height, .4f).mm3_per_mm()));
                ++walls;
            }
            if (maximum_retreat < 0.) continue;
            REQUIRE(region->unmodulated_raw_slices.size() == 1);
            REQUIRE(region->raw_slices.size() == 1);
            BoundingBox source, mapped;
            for (const Point &p : region->unmodulated_raw_slices.front().contour.points) source.merge(p);
            for (const Point &p : region->raw_slices.front().contour.points) mapped.merge(p);
            const bool fully_hidden = layer->id() % 2 != 0;
            CHECK(unscale<double>(mapped.min.x() - source.min.x()) == Approx(fully_hidden ? maximum_retreat : 0.).margin(.002));
            hidden += fully_hidden;
        }
    }
    REQUIRE(walls > 0);
    if (maximum_retreat >= 0.) REQUIRE(hidden > 0);
}

std::vector<GCodeProcessorResult::MoveVertex> export_shared_mode_gcode(BindingFixture &fixture)
{
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(fixture.print.export_gcode((fixture.directory / "shared-mode-controls.gcode").string(), &result));
    return std::move(result.moves);
}
} // namespace

TEST_CASE("Texture Mapping sparse and process defaults agree for both modes",
          "[texture_mapping][shared-mode-controls][linewidth-mode-defaults]")
{
    const auto mode = GENERATE(TextureMappingModulationMode::LineWidth, TextureMappingModulationMode::PerimeterPathV2);
    const DynamicPrintConfig sparse;
    const DynamicPrintConfig process = DynamicPrintConfig::full_print_config();
    CHECK(process.opt_float("texture_mapping_max_outer_wall_width") == Approx(.8));
    CHECK(process.opt_float("texture_mapping_global_strength") == Approx(90.));
    for (const ConfigOptionResolver *config : {static_cast<const ConfigOptionResolver *>(&sparse),
                                               static_cast<const ConfigOptionResolver *>(&process)}) {
        const auto parameters = texture_mapping_process_parameters(*config, mode);
        CHECK(parameters.maximum_outer_width_mm == Approx(.8));
        CHECK(parameters.minimum_outer_width_mm == Approx(.32));
        CHECK(parameters.strength_percent == Approx(90.));
    }
}

TEST_CASE("One plate resolves original Mapping controls independently for Path and LineWidth objects",
          "[texture_mapping][object-binding][shared-mode-controls]")
{
    BindingFixture fixture(false, false, true);
    configure_shared_mode_fixture(fixture);
    const bool explicit_process_values = GENERATE(false, true);
    const double line_width = explicit_process_values ? .95 : .8;
    const double line_strength = explicit_process_values ? 100. : 90.;
    if (explicit_process_values) {
        fixture.config.set("texture_mapping_max_outer_wall_width", line_width);
        fixture.config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(line_strength));
    }
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    definitions["zones"].push_back(definitions["zones"][0]);
    definitions["zones"][1]["uid"] = 202;
    definitions["zones"][1]["sidewall_options"]["modulation_mode"] = "perimeter_path_v2";
    fixture.config.set("texture_mapping_definitions", definitions.dump());
    ModelObject *path = fixture.model.add_object(*fixture.object);
    path->name = "path-defaults.stl";
    path->instances.front()->set_offset(Vec3d(30., 0., 0.));
    path->config.set("wall_filament", int(fixture.zone_id + 1));
    path->volumes.front()->config.set("wall_filament", int(fixture.zone_id + 1));
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE(fixture.print.objects().size() == 2);
    REQUIRE_NOTHROW(fixture.print.process());
    check_shared_mode_geometry(printed_object_named(fixture.print, fixture.object->name), line_width);
    check_shared_mode_geometry(printed_object_named(fixture.print, path->name), .8, .432);
    double line_min = 2., line_max = 0.;
    size_t path_moves = 0;
    for (const auto &move : export_shared_mode_gcode(fixture)) {
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f || move.position.z() < .2f) continue;
        if (move.position.x() > 20.f) {
            CHECK(move.width == Approx(.8).margin(.002));
            ++path_moves;
        } else {
            line_min = std::min(line_min, double(move.width));
            line_max = std::max(line_max, double(move.width));
        }
    }
    REQUIRE(path_moves > 0);
    CHECK(line_min == Approx(line_width - (line_width - .32) * line_strength / 100.).margin(.002));
    CHECK(line_max == Approx(line_width).margin(.002));
    CHECK(fixture.config.opt_float("texture_mapping_max_outer_wall_width") == Approx(line_width));
    CHECK(fixture.config.opt_float("texture_mapping_global_strength") == Approx(line_strength));
}

TEST_CASE("Object Mapping overrides invalidate live geometry and caches and survive a mode change",
          "[texture_mapping][object-binding][shared-mode-controls]")
{
    const bool explicit_defaults = GENERATE(false, true);
    const double width = explicit_defaults ? .8 : .7, strength = explicit_defaults ? 90. : 75.;
    BindingFixture fixture(true, false, true);
    configure_shared_mode_fixture(fixture);
    check_shared_mode_geometry(fixture.slice(), .8, .432);
    const auto cache = fixture.directory / "original-controls-cache";
    REQUIRE(fixture.print.export_cached_data(cache.string()) == 0);
    fixture.object->config.set("texture_mapping_max_outer_wall_width", width);
    fixture.object->config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(strength));
    CHECK(fixture.print.apply(fixture.model, fixture.config) == Print::APPLY_STATUS_INVALIDATED);
    CHECK_FALSE(fixture.print.objects().front()->is_step_done(posSlice));
    Print loaded;
    loaded.set_status_silent(); loaded.set_no_check_flag(false);
    REQUIRE_NOTHROW(loaded.apply(fixture.model, fixture.config));
    CHECK(loaded.load_cached_data(cache.string()) == CLI_IMPORT_CACHE_DATA_CAN_NOT_USE);
    REQUIRE_NOTHROW(fixture.print.process());
    check_shared_mode_geometry(*fixture.print.objects().front(), width, (width - .32) * strength / 100.);
    auto definitions = nlohmann::json::parse(fixture.config.opt_string("texture_mapping_definitions"));
    definitions["zones"][0]["sidewall_options"]["modulation_mode"] = "line_width";
    fixture.config.set("texture_mapping_definitions", definitions.dump());
    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    check_shared_mode_geometry(*fixture.print.objects().front(), width);
    double minimum = 2., maximum = 0.;
    for (const auto &move : export_shared_mode_gcode(fixture)) {
        if ((move.type != EMoveType::Extrude && move.type != EMoveType::Extrude_Alter) ||
            move.extrusion_role != erExternalPerimeter || move.delta_extruder <= 0.f || move.position.z() < .2f) continue;
        minimum = std::min(minimum, double(move.width)); maximum = std::max(maximum, double(move.width));
    }
    CHECK(minimum == Approx(width - (width - .32) * strength / 100.).margin(.002));
    CHECK(maximum == Approx(width).margin(.002));
    CHECK(fixture.object->config.opt_float("texture_mapping_max_outer_wall_width") == Approx(width));
    CHECK(fixture.object->config.opt_float("texture_mapping_global_strength") == Approx(strength));
}
