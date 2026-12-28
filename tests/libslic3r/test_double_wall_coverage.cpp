#include <catch2/catch.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include "libslic3r/DoubleWallCoverage.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/FDM/WipeTowerCreality.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PerimeterGenerator.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>
#include <stdexcept>

using namespace Slic3r;

namespace {

Polygon rectangle(double x0, double y0, double x1, double y1)
{
    return Polygon({Point::new_scale(x0, y0), Point::new_scale(x1, y0),
                    Point::new_scale(x1, y1), Point::new_scale(x0, y1)});
}

ExtrusionPath wall_path(double x0, double y0, double x1, double y1,
                        ExtrusionRole role = erExternalPerimeter, int inset = 0)
{
    ExtrusionPath path(role, 0.08, 0.42f, 0.2f);
    path.polyline = Polyline({Point::new_scale(x0, y0), Point::new_scale(x1, y1)});
    path.inset_idx = inset;
    return path;
}

bool generated_walls_are_missing(const ExPolygon& polygon)
{
    PrintRegionConfig region;
    PrintObjectConfig object;
    PrintConfig print;
    region.wall_loops.value = 2;
    region.wall_sequence.value = WallSequence::InnerOuter;
    region.only_one_wall_top.value = false;
    region.only_one_wall_first_layer.value = false;
    region.alternate_extra_wall.value = false;
    region.detect_thin_wall.value = false;
    region.detect_overhang_wall.value = false;
    region.wall_wall_overlap.value = 0.;

    SurfaceCollection slices;
    slices.surfaces.emplace_back(stInternal, polygon);
    LayerRegionPtrs compatible;
    ExtrusionEntityCollection loops, gaps;
    SurfaceCollection fills;
    ExPolygons fill_no_overlap;
    std::vector<LoopNode> nodes;
    const Flow inner_flow(0.45f, 0.2f, 0.4f);
    const Flow outer_flow(0.42f, 0.2f, 0.4f);
    PerimeterGenerator generator(&slices, &compatible, 0.2, 0.3, inner_flow,
        &region, &object, &print, false, &loops, &gaps, &fills, &fill_no_overlap, &nodes);
    generator.layer_id = 1;
    generator.ext_perimeter_flow = outer_flow;
    generator.solid_infill_flow = inner_flow;
    generator.process_classic();
    REQUIRE_FALSE(loops.empty());
    const double volume_before = loops.total_volume();
    const bool missing = has_unsupported_double_wall_sections(
        loops, {polygon}, 0.5 * (inner_flow.spacing() + outer_flow.spacing()));
    CHECK(loops.total_volume() == volume_before);
    return missing;
}

DynamicPrintConfig coverage_config(bool use_double_wall = true)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(2, 0.4);
    config.option<ConfigOptionFloats>("filament_diameter")->values.assign(2, 1.75);
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#ff0000", "#00ff00"};
    config.option<ConfigOptionStrings>("filament_type")->values.assign(2, "PLA");
    config.option<ConfigOptionBool>("support_filament_nozzle_mapping")->value = true;
    config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
    config.option<ConfigOptionInts>("filament_map")->values = {1, 2};
    config.option<ConfigOptionInts>("filament_map_2")->values = {0, 1};
    config.option<ConfigOptionInts>("filament_volume_map")->values.assign(2, 0);
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    config.set_key_value("wall_loops", new ConfigOptionInt(2));
    config.set_key_value("wall_filament", new ConfigOptionInt(use_double_wall ? 3 : 1));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    config.set_key_value("initial_layer_print_height", new ConfigOptionFloat(0.2));
    config.set_key_value("only_one_wall_top", new ConfigOptionBool(false));
    config.set_key_value("only_one_wall_first_layer", new ConfigOptionBool(false));
    config.set_key_value("detect_thin_wall", new ConfigOptionBool(false));
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, {"#ff0000", "#00ff00"});
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));
    return config;
}

void slice_box(Print& print, Model& model, const DynamicPrintConfig& config,
               double thickness, const std::string& name = "coverage-box.stl",
               const std::function<void(ModelObject&)>& configure_object = {})
{
    ModelObject* object = model.add_object();
    object->name = name;
    object->add_volume(make_cube(20., thickness, 1.2));
    object->add_instance();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    if (configure_object)
        configure_object(*object);
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(print.objects().size() == 1);
    REQUIRE(print.objects().front()->layers().size() >= 3);
}

} // namespace

TEST_CASE("Double-wall coverage checks actual classic walls on thick and thin geometry", "[DoubleWallCoverage]")
{
    CHECK_FALSE(generated_walls_are_missing(ExPolygon(rectangle(0., 0., 20., 20.))));
    CHECK(generated_walls_are_missing(ExPolygon(rectangle(0., 0., 20., 0.8))));
}

TEST_CASE("Double-wall coverage finds a local narrow extension beside a healthy thick area", "[DoubleWallCoverage]")
{
    ExPolygon polygon(Polygon({Point::new_scale(0., 0.), Point::new_scale(8., 0.),
        Point::new_scale(8., 3.6), Point::new_scale(20., 3.6), Point::new_scale(20., 4.4),
        Point::new_scale(8., 4.4), Point::new_scale(8., 8.), Point::new_scale(0., 8.)}));
    CHECK(generated_walls_are_missing(polygon));
}

TEST_CASE("Double-wall coverage accepts a nearby inner wall independent of traversal order", "[DoubleWallCoverage]")
{
    const bool reversed = GENERATE(false, true);
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0., 0.2, 12., 0.2));
    walls.append(wall_path(0., 0.6, 12., 0.6, erPerimeter, 1));
    if (reversed) {
        std::reverse(walls.entities.begin(), walls.entities.end());
        for (ExtrusionEntity* wall : walls.entities)
            wall->reverse();
    }
    CHECK_FALSE(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 13., 8.))}, 0.4));
}

TEST_CASE("Double-wall coverage never substitutes the opposite exterior for an inner wall", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0., 0.2, 12., 0.2));
    walls.append(wall_path(12., 0.6, 0., 0.6));
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 13., 0.8))}, 0.4));
}

TEST_CASE("Double-wall coverage never substitutes gap fill or infill for an inner wall", "[DoubleWallCoverage]")
{
    const ExtrusionRole role = GENERATE(erGapFill, erSolidInfill, erInternalInfill);
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0., 0.2, 12., 0.2));
    walls.append(wall_path(0., 0.6, 12., 0.6, role, 1));
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 13., 8.))}, 0.4));
}

TEST_CASE("Double-wall coverage does not combine disconnected short sections", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0., 0.2, 0.4, 0.2));
    walls.append(wall_path(3., 0.2, 3.4, 0.2));
    walls.append(wall_path(6., 0.2, 6.4, 0.2));
    CHECK_FALSE(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 8., 8.))}, 0.4));
}


TEST_CASE("Double-wall coverage joins touching variable-width thin-wall paths", "[DoubleWallCoverage]")
{
    const bool reversed = GENERATE(false, true);
    ExtrusionEntityCollection walls;
    for (int i = 0; i < 3; ++i) {
        ExtrusionPath path = wall_path(0.4 * i, 0.2, 0.4 * (i + 1), 0.2);
        path.width = 0.3f + 0.05f * i;
        if (reversed && i != 1)
            path.reverse();
        walls.append(path);
    }
    // Start with the middle fragment so assembly cannot rely on entity order.
    std::swap(walls.entities[0], walls.entities[1]);
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 8., 8.))}, 0.4));
}

TEST_CASE("Double-wall coverage joins an exact cycle of open thin-wall paths", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0.2, 0.2, 0.5, 0.2));
    walls.append(wall_path(0.5, 0.5, 0.5, 0.2));
    walls.append(wall_path(0.2, 0.5, 0.5, 0.5));
    walls.append(wall_path(0.2, 0.2, 0.2, 0.5));
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(0., 0., 1., 1.))}, 0.4));
}

TEST_CASE("Double-wall coverage does not join through a thin-wall branch or a closed loop", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    SECTION("an ambiguous branch") {
        walls.append(wall_path(0., 1., 0.6, 1.));
        walls.append(wall_path(0.6, 1., 1.2, 1.));
        walls.append(wall_path(0.6, 1., 0.6, 1.6));
    }
    SECTION("an already closed loop") {
        ExtrusionPath loop = wall_path(0., 0., 0., 0.);
        loop.polyline = rectangle(0.2, 0.2, 0.4, 0.4).split_at_first_point();
        walls.append(loop);
        walls.append(wall_path(0.2, 0.2, 0.2, 0.8));
    }
    CHECK_FALSE(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 2., 2.))}, 0.4));
}

TEST_CASE("Double-wall coverage cannot pair walls across empty space", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    walls.append(wall_path(1., 0.2, 11., 0.2));
    walls.append(wall_path(1., 0.6, 11., 0.6, erPerimeter, 1));
    ExPolygons material;
    SECTION("separate islands") {
        material = {ExPolygon(rectangle(0., 0., 12., 0.3)), ExPolygon(rectangle(0., 0.5, 12., 2.))};
    }
    SECTION("a hole in the same island") {
        ExPolygon island(rectangle(0., 0., 12., 2.));
        Polygon hole = rectangle(0.5, 0.3, 11.5, 0.5);
        hole.reverse();
        island.holes.push_back(std::move(hole));
        material.push_back(std::move(island));
    }
    CHECK(has_unsupported_double_wall_sections(walls, material, 0.4));
}

TEST_CASE("Double-wall coverage inherits loop and collection insets on overhang paths", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    ExtrusionPath outer_path = wall_path(0., 0., 1., 0., erOverhangPerimeter, -1);
    outer_path.polyline = rectangle(0.2, 0.2, 11.8, 7.8).split_at_first_point();
    auto* outer = new ExtrusionLoop(std::move(outer_path));
    outer->inset_idx = 0;
    walls.entities.push_back(outer);
    auto* inner_group = new ExtrusionEntityCollection;
    inner_group->inset_idx = 1;
    auto* inner = new ExtrusionMultiPath;
    ExtrusionPath inner_path = wall_path(0., 0., 1., 0., erOverhangPerimeter, -1);
    inner_path.polyline = rectangle(0.6, 0.6, 11.4, 7.4).split_at_first_point();
    inner_path.reverse();
    inner->paths.push_back(std::move(inner_path));
    inner_group->entities.push_back(inner);
    walls.entities.insert(walls.entities.begin(), inner_group);
    CHECK_FALSE(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(0., 0., 12., 8.))}, 0.4));
    inner_group->clear();
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(0., 0., 12., 8.))}, 0.4));
}

TEST_CASE("Double-wall coverage ignores tiny gaps but reports a sustained missing run", "[DoubleWallCoverage]")
{
    const double gap = GENERATE(0.2, 3.);
    ExtrusionEntityCollection walls;
    ExtrusionPath exterior = wall_path(0., 0.2, 12., 0.2);
    // Fragmenting one straight exterior must not reset the missing-run length.
    exterior.polyline.points.clear();
    for (int i = 0; i <= 120; ++i)
        exterior.polyline.points.push_back(Point::new_scale(0.1 * i, 0.2));
    walls.append(exterior);
    walls.append(wall_path(0., 0.6, 6. - gap / 2., 0.6, erPerimeter, 1));
    walls.append(wall_path(6. + gap / 2., 0.6, 12., 0.6, erPerimeter, 1));
    CHECK(has_unsupported_double_wall_sections(walls, {ExPolygon(rectangle(-1., 0., 13., 8.))}, 0.4) == (gap > 1.));
}

TEST_CASE("Ignored top regions interrupt unsupported runs without hiding neighboring runs", "[DoubleWallCoverage]")
{
    const bool split_path = GENERATE(false, true);
    const double ignored_end = GENERATE(1.25, 2.25);
    CAPTURE(split_path, ignored_end);
    ExtrusionEntityCollection walls;
    if (split_path) {
        walls.append(wall_path(0., 0.2, 1.5, 0.2));
        walls.append(wall_path(1.5, 0.2, 3., 0.2));
    } else {
        walls.append(wall_path(0., 0.2, 3., 0.2));
    }
    const ExPolygons domain{ExPolygon(rectangle(-1., 0., 4., 8.))};
    const ExPolygons ignored{ExPolygon(rectangle(0.75, 0., ignored_end, 0.4))};
    // Ignoring the middle must not join the two short end runs. A long
    // unmasked run on the right must still be detected beside that mask.
    CHECK(has_unsupported_double_wall_sections(walls, domain, 0.4, 1., {}, ignored) == (ignored_end < 2.));
}

TEST_CASE("Double-wall coverage honors cancellation during inspection", "[DoubleWallCoverage]")
{
    ExtrusionEntityCollection walls;
    walls.append(wall_path(0., 0.2, 12., 0.2));
    CHECK_THROWS_AS(has_unsupported_double_wall_sections(walls,
        {ExPolygon(rectangle(-1., 0., 13., 8.))}, 0.4, 1.,
        [] { throw std::runtime_error("cancelled"); }), std::runtime_error);
}

TEST_CASE("Double-wall coverage reports affected object and actual layer range after slicing", "[DoubleWallCoverage]")
{
    Model model;
    Print print;
    slice_box(print, model, coverage_config(), 0.8, "thin plate.stl");
    const auto warnings = collect_double_wall_coverage_warnings(print);
    REQUIRE(warnings.size() == 1);
    const PrintObject* object = print.objects().front();
    CHECK(warnings.front().object_id == object->model_object()->id());
    CHECK(warnings.front().object_name == "thin plate.stl");
    CHECK(warnings.front().affected_layers == object->layers().size());
    CHECK(warnings.front().first_layer == 1);
    CHECK(warnings.front().last_layer == object->layers().size());
    CHECK(warnings.front().first_print_z == Approx(object->layers().front()->print_z));
    CHECK(warnings.front().last_print_z == Approx(object->layers().back()->print_z));
    CHECK_FALSE(object->layers().front()->regions().front()->perimeters.empty());
}

TEST_CASE("Double-wall coverage leaves healthy and unassigned double-wall recipes quiet", "[DoubleWallCoverage]")
{
    Model model;
    Print print;
    SECTION("a healthy assigned cuboid") {
        slice_box(print, model, coverage_config(), 20.);
    }
    SECTION("a thin ordinary object with an unused double-wall recipe") {
        slice_box(print, model, coverage_config(false), 0.8);
    }
    CHECK(collect_double_wall_coverage_warnings(print).empty());
}

TEST_CASE("Double-wall coverage accepts intentional single-wall first and top layers", "[DoubleWallCoverage]")
{
    const unsigned options = GENERATE(1u, 2u, 3u);
    CAPTURE(options);
    DynamicPrintConfig config = coverage_config();
    config.set_key_value("only_one_wall_first_layer", new ConfigOptionBool((options & 1u) != 0));
    config.set_key_value("only_one_wall_top", new ConfigOptionBool((options & 2u) != 0));
    Model model;
    Print print;
    slice_box(print, model, config, 20.);
    CHECK(collect_double_wall_coverage_warnings(print).empty());
}

TEST_CASE("Double-wall coverage still reports thin middle layers after first and top exclusions", "[DoubleWallCoverage]")
{
    DynamicPrintConfig config = coverage_config();
    config.set_key_value("only_one_wall_first_layer", new ConfigOptionBool(true));
    config.set_key_value("only_one_wall_top", new ConfigOptionBool(true));
    Model model;
    Print print;
    slice_box(print, model, config, 0.8, "thin middle layers.stl");
    const auto& layers = print.objects().front()->layers();
    REQUIRE(layers.size() == 6);
    const auto warnings = collect_double_wall_coverage_warnings(print);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().affected_layers == layers.size() - 2);
    CHECK(warnings.front().first_layer == 2);
    CHECK(warnings.front().last_layer == layers.size() - 1);
    CHECK(warnings.front().first_print_z == Approx(layers[1]->print_z));
    CHECK(warnings.front().last_print_z == Approx(layers[layers.size() - 2]->print_z));
}

TEST_CASE("A local single-wall top does not hide a thin feature on the same layer", "[DoubleWallCoverage]")
{
    const bool connected = GENERATE(false, true);
    const double extension_thickness = GENERATE(0.8, 20.);
    const bool minimal_top_margin = GENERATE(false, true);
    CAPTURE(connected, extension_thickness, minimal_top_margin);
    DynamicPrintConfig config = coverage_config();
    config.set_key_value("only_one_wall_top", new ConfigOptionBool(true));
    if (minimal_top_margin) {
        config.set_key_value("min_width_top_surface", new ConfigOptionFloatOrPercent(0., true));
        config.set_key_value("external_infill_margin", new ConfigOptionFloatOrPercent(0.01, false));
    }
    Model model;
    Print print;
    // The short thick block exposes a terrace at Z=1.2 while the tall
    // extension continues to Z=2.4. Both use the same double-wall recipe.
    slice_box(print, model, config, 20., "terrace and extension.stl", [&](ModelObject& object) {
        TriangleMesh extension = make_cube(20., extension_thickness, 2.4);
        extension.translate(connected ? 20.f : 30.f, float((20. - extension_thickness) / 2.), 0.f);
        object.add_volume(extension);
    });
    const auto& layers = print.objects().front()->layers();
    REQUIRE(layers.size() == 12);
    CHECK(layers[5]->print_z == Approx(1.2));
    REQUIRE(layers[5]->upper_layer != nullptr);
    const auto warnings = collect_double_wall_coverage_warnings(print);
    if (extension_thickness > 1.) {
        CHECK(warnings.empty());
    } else {
        REQUIRE(warnings.size() == 1);
        // Every layer below the top still contains an unsupported thin
        // section, including the layer with the thick block's local top.
        CHECK(warnings.front().first_layer == 1);
        CHECK(warnings.front().last_layer == layers.size() - 1);
        CHECK(warnings.front().affected_layers == layers.size() - 1);
    }
}

TEST_CASE("Double-wall coverage does not exempt regions where single-wall options do not apply", "[DoubleWallCoverage]")
{
    const bool first_layer_setting = GENERATE(false, true);
    const double thickness = GENERATE(0.8, 20.);
    CAPTURE(first_layer_setting, thickness);
    const char* option = first_layer_setting ? "only_one_wall_first_layer" : "only_one_wall_top";
    Model model;
    Print print;
    // The constant cross-section is fully covered on these middle layers.
    // Neither the first-layer nor top-surface option reduces their wall count.
    slice_box(print, model, coverage_config(), thickness, "regional settings.stl",
        [&](ModelObject& object) {
            ModelConfig& range = object.layer_config_ranges[{0.4, 0.8}];
            // Height-range slicing expects an explicit layer_height even
            // when this range only overrides a perimeter option.
            range.set_key_value("layer_height", new ConfigOptionFloat(0.2));
            range.set_key_value(option, new ConfigOptionBool(true));
        });
    const auto& layers = print.objects().front()->layers();
    size_t enabled_regions = 0;
    for (size_t layer_number = 0; layer_number < layers.size(); ++layer_number) {
        for (const LayerRegion* region : layers[layer_number]->regions()) {
            if (region->perimeters.empty())
                continue;
            const PrintRegionConfig& config = region->region().config();
            const bool enabled = first_layer_setting ? config.only_one_wall_first_layer.value : config.only_one_wall_top.value;
            if (enabled) {
                ++enabled_regions;
                CHECK(layer_number > 0);
                CHECK(layer_number + 1 < layers.size());
                CHECK(layers[layer_number]->id() > 0);
            }
        }
    }
    REQUIRE(enabled_regions > 0);
    const auto warnings = collect_double_wall_coverage_warnings(print);
    if (thickness > 1.) {
        // A configured option alone cannot create a coverage advisory.
        CHECK(warnings.empty());
    } else {
        REQUIRE(warnings.size() == 1);
        CHECK(warnings.front().affected_layers == layers.size());
    }
}

TEST_CASE("Double-wall coverage still reports a single wall outside top and first-layer exceptions", "[DoubleWallCoverage]")
{
    DynamicPrintConfig config = coverage_config();
    config.set_key_value("wall_loops", new ConfigOptionInt(1));
    Model model;
    Print print;
    slice_box(print, model, config, 20.);
    const auto warnings = collect_double_wall_coverage_warnings(print);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().affected_layers == print.objects().front()->layers().size());
}

TEST_CASE("Double-wall coverage uses regional overrides for first and top-layer exceptions", "[DoubleWallCoverage]")
{
    DynamicPrintConfig config = coverage_config();
    config.set_key_value("only_one_wall_top", new ConfigOptionBool(true));
    config.set_key_value("only_one_wall_first_layer", new ConfigOptionBool(true));
    Model model;
    Print print;
    slice_box(print, model, config, 0.8, "overridden settings.stl", [](ModelObject& object) {
        object.volumes.front()->config.set_key_value("only_one_wall_top", new ConfigOptionBool(false));
        object.volumes.front()->config.set_key_value("only_one_wall_first_layer", new ConfigOptionBool(false));
    });
    const auto warnings = collect_double_wall_coverage_warnings(print);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().affected_layers == print.objects().front()->layers().size());
    CHECK(warnings.front().first_layer == 1);
    CHECK(warnings.front().last_layer == print.objects().front()->layers().size());
}

TEST_CASE("Mixed color sublayers leave double-wall warning model layer numbers unchanged", "[DoubleWallCoverage]")
{
    std::vector<double> reference_print_z;
    DoubleWallCoverageWarning reference_warning;
    for (const bool enable_sublayers : {false, true}) {
        CAPTURE(enable_sublayers);
        DynamicPrintConfig config = coverage_config();
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(enable_sublayers));
        MixedFilamentManager manager;
        manager.add_custom_filament(1, 2, 50, {"#ff0000", "#00ff00"});
        manager.mixed_filaments().front().inner_wall_filaments = {2};
        config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));
        Model model;
        Print print;
        slice_box(print, model, config, 0.8, "mixed outer thin plate.stl");
        const auto warnings = collect_double_wall_coverage_warnings(print);
        REQUIRE(warnings.size() == 1);
        const auto& layers = print.objects().front()->layers();
        std::vector<double> print_z;
        for (const Layer* layer : layers)
            print_z.push_back(layer->print_z);
        CHECK(warnings.front().affected_layers == layers.size());
        CHECK(warnings.front().first_layer == 1);
        CHECK(warnings.front().last_layer == layers.size());
        if (!enable_sublayers) {
            reference_print_z = print_z;
            reference_warning = warnings.front();
        } else {
            CHECK(print_z == reference_print_z);
            CHECK(warnings.front().affected_layers == reference_warning.affected_layers);
            CHECK(warnings.front().first_layer == reference_warning.first_layer);
            CHECK(warnings.front().last_layer == reference_warning.last_layer);
            CHECK(warnings.front().first_print_z == Approx(reference_warning.first_print_z));
            CHECK(warnings.front().last_print_z == Approx(reference_warning.last_print_z));
        }
    }
}

TEST_CASE("Double-wall export warning preserves output and clears after geometry repair", "[DoubleWallCoverage]")
{
    struct TemporaryGCode {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("double-wall-coverage-%%%%-%%%%-%%%%.gcode");
        ~TemporaryGCode()
        {
            boost::system::error_code error;
            boost::filesystem::remove(path, error);
            boost::filesystem::remove(path.string() + ".tmp", error);
        }
    } thin_output, repaired_output;

    Model model;
    Print print;
    DynamicPrintConfig config = coverage_config();
    slice_box(print, model, config, 0.8, "thin plate.stl");
    const auto current_coverage_warnings = [&print] {
        auto warnings = print.step_state_with_warnings(psGCodeExport).warnings;
        warnings.erase(std::remove_if(warnings.begin(), warnings.end(), [](const auto& warning) {
            return !warning.current || warning.message_id != PrintStateBase::SlicingDoubleWallCoverage;
        }), warnings.end());
        return warnings;
    };
    // Generating perimeters alone must not publish the post-export advisory.
    REQUIRE(current_coverage_warnings().empty());
    REQUIRE_FALSE(boost::filesystem::exists(thin_output.path));
    std::atomic<size_t> coverage_notifications{0};
    std::atomic<bool> notification_followed_file_publication{true};
    std::atomic<bool> notification_was_noncritical{true};
    boost::filesystem::path active_output = thin_output.path;
    print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.message_type != PrintStateBase::SlicingDoubleWallCoverage)
            return;
        ++coverage_notifications;
        if (!boost::filesystem::is_regular_file(active_output))
            notification_followed_file_publication = false;
        if (status.warning_level != PrintStateBase::WarningLevel::NON_CRITICAL)
            notification_was_noncritical = false;
    });

    GCodeProcessorResult thin_result;
    REQUIRE_NOTHROW(print.export_gcode(thin_output.path.string(), &thin_result, nullptr));
    print.wait_for_gcode_write();
    REQUIRE(print.finished());
    REQUIRE(boost::filesystem::is_regular_file(thin_output.path));
    CHECK(boost::filesystem::file_size(thin_output.path) > 0);
    CHECK_FALSE(thin_result.moves.empty());
    const auto warnings = current_coverage_warnings();
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().level == PrintStateBase::WarningLevel::NON_CRITICAL);
    CHECK(warnings.front().message.find("thin plate.stl") != std::string::npos);
    CHECK(coverage_notifications.load() == 1);
    CHECK(notification_followed_file_publication.load());
    CHECK(notification_was_noncritical.load());

    // Repair this same model and Print, exercising normal apply invalidation
    // rather than constructing a new Print with an initially empty warning set.
    ModelObject* object = model.objects.front();
    object->volumes.front()->set_scaling_factor(Vec3d(1., 25., 1.));
    object->invalidate_bounding_box();
    REQUIRE(print.apply(model, config) != PrintBase::APPLY_STATUS_UNCHANGED);
    CHECK(current_coverage_warnings().empty());
    REQUIRE_NOTHROW(print.process());
    REQUIRE(collect_double_wall_coverage_warnings(print).empty());
    CHECK(current_coverage_warnings().empty());
    active_output = repaired_output.path;
    GCodeProcessorResult repaired_result;
    REQUIRE_NOTHROW(print.export_gcode(repaired_output.path.string(), &repaired_result, nullptr));
    print.wait_for_gcode_write();
    REQUIRE(print.finished());
    CHECK(boost::filesystem::is_regular_file(thin_output.path));
    REQUIRE(boost::filesystem::is_regular_file(repaired_output.path));
    CHECK(boost::filesystem::file_size(repaired_output.path) > 0);
    CHECK_FALSE(repaired_result.moves.empty());
    CHECK(current_coverage_warnings().empty());
    CHECK(coverage_notifications.load() == 1);
}

TEST_CASE("A zero-change Creality tower does not dereference an empty offset", "[DoubleWallCoverage][ThinDoubleWallTower]")
{
    PrintConfig config;
    config.apply(coverage_config(), true);
    config.printer_model.value = "Creality K2 Plus";
    config.enable_prime_tower.value = true;
    config.prime_tower_width.value = 35.;
    config.prime_tower_brim_width.value = 3.;
    config.prime_tower_enable_framework.value = false;
    config.filament_adhesiveness_category.values = {0, 0};
    PrintRegionConfig region;
    WipeTowerCreality tower(config, region, 0, Vec3d::Zero(), {{0.f, 0.f}, {0.f, 0.f}}, 0);
    tower.set_extruder(0, config);
    tower.set_extruder(1, config);
    tower.set_filament_categories(config.filament_adhesiveness_category.values);
    // A requested mixed inner wall can disappear on a 0.4 mm feature. Its
    // surviving external paths leave a scheduled layer with no tool change.
    for (int layer = 1; layer <= 6; ++layer)
        tower.plan_toolchange(0.2f * layer, 0.2f, 0, 0);
    std::vector<std::vector<WipeTower::ToolChangeResult>> results;
    REQUIRE_NOTHROW(tower.generate(results));
    CHECK(tower.get_number_of_toolchanges() == 0);
}

TEST_CASE("A painted 0.4 mm double-wall plate reports empty paths or exports supported thin walls",
          "[DoubleWallCoverage][ThinDoubleWallTower]")
{
    const bool detect_thin_wall = GENERATE(false, true);
    const bool mixed_inner = GENERATE(false, true);
    CAPTURE(detect_thin_wall, mixed_inner);
    DynamicPrintConfig config = coverage_config(false);
    // Match the failing single-nozzle CFS configuration. Both physical
    // filaments share one nozzle; a virtual inner recipe is not another nozzle.
    config.set_num_extruders(1);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values = {0.4};
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionBool>("support_filament_nozzle_mapping")->value = false;
    config.option<ConfigOptionInts>("filament_map")->values = {1, 1};
    config.option<ConfigOptionInts>("filament_map_2")->values = {0, 0};
    config.set_key_value("printer_model", new ConfigOptionString("Creality K2 Plus"));
    config.set_key_value("multicolor_method", new ConfigOptionBool(true));
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    config.set_key_value("prime_tower_enable_framework", new ConfigOptionBool(false));
    config.set_key_value("prime_tower_width", new ConfigOptionFloat(40.));
    config.set_key_value("prime_tower_brim_width", new ConfigOptionFloat(3.));
    config.set_key_value("prime_volume", new ConfigOptionFloat(45.));
    config.set_key_value("prime_tower_rib_wall", new ConfigOptionBool(true));
    config.set_key_value("prime_tower_skip_points", new ConfigOptionBool(true));
    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(false));
    config.set_key_value("detect_thin_wall", new ConfigOptionBool(detect_thin_wall));
    config.set_key_value("only_one_wall_top", new ConfigOptionBool(true));
    config.set_deserialize_strict("initial_layer_line_width", "0.5");
    config.set_deserialize_strict("outer_wall_line_width", "0.42");
    config.set_deserialize_strict("inner_wall_line_width", "0.45");
    config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{0., 45., 45., 0.});
    config.set_key_value("filament_minimal_purge_on_wipe_tower", new ConfigOptionFloats{15., 15.});
    config.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, {"#ff0000", "#00ff00"}); // Public F3 owner.
    manager.mixed_filaments()[0].inner_wall_filaments = {2};
    if (mixed_inner) {
        manager.add_custom_filament(1, 2, 50, {"#ff0000", "#00ff00"}); // Mixed inner F4.
        manager.mixed_filaments()[0].inner_wall_filaments = {4};
        manager.mixed_filaments()[1].internal = true;
        manager.mixed_filaments()[1].inner_wall_owner_stable_id = manager.mixed_filaments()[0].stable_id;
    }
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));

    Model model;
    ModelObject* object = model.add_object();
    object->name = "painted 0.4 mm plate.stl";
    ModelVolume* volume = object->add_volume(make_cube(20., 0.4, 1.2));
    object->add_instance();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    TriangleSelector selector(volume->mesh());
    for (size_t facet = 0; facet < volume->mesh().its.indices.size(); ++facet)
        selector.set_facet(static_cast<int>(facet), EnforcerBlockerType::Extruder3);
    REQUIRE(volume->mmu_segmentation_facets.set(selector));
    object->ensure_on_bed();
    Print print;
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();

    struct TemporaryGCode {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("thin-double-wall-%%%%-%%%%-%%%%.gcode");
        ~TemporaryGCode()
        {
            boost::system::error_code error;
            boost::filesystem::remove(path, error);
            boost::filesystem::remove(path.string() + ".tmp", error);
        }
    } output;
    if (!detect_thin_wall) {
        // No printable model paths remain. Report a normal slicing failure,
        // instead of constructing an empty tower or publishing a tower-only file.
        bool reported_slicing_error = false;
        try {
            print.process();
        } catch (const SlicingError&) {
            reported_slicing_error = true;
        } catch (const SlicingErrors& errors) {
            // The serial/parallel step wrapper may aggregate normal slicing errors.
            REQUIRE_FALSE(errors.errors_.empty());
            reported_slicing_error = true;
        }
        REQUIRE(reported_slicing_error);
        CHECK_FALSE(print.finished());
        CHECK_FALSE(boost::filesystem::exists(output.path));
        CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
        return;
    }

    REQUIRE_NOTHROW(print.process());
    REQUIRE(print.objects().size() == 1);
    REQUIRE_FALSE(print.objects().front()->layers().empty());
    // Thin-wall detection preserves only the outer physical color. The missing
    // inner selection must not leave an executable multi-color tower plan.
    CHECK_FALSE(print.tool_ordering().has_wipe_tower());
    CHECK(print.wipe_tower_data().tool_changes.empty());
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(print.export_gcode(output.path.string(), &result, nullptr));
    print.wait_for_gcode_write();
    CHECK(print.finished());
    REQUIRE(boost::filesystem::is_regular_file(output.path));
    CHECK(boost::filesystem::file_size(output.path) > 0);
    CHECK_FALSE(result.moves.empty());
    boost::nowide::ifstream gcode_file(output.path.string());
    REQUIRE(gcode_file.is_open());
    const std::string generated_gcode((std::istreambuf_iterator<char>(gcode_file)), std::istreambuf_iterator<char>());
    CHECK(generated_gcode.find(GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start)) == std::string::npos);
    CHECK(generated_gcode.find(GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End)) == std::string::npos);
    size_t coverage_warnings = 0;
    for (const auto& warning : print.step_state_with_warnings(psGCodeExport).warnings) {
        if (warning.current && warning.message_id == PrintStateBase::SlicingDoubleWallCoverage) {
            ++coverage_warnings;
            CHECK(warning.level == PrintStateBase::WarningLevel::NON_CRITICAL);
        }
    }
    CHECK(coverage_warnings == 1);
}

TEST_CASE("A Creality tower with actual material changes retains printable geometry",
          "[DoubleWallCoverage][ThinDoubleWallTower]")
{
    PrintConfig config;
    config.apply(coverage_config(), true);
    config.printer_model.value = "Creality K2 Plus";
    config.nozzle_diameter.values = {0.4};
    config.support_filament_nozzle_mapping.value = false;
    config.filament_map.values = {1, 1};
    config.filament_map_2.values = {0, 0};
    config.multicolor_method.value = true;
    config.enable_prime_tower.value = true;
    config.prime_tower_width.value = 40.;
    config.prime_tower_brim_width.value = 3.;
    config.prime_tower_enable_framework.value = false;
    config.filament_adhesiveness_category.values = {0, 0};
    PrintRegionConfig region;
    WipeTowerCreality tower(config, region, 0, Vec3d::Zero(), {{0.f, 45.f}, {45.f, 0.f}}, 0);
    tower.set_extruder(0, config);
    tower.set_extruder(1, config);
    tower.set_filament_categories(config.filament_adhesiveness_category.values);
    unsigned int current_tool = 0;
    for (int layer = 1; layer <= 6; ++layer) {
        const unsigned int next_tool = 1 - current_tool;
        tower.plan_toolchange(0.2f * layer, 0.2f, current_tool, next_tool, 45.f, 45.f);
        current_tool = next_tool;
    }
    std::vector<std::vector<WipeTower::ToolChangeResult>> results;
    REQUIRE_NOTHROW(tower.generate(results));
    CHECK(tower.get_number_of_toolchanges() > 0);
    CHECK(std::isfinite(tower.get_depth()));
    CHECK(tower.get_depth() > 0.);
    bool has_printable_extrusion = false;
    bool finite_positions = true;
    for (const auto& layer : results)
        for (const auto& change : layer)
            for (const auto& extrusion : change.extrusions) {
                finite_positions &= extrusion.pos.allFinite();
                has_printable_extrusion |= extrusion.width > 0.f;
            }
    CHECK(has_printable_extrusion);
    CHECK(finite_positions);
    const auto used_filament = tower.get_used_filament();
    REQUIRE(used_filament.size() >= 2);
    CHECK(used_filament[0] > 0.f);
    CHECK(used_filament[1] > 0.f);
}
