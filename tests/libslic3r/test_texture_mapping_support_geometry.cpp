#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <algorithm>
#include <boost/filesystem.hpp>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

using namespace Slic3r;

namespace {

// Exercise individual pipeline stages without exposing test-only production APIs.
// Access checking does not apply to explicit template instantiation arguments.
template <class Tag, typename Tag::Type Member>
struct PrintStageAccess {
    friend typename Tag::Type print_stage(Tag) { return Member; }
};

struct MakePerimeters {
    using Type = void (PrintObject::*)();
    friend Type print_stage(MakePerimeters);
};
struct PrepareInfill {
    using Type = void (PrintObject::*)();
    friend Type print_stage(PrepareInfill);
};
struct GenerateSupport {
    using Type = void (PrintObject::*)();
    friend Type print_stage(GenerateSupport);
};

template struct PrintStageAccess<MakePerimeters, &PrintObject::make_perimeters>;
template struct PrintStageAccess<PrepareInfill, &PrintObject::prepare_infill>;
template struct PrintStageAccess<GenerateSupport, &PrintObject::generate_support_material>;

void translate(ExPolygons &polygons, coord_t dx)
{
    for (ExPolygon &polygon : polygons)
        polygon.translate(Point(dx, 0));
}

void translate(SurfaceCollection &surfaces, coord_t dx)
{
    for (Surface &surface : surfaces.surfaces)
        surface.expolygon.translate(Point(dx, 0));
}

class TemporaryPrintDirectory {
public:
    TemporaryPrintDirectory()
        : previous_directory(temporary_dir()),
          root(boost::filesystem::absolute(boost::filesystem::temp_directory_path())),
          path(root / boost::filesystem::unique_path("creality-texture-support-test-%%%%-%%%%"))
    {
        boost::filesystem::create_directories(path);
        set_temporary_dir(path.string());
    }

    ~TemporaryPrintDirectory()
    {
        set_temporary_dir(previous_directory);
        boost::system::error_code ignored;
        if (path.parent_path() == root)
            boost::filesystem::remove_all(path, ignored);
    }

private:
    std::string previous_directory;
    boost::filesystem::path root;
    boost::filesystem::path path;
};

struct SupportGeometryFixture {
    // Print::apply writes full_print_config.json into the global temporary directory.
    // Keep this guard alive until both Print and Model have been destroyed.
    TemporaryPrintDirectory temporary_directory;
    Model model;
    Print print;
    PrintObject *object = nullptr;

    explicit SupportGeometryFixture(bool enable_support = false, const char *support_type = "normal(auto)")
    {
        auto config = DynamicPrintConfig::full_print_config();
        config.set("layer_height", 0.2);
        config.set("initial_layer_print_height", 0.2);
        config.set("enable_support", enable_support);
        config.set("machine_is_belt", false);
        config.set("raft_layers", 0);
        config.set("elefant_foot_compensation", 0.0);
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set_deserialize_strict("support_type", support_type);
        auto *model_object = model.add_object();
        model_object->name = "texture-support-geometry.stl";
        model_object->add_volume(make_cube(20, 20, 4));
        model_object->add_instance();
        model_object->ensure_on_bed();
        print.auto_assign_extruders(model_object);
        print.apply(model, config);
        print.set_status_silent();
        print.set_no_check_flag(false);
        REQUIRE(print.objects().size() == 1);
        object = const_cast<PrintObject *>(print.objects().front());
        (object->*print_stage(MakePerimeters{}))();
        REQUIRE(object->layer_count() >= 10);
    }

    // An 8 mm step exceeds the support warning's 6 mm cantilever threshold.
    // Keeping a large overlapping root avoids relying on small-island heuristics.
    void add_step(bool mark_as_modulated = true, bool source_has_overhang = false)
    {
        const size_t first_shifted_layer = object->layer_count() / 2;
        for (size_t i = 0; i < object->layer_count(); ++i) {
            Layer *layer = object->get_layer(i);
            for (LayerRegion *region : layer->regions()) {
                REQUIRE_FALSE(region->raw_slices.empty());
                region->unmodulated_raw_slices = region->raw_slices;
                region->perimeter_path_modulation_v2_applied = mark_as_modulated;
                if (i < first_shifted_layer)
                    continue;
                if (source_has_overhang)
                    translate(region->unmodulated_raw_slices, scale_(8.0));
                const coord_t shift = scale_(source_has_overhang ? 9.0 : 8.0);
                translate(region->raw_slices, shift);
                translate(region->slices, shift);
                translate(region->fill_surfaces, shift);
                translate(region->fill_expolygons, shift);
                translate(region->fill_no_overlap_expolygons, shift);
            }
            layer->make_slices();
            layer->lslices_extrudable = layer->lslices;
            layer->lslices_bboxes.clear();
            for (const ExPolygon &polygon : layer->lslices)
                layer->lslices_bboxes.push_back(get_extents(polygon));
        }
        (object->*print_stage(PrepareInfill{}))();

        // Represent previously computed auto-lift data. Support regeneration must
        // not replace this cache with overhangs from the unmodulated shape.
        for (Layer *layer : object->layers()) {
            layer->loverhangs = layer->lower_layer == nullptr ? ExPolygons{} :
                diff_ex(layer->lslices, layer->lower_layer->lslices);
            layer->loverhangs_bbox = get_extents(layer->loverhangs);
        }
    }

    void generate_support() { (object->*print_stage(GenerateSupport{}))(); }
};

struct RegionGeometry {
    SurfaceCollection slices;
    ExPolygons raw_slices;
    ExPolygons unmodulated_raw_slices;
    SurfaceCollection fill_surfaces;
    ExPolygons fill_expolygons;
    ExPolygons fill_no_overlap_expolygons;
    bool modulated;
};

struct LayerGeometry {
    ExPolygons slices;
    ExPolygons extrudable_slices;
    std::vector<BoundingBox> boxes;
    ExPolygons overhangs;
    BoundingBox overhang_box;
    std::vector<RegionGeometry> regions;
};

std::vector<LayerGeometry> snapshot(const PrintObject &object)
{
    std::vector<LayerGeometry> result;
    for (const Layer *layer : object.layers()) {
        LayerGeometry saved{layer->lslices, layer->lslices_extrudable, layer->lslices_bboxes,
            layer->loverhangs, layer->loverhangs_bbox, {}};
        for (const LayerRegion *region : layer->regions())
            saved.regions.push_back({region->slices, region->raw_slices,
                region->unmodulated_raw_slices, region->fill_surfaces, region->fill_expolygons,
                region->fill_no_overlap_expolygons, region->perimeter_path_modulation_v2_applied});
        result.push_back(std::move(saved));
    }
    return result;
}

void check_surfaces(const SurfaceCollection &actual, const SurfaceCollection &expected)
{
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        const Surface &a = actual.surfaces[i];
        const Surface &e = expected.surfaces[i];
        CHECK(a.expolygon == e.expolygon);
        CHECK(a.surface_type == e.surface_type);
        CHECK(a.thickness == e.thickness);
        CHECK(a.thickness_layers == e.thickness_layers);
        CHECK(a.bridge_angle == e.bridge_angle);
        CHECK(a.extra_perimeters == e.extra_perimeters);
    }
}

void check_box(const BoundingBox &actual, const BoundingBox &expected)
{
    CHECK(actual.defined == expected.defined);
    CHECK(actual.min == expected.min);
    CHECK(actual.max == expected.max);
}

void check_restored(const PrintObject &object, const std::vector<LayerGeometry> &expected, bool check_derived_caches = true)
{
    REQUIRE(object.layer_count() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(i);
        const Layer *layer = object.get_layer(i);
        const LayerGeometry &saved = expected[i];
        CHECK(layer->lslices == saved.slices);
        if (check_derived_caches) {
            CHECK(layer->lslices_extrudable == saved.extrudable_slices);
            REQUIRE(layer->lslices_bboxes.size() == saved.boxes.size());
            for (size_t j = 0; j < saved.boxes.size(); ++j)
                check_box(layer->lslices_bboxes[j], saved.boxes[j]);
            CHECK(layer->loverhangs == saved.overhangs);
            check_box(layer->loverhangs_bbox, saved.overhang_box);
        }
        REQUIRE(layer->region_count() == saved.regions.size());
        for (size_t j = 0; j < saved.regions.size(); ++j) {
            const LayerRegion *region = layer->get_region(int(j));
            const RegionGeometry &saved_region = saved.regions[j];
            check_surfaces(region->slices, saved_region.slices);
            CHECK(region->raw_slices == saved_region.raw_slices);
            CHECK(region->unmodulated_raw_slices == saved_region.unmodulated_raw_slices);
            check_surfaces(region->fill_surfaces, saved_region.fill_surfaces);
            CHECK(region->fill_expolygons == saved_region.fill_expolygons);
            CHECK(region->fill_no_overlap_expolygons == saved_region.fill_no_overlap_expolygons);
            CHECK(region->perimeter_path_modulation_v2_applied == saved_region.modulated);
        }
    }
}

bool has_support_warning(const PrintObject &object)
{
    const auto state = object.step_state_with_warnings(posSupportMaterial);
    return std::any_of(state.warnings.begin(), state.warnings.end(), [](const PrintStateBase::Warning &warning) {
        return warning.current && warning.message_id == PrintStateBase::SlicingNeedSupportOn;
    });
}

} // namespace

TEST_CASE("Native slice repair provenance survives slice restoration and disk caches",
          "[TextureMapping][support-geometry][native-slice-repair][mapping-dependency-cache]")
{
    SupportGeometryFixture fixture;
    REQUIRE(fixture.object->layer_count() > 1);
    for (const Layer *layer : fixture.object->layers())
        for (const LayerRegion *region : layer->regions())
            REQUIRE_FALSE(region->native_slices_repaired);

    Layer *layer = fixture.object->get_layer(0);
    REQUIRE(layer->region_count() > 0);
    LayerRegion *repaired_region = layer->get_region(0);
    repaired_region->native_slices_repaired = true;
    const ExPolygons repaired_slices = to_expolygons(repaired_region->slices.surfaces);
    REQUIRE_FALSE(repaired_slices.empty());

    SECTION("Raw slice backups and both restoration paths retain native repair provenance") {
        layer->backup_untyped_slices();
        CHECK(repaired_region->native_slices_repaired);
        CHECK(repaired_region->unmodulated_raw_slices == repaired_slices);

        repaired_region->slices.clear();
        layer->restore_untyped_slices();
        CHECK(repaired_region->native_slices_repaired);
        CHECK(to_expolygons(repaired_region->slices.surfaces) == repaired_slices);

        repaired_region->slices.clear();
        layer->restore_untyped_slices_no_extra_perimeters();
        CHECK(repaired_region->native_slices_repaired);
        CHECK(to_expolygons(repaired_region->slices.surfaces) == repaired_slices);
    }

    SECTION("Disk caches preserve repaired and ordinary regions independently") {
        const size_t layer_count = fixture.object->layer_count();
        const auto cache = boost::filesystem::path(temporary_dir()) / "native-repair-cache";
        REQUIRE(fixture.print.export_cached_data(cache.string()) == 0);
        repaired_region->native_slices_repaired = false;
        REQUIRE(fixture.print.load_cached_data(cache.string()) == 0);
        REQUIRE(fixture.object->layer_count() == layer_count);
        for (size_t i = 0; i < layer_count; ++i) {
            const Layer *restored = fixture.object->get_layer(i);
            for (size_t j = 0; j < restored->region_count(); ++j) {
                CAPTURE(i, j);
                CHECK(restored->get_region(int(j))->native_slices_repaired == (i == 0 && j == 0));
            }
        }
        CHECK(to_expolygons(fixture.object->get_layer(0)->get_region(0)->slices.surfaces) == repaired_slices);
    }
}

TEST_CASE("Texture Mapping V2 steps do not produce support warnings for a flat cube", "[TextureMapping][support-geometry]")
{
    SupportGeometryFixture fixture;
    fixture.add_step();
    const auto before = snapshot(*fixture.object);

    fixture.generate_support();

    REQUIRE(fixture.object->is_step_done(posSupportMaterial));
    CHECK_FALSE(fixture.object->has_support_message());
    CHECK_FALSE(has_support_warning(*fixture.object));
    CHECK(fixture.object->support_layers().empty());
    check_restored(*fixture.object, before);
}

TEST_CASE("Support warnings still identify overhangs in the source geometry", "[TextureMapping][support-geometry]")
{
    SupportGeometryFixture fixture;
    bool check_derived_caches = true;
    SECTION("an ordinary object's saved slices do not suppress warnings") {
        fixture.add_step(false);
        check_derived_caches = false;
    }
    SECTION("a modulated object's source has a real cantilever") {
        fixture.add_step(true, true);
    }
    const auto before = snapshot(*fixture.object);

    fixture.generate_support();

    REQUIRE(fixture.object->is_step_done(posSupportMaterial));
    CHECK(fixture.object->has_support_message());
    CHECK(has_support_warning(*fixture.object));
    CHECK(fixture.object->support_layers().empty());
    check_restored(*fixture.object, before, check_derived_caches);
}

TEST_CASE("Support generation ignores Texture Mapping V2 steps on a flat cube", "[TextureMapping][support-geometry]")
{
    const char *support_type = GENERATE("normal(auto)", "tree(auto)");
    CAPTURE(support_type);
    SupportGeometryFixture fixture(true, support_type);
    fixture.add_step();
    const auto before = snapshot(*fixture.object);

    fixture.generate_support();

    REQUIRE(fixture.object->is_step_done(posSupportMaterial));
    // Check the published geometry; intermediate detection areas are now temporary.
    for (const SupportLayer *layer : fixture.object->support_layers()) {
        CHECK(layer->support_islands.empty());
        CHECK(layer->no_retract_areas.empty());
        CHECK(layer->support_fills.empty());
    }
    check_restored(*fixture.object, before);
}

TEST_CASE("Temporary support slices preserve prepared fill semantics in unmodulated regions", "[TextureMapping][support-geometry]")
{
    SupportGeometryFixture fixture;
    fixture.add_step(true, true);
    LayerRegion *selected_region = nullptr;
    ExPolygon selected_polygon;
    SurfaceType expected_type = stInternalSolid;
    double expected_bridge_angle = -1.0;

    SECTION("an existing bridge retains its direction") {
        expected_type = stBottomBridge;
        expected_bridge_angle = 0.375;
        for (Layer *layer : fixture.object->layers()) {
            for (LayerRegion *region : layer->regions()) {
                for (Surface &surface : region->fill_surfaces.surfaces) {
                    if (surface.surface_type != stBottomBridge)
                        continue;
                    surface.bridge_angle = expected_bridge_angle;
                    selected_region = region;
                    selected_polygon = surface.expolygon;
                    break;
                }
                if (selected_region != nullptr)
                    break;
            }
            if (selected_region != nullptr)
                break;
        }
    }
    SECTION("solid internal fill remains solid") {
        for (Layer *layer : fixture.object->layers()) {
            for (LayerRegion *region : layer->regions()) {
                for (Surface &surface : region->fill_surfaces.surfaces) {
                    if (surface.surface_type != stInternal)
                        continue;
                    surface.surface_type = stInternalSolid;
                    selected_region = region;
                    selected_polygon = surface.expolygon;
                    break;
                }
                if (selected_region != nullptr)
                    break;
            }
            if (selected_region != nullptr)
                break;
        }
    }
    REQUIRE(selected_region != nullptr);
    selected_region->perimeter_path_modulation_v2_applied = false;
    selected_region->unmodulated_raw_slices = selected_region->raw_slices;
    const auto before = snapshot(*fixture.object);
    bool support_started = false;
    bool retained_semantics = false;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        if (status.percent != 50)
            return;
        support_started = true;
        for (const Surface &surface : selected_region->fill_surfaces.surfaces) {
            if (surface.surface_type == expected_type && surface.bridge_angle == expected_bridge_angle &&
                !intersection_ex(ExPolygons{surface.expolygon}, ExPolygons{selected_polygon}).empty())
                retained_semantics = true;
        }
    });

    fixture.generate_support();

    REQUIRE(support_started);
    CHECK(retained_semantics);
    check_restored(*fixture.object, before);
}

TEST_CASE("Canceled support work restores Texture Mapping V2 geometry", "[TextureMapping][support-geometry]")
{
    const bool enable_support = GENERATE(false, true);
    CAPTURE(enable_support);
    SupportGeometryFixture fixture(enable_support);
    fixture.add_step();
    const auto before = snapshot(*fixture.object);
    bool support_started = false;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        if (status.percent == 50) {
            support_started = true;
            fixture.print.cancel();
        }
    });

    REQUIRE_THROWS_AS(fixture.generate_support(), CanceledException);

    REQUIRE(support_started);
    CHECK_FALSE(fixture.object->is_step_done(posSupportMaterial));
    check_restored(*fixture.object, before);
}
namespace {

struct MixedNozzleSupportFixture {
    TemporaryPrintDirectory temporary_directory;
    Model model;
    Print print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();

    // 0 = ordinary object, 1 = line-width mapping, 2 = V2 mapping.
    explicit MixedNozzleSupportFixture(int mapping = 2, bool cantilever = false)
    {
        config.set_key_value("filament_colour", new ConfigOptionStrings({"#00FFFF", "#FF00FF", "#FFFF00", "#000000"}));
        config.set_key_value("filament_diameter", new ConfigOptionFloats({1.75, 1.75, 1.75, 1.75}));
        config.set_key_value("filament_type", new ConfigOptionStrings({"PLA", "PLA", "PLA", "PLA"}));
        config.set_key_value("filament_soluble", new ConfigOptionBools({false, false, false, false}));
        config.set_key_value("filament_is_support", new ConfigOptionBools({false, false, false, false}));
        config.set("single_extruder_multi_material", false);
        config.set("support_filament_nozzle_mapping", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts({1, 2, 3, 4}));
        config.set_key_value("filament_map_2", new ConfigOptionInts({0, 1, 2, 3}));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4, 0.2, 0.6, 0.8}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.05, 0.05, 0.05, 0.05}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3, 0.15, 0.45, 0.6}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(16, 0.)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(8, 0.)));
        config.set_key_value("gcode_flavor", new ConfigOptionEnum<GCodeFlavor>(gcfKlipper));
        config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
        config.set("layer_height", 0.12);
        config.set("initial_layer_print_height", 0.12);
        config.set("wall_loops", 2);
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));
        config.set("top_shell_layers", 0);
        config.set("bottom_shell_layers", 0);
        config.set("machine_is_belt", false);
        config.set("enable_support", false);
        config.set("enforce_support_layers", 0);
        config.set("raft_layers", 0);
        config.set("support_filament", 0);
        config.set("support_interface_filament", 0);
        config.set("enable_prime_tower", false);
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(false));
        config.set("elefant_foot_compensation", 0.);
        config.set("enable_arc_fitting", false);
        config.set("skirt_loops", 0);
        config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
        config.set_key_value("enable_overhang_speed", new ConfigOptionBools({true, true, true, true}));
        config.set("texture_mapping_min_outer_wall_width", 0.32);
        config.set("texture_mapping_max_outer_wall_width", 0.95);
        config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));

        TextureMappingZone zone;
        zone.stable_id = 301;
        zone.component_ids = {1, 2, 3, 4};
        zone.sidewall_options.modulation_mode = mapping == 2 ?
            TextureMappingModulationMode::PerimeterPathV2 : TextureMappingModulationMode::LineWidth;
        TextureMappingManager manager;
        REQUIRE(manager.try_replace_zones({zone}, TextureMappingIdContext{4, 0}));
        config.set("texture_mapping_definitions", manager.serialize_definitions());

        ModelObject *object = model.add_object();
        object->name = "mixed-nozzle-texture-support";
        TriangleMesh mesh = make_cube(20., 20., cantilever ? 2. : .72);
        if (cantilever) {
            TriangleMesh upper = make_cube(20., 20., 2.);
            upper.translate(8.f, 0.f, 2.f);
            mesh.merge(upper);
        }
        ModelVolume *volume = object->add_volume(std::move(mesh));
        object->add_instance()->set_offset(Vec3d(30., 30., 0.));
        object->ensure_on_bed();
        object->config.set("extruder", 1);
        if (mapping != 0)
            REQUIRE(set_texture_mapping_object_binding(object->config, zone.stable_id));
        ImageTextureData texture;
        texture.image.width = texture.image.height = 1;
        texture.image.alpha_mode = RgbaRasterAlphaMode::Straight;
        texture.image.pixels_rgba = {0, 255, 255, 255};
        texture.triangle_uvs.resize(volume->mesh().its.indices.size());
        for (SurfaceTriangleUv &uv : texture.triangle_uvs) {
            uv.valid = 1;
            uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
        }
        REQUIRE(volume->surface_color_data.replace_image_texture(std::move(texture), volume->mesh().its));
        print.set_status_silent();
        print.set_no_check_flag(false);
    }

    PrintObject &apply()
    {
        print.apply(model, config);
        REQUIRE(print.objects().size() == 1);
        return *const_cast<PrintObject *>(print.objects().front());
    }
};

} // namespace

TEST_CASE("Disabled support permits mixed-nozzle objects and their skirts through GCode export",
          "[TextureMapping][support-geometry][imagemap-support-nozzle]")
{
    const int mapping = GENERATE(0, 1, 2);
    CAPTURE(mapping);
    MixedNozzleSupportFixture fixture(mapping);
    fixture.config.set("skirt_loops", 1);
    PrintObject &object = fixture.apply();
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK_FALSE(object.has_support_message());
    CHECK_FALSE(has_support_warning(object));
    CHECK(object.support_layers().empty());
    CHECK_FALSE(fixture.print.skirt().empty());

    const boost::filesystem::path path = boost::filesystem::path(temporary_dir()) / "mixed-nozzle-support.gcode";
    REQUIRE_NOTHROW(fixture.print.export_gcode(path.string(), nullptr));
    fixture.print.wait_for_gcode_write();
    std::ifstream input(path.string(), std::ios::binary);
    REQUIRE(input.good());
    const std::string output{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(output.find(";TYPE:Outer wall") != std::string::npos);
    CHECK(output.find("G1 X") != std::string::npos);
}

TEST_CASE("Mixed-nozzle ImageMap support detection still warns about a real cantilever",
          "[TextureMapping][support-geometry][imagemap-support-nozzle]")
{
    MixedNozzleSupportFixture fixture(2, true);
    PrintObject &object = fixture.apply();
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK(object.has_support_message());
    CHECK(has_support_warning(object));
    CHECK(object.support_layers().empty());
}

TEST_CASE("Support warnings belong to the support step when infill overlaps it", "[support-geometry][raft-warning]")
{
    const bool infill_finished = GENERATE(false, true);
    CAPTURE(infill_finished);
    PrintState<PrintObjectStep, posCount> state;
    std::mutex mutex;
    const auto check_cancel = [] {};
    REQUIRE(state.set_started(posSupportMaterial, mutex, check_cancel));
    REQUIRE(state.set_started(posInfill, mutex, check_cancel));
    if (infill_finished)
        state.set_done(posInfill, mutex, check_cancel);

    const auto report = [&](PrintObjectStep step, const char *message) {
        return state.step_add_warning(step, PrintStateBase::WarningLevel::NON_CRITICAL, message,
            PrintStateBase::SlicingNeedSupportOn, "enable_support", mutex);
    };
    CHECK_FALSE(report(posSlice, "step never started"));
    CHECK_FALSE(report(posCount, "invalid step"));
    CHECK(report(posSupportMaterial, "floating regions"));
    CHECK_FALSE(report(posSupportMaterial, "floating regions"));
    state.set_done(posSupportMaterial, mutex, check_cancel);
    if (!infill_finished)
        state.set_done(posInfill, mutex, check_cancel);

    CHECK(state.state_with_warnings(posInfill, mutex).warnings.empty());
    const auto support = state.state_with_warnings(posSupportMaterial, mutex);
    REQUIRE(support.warnings.size() == 1);
    CHECK(support.warnings.front().current);
    CHECK(support.warnings.front().message_id == PrintStateBase::SlicingNeedSupportOn);
    CHECK_FALSE(report(posSupportMaterial, "late warning"));
    {
        std::lock_guard<std::mutex> lock(mutex);
        REQUIRE(state.invalidate(posSupportMaterial, check_cancel));
    }
    CHECK_FALSE(report(posSupportMaterial, "invalidated warning"));
    REQUIRE(state.set_started(posSupportMaterial, mutex, check_cancel));
    CHECK(state.set_done(posSupportMaterial, mutex, check_cancel).second);
    CHECK(state.state_with_warnings(posSupportMaterial, mutex).warnings.empty());
}

TEST_CASE("Empty layer warnings follow the print step that collects the layers",
          "[support-geometry][step-warning-owner]")
{
    const char *sequence = GENERATE("by layer", "by object");
    CAPTURE(sequence);
    std::vector<int> notified_steps;
    MixedNozzleSupportFixture fixture(0);
    fixture.config.set_deserialize_strict("print_sequence", sequence);
    auto *model_object = fixture.model.objects.front();
    TriangleMesh upper = make_cube(20., 20., .72);
    upper.translate(0.f, 0.f, 3.f);
    model_object->add_volume(std::move(upper));
    // Sequential G-code uses the object overload only when multiple instances are printed.
    model_object->add_instance()->set_offset(Vec3d(90., 30., 0.));
    fixture.apply();
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        if ((status.flags & PrintBase::SlicingStatus::UPDATE_PRINT_STEP_WARNINGS) != 0 &&
            status.message_type == PrintStateBase::SlicingEmptyGcodeLayers)
            notified_steps.push_back(status.warning_step);
    });
    const auto count_warnings = [&](PrintStep step) {
        const auto state = fixture.print.step_state_with_warnings(step);
        return std::count_if(state.warnings.begin(), state.warnings.end(), [](const auto &warning) {
            return warning.current && warning.message_id == PrintStateBase::SlicingEmptyGcodeLayers &&
                   warning.level == PrintStateBase::WarningLevel::CRITICAL;
        });
    };

    REQUIRE_NOTHROW(fixture.print.process());
    CHECK(count_warnings(psSkirtBrim) == 1);
    CHECK(count_warnings(psGCodeExport) == 0);
    CHECK(notified_steps == std::vector<int>{psSkirtBrim});

    const auto path = boost::filesystem::path(temporary_dir()) / "empty-layer-warning.gcode";
    REQUIRE_NOTHROW(fixture.print.export_gcode(path.string(), nullptr));
    REQUIRE_NOTHROW(fixture.print.wait_for_gcode_write());
    CHECK(count_warnings(psSkirtBrim) == 1);
    CHECK(count_warnings(psGCodeExport) == 1);
    const std::vector<int> expected_steps{psSkirtBrim, psGCodeExport};
    CHECK(notified_steps == expected_steps);
}

TEST_CASE("Rafts preserve support warnings for unsupported model geometry", "[support-geometry][raft-warning]")
{
    const bool cantilever = GENERATE(false, true);
    CAPTURE(cantilever);
    MixedNozzleSupportFixture fixture(0, cantilever);
    fixture.config.set("support_filament", 1);
    fixture.config.set("support_interface_filament", 1);
    bool expect_warning = cantilever;
    SECTION("global raft") {
        fixture.config.set("raft_layers", 4);
    }
    SECTION("object raft with no global raft") {
        fixture.model.objects.front()->config.set("raft_layers", 4);
    }
    SECTION("support is enabled for the object") {
        fixture.config.set("raft_layers", 4);
        fixture.model.objects.front()->config.set("enable_support", true);
        expect_warning = false;
    }
    SECTION("the raft generator also provides enforced model support") {
        fixture.config.set("raft_layers", 4);
        fixture.config.set("enforce_support_layers", 50);
        expect_warning = false;
    }
    SECTION("support necessity checks are disabled") {
        fixture.config.set("raft_layers", 4);
        fixture.print.set_no_check_flag(true);
        expect_warning = false;
    }

    PrintObject &object = fixture.apply();
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK(object.has_support_message() == expect_warning);
    CHECK(has_support_warning(object) == expect_warning);
    const double first_model_z = object.get_layer(0)->print_z;
    CHECK(std::any_of(object.support_layers().begin(), object.support_layers().end(),
        [first_model_z](const SupportLayer *layer) {
            return layer->print_z < first_model_z && layer->support_fills.total_volume() > 0.;
        }));
    if (cantilever && object.has_support()) {
        CHECK(std::any_of(object.support_layers().begin(), object.support_layers().end(),
            [first_model_z](const SupportLayer *layer) {
                return layer->print_z >= first_model_z && layer->support_fills.total_volume() > 0.;
            }));
    }
}

TEST_CASE("Explicit physical support tools retain their nozzle diameters on a bound ImageMap object",
          "[TextureMapping][support-geometry][imagemap-support-nozzle]")
{
    MixedNozzleSupportFixture fixture(2, true);
    fixture.config.set("enable_support", true);
    fixture.config.set_deserialize_strict("support_type", "normal(auto)");
    fixture.config.set("support_filament", 1);
    fixture.config.set("support_interface_filament", 3);
    PrintObject &object = fixture.apply();
    CHECK(support_material_flow(&object).nozzle_diameter() == Approx(.4));
    CHECK(support_material_interface_flow(&object).nozzle_diameter() == Approx(.6));
    REQUIRE_NOTHROW(fixture.print.process());
    CHECK(std::any_of(object.support_layers().begin(), object.support_layers().end(),
        [](const SupportLayer *layer) { return !layer->support_fills.empty(); }));
}

TEST_CASE("Active automatic support retains the mixed-nozzle compatibility restriction",
          "[TextureMapping][support-geometry][imagemap-support-nozzle]")
{
    MixedNozzleSupportFixture fixture;
    fixture.config.set("enable_support", true);
    SECTION("different nozzle diameters remain rejected") {
        REQUIRE_THROWS_WITH(fixture.apply(),
            Catch::Matchers::Contains("Support filament candidates cannot use different nozzle diameters"));
    }
    SECTION("matching nozzle diameters still allow automatic support") {
        fixture.config.set_key_value("nozzle_diameter", new ConfigOptionFloats({.4, .4, .4, .4}));
        REQUIRE_NOTHROW(fixture.apply());
        REQUIRE_NOTHROW(fixture.print.process());
    }
}
