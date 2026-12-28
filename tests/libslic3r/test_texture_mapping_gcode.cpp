#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/GCode/CoolingBuffer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

struct OuterWallSpeedAudit {
    size_t extrusions = 0;
    size_t narrow_extrusions = 0;
    size_t narrow_arc_extrusions = 0;
    size_t internal_travels_followed_by_extrusion = 0;
    double maximum_feedrate = 0.;
    std::vector<std::string> excessive_speed_lines;
};

// Inspect the final firmware command stream, including modal F and E. In
// particular, an F-only restoration may disappear during cooling rewriting.
OuterWallSpeedAudit audit_outer_wall_speed(const std::string &gcode, double maximum_feedrate)
{
    OuterWallSpeedAudit result;
    bool relative_e = false, outer_wall = false, had_outer_extrusion = false;
    bool pending_internal_travel = false;
    double feedrate = 0., x = 0., y = 0., e = 0., width = 0.;
    std::istringstream input(gcode);
    std::string line;
    while (std::getline(input, line)) {
        if (line.compare(0, 13, ";LAYER_CHANGE") == 0 || line.compare(0, 9, "; CHANGE_") == 0) {
            had_outer_extrusion = false;
            pending_internal_travel = false;
        }
        if (line.compare(0, 6, ";TYPE:") == 0) {
            outer_wall = line.compare(6, 10, "Outer wall") == 0;
            if (!outer_wall) {
                had_outer_extrusion = false;
                pending_internal_travel = false;
            }
        }
        if (line.compare(0, 7, ";WIDTH:") == 0)
            width = std::stod(line.substr(7));
        if (line.compare(0, 11, ";WIPE_START") == 0) {
            had_outer_extrusion = false;
            pending_internal_travel = false;
        }
        const size_t comment = line.find(';');
        std::istringstream words(line.substr(0, comment));
        std::string command;
        if (!(words >> command))
            continue;
        if (command == "M82") { relative_e = false; continue; }
        if (command == "M83") { relative_e = true; continue; }
        if (!command.empty() && command.front() == 'T') {
            had_outer_extrusion = false;
            pending_internal_travel = false;
        }
        const bool motion = command == "G0" || command == "G1" || command == "G2" || command == "G3";
        if (!motion && command != "G92")
            continue;
        double target_x = x, target_y = y, target_e = e;
        bool has_e = false;
        std::string word;
        while (words >> word) {
            if (word.size() < 2)
                continue;
            const double value = std::stod(word.substr(1));
            switch (word.front()) {
            case 'X': target_x = value; break;
            case 'Y': target_y = value; break;
            case 'E': target_e = value; has_e = true; break;
            case 'F': feedrate = value; break;
            default: break;
            }
        }
        if (command == "G92") {
            if (has_e) e = target_e;
            continue;
        }
        const double delta_e = has_e ? (relative_e ? target_e : target_e - e) : 0.;
        if (has_e)
            e = relative_e ? e + target_e : target_e;
        const bool xy_motion = std::hypot(target_x - x, target_y - y) > 1e-8 ||
            command == "G2" || command == "G3";
        if (outer_wall && xy_motion && delta_e > 0.) {
            ++result.extrusions;
            result.narrow_extrusions += width < 0.9;
            result.narrow_arc_extrusions += width < 0.9 && (command == "G2" || command == "G3");
            result.maximum_feedrate = std::max(result.maximum_feedrate, feedrate);
            if (pending_internal_travel)
                ++result.internal_travels_followed_by_extrusion;
            if (feedrate <= 0. || feedrate > maximum_feedrate + 0.5) {
                if (result.excessive_speed_lines.size() < 8)
                    result.excessive_speed_lines.push_back(line);
            }
            had_outer_extrusion = true;
            pending_internal_travel = false;
        } else if (outer_wall && xy_motion && !has_e && had_outer_extrusion) {
            pending_internal_travel = true;
        } else if (delta_e < 0.) {
            had_outer_extrusion = false;
            pending_internal_travel = false;
        }
        x = target_x;
        y = target_y;
    }
    return result;
}

std::string rewrite_with_cooling(const std::string &input, double minimum_layer_time = 0., bool prepared = false)
{
    PrintConfig config;
    config.gcode_flavor.value = gcfKlipper;
    config.use_relative_e_distances.value = true;
    config.slow_down_for_layer_cooling.values = {true};
    config.dont_slow_down_outer_wall.values = {false};
    config.slow_down_layer_time.values = {minimum_layer_time};
    config.slow_down_min_speed.values = {5.};
    config.z_direction_outwall_speed_continuous.value = false;
    GCode generator;
    generator.apply_print_config(config);
    generator.writer().set_extruders({0});
    generator.writer().set_extruder(0);
    GCodeEditor editor(generator);
    editor.set_current_extruder(0);
    editor.reset(Vec3d(0., 0., 0.4));
    std::vector<PerExtruderAdjustments> adjustments;
    float layer_end_z = 0.4f;
    const std::string parsed = editor.process_layer(std::string(input), 1, adjustments, {}, true, false, layer_end_z);
    CoolingBuffer cooling;
    const float layer_time = cooling.calculate_layer_slowdown(adjustments);
    if (prepared) {
        const auto plan = GCodeEditor::prepare_layer_rewrite(parsed, adjustments);
        return editor.write_layer_gcode(parsed, 1, layer_time, adjustments, layer_end_z, &plan);
    }
    return editor.write_layer_gcode(parsed, 1, layer_time, adjustments, layer_end_z);
}

// A dormant legacy wall assignment is intentionally ignored without a surface
// source. Transparent UV coverage activates Mapping while preserving the cyan
// generic material target used by these prepared-perimeter integration tests.
void add_gcode_mapping_projection(ModelVolume &volume)
{
    ImageTextureData texture;
    texture.image.width = texture.image.height = 1;
    texture.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    texture.image.pixels_rgba = {0, 0, 0, 0};
    texture.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : texture.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    }
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(texture), volume.mesh().its));
}

struct MappingSpeedFixture {
    std::string previous_directory = temporary_dir();
    boost::filesystem::path directory = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("texture-line-width-gcode-%%%%-%%%%");
    Model model;
    Print print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    bool prepare_chain_travel = false;

    explicit MappingSpeedFixture(bool interrupted) : prepare_chain_travel(interrupted)
    {
        boost::filesystem::create_directories(directory);
        set_temporary_dir(directory.string());
        config.set_key_value("filament_colour", new ConfigOptionStrings({"#00FFFF", "#FF00FF"}));
        config.set_key_value("filament_diameter", new ConfigOptionFloats({1.75, 1.75}));
        config.set_key_value("filament_type", new ConfigOptionStrings({"PLA", "PLA"}));
        config.set_key_value("filament_soluble", new ConfigOptionBools({false, false}));
        config.set_key_value("filament_is_support", new ConfigOptionBools({false, false}));
        config.set("single_extruder_multi_material", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts({1, 1}));
        config.set_key_value("filament_map_2", new ConfigOptionInts({0, 0}));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.07}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(4, 0.)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(4, 0.)));
        config.set_key_value("gcode_flavor", new ConfigOptionEnum<GCodeFlavor>(gcfKlipper));
        config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
        config.set("layer_height", 0.2);
        config.set("initial_layer_print_height", 0.2);
        config.set("wall_loops", 1);
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));
        config.set("top_shell_layers", 0);
        config.set("bottom_shell_layers", 0);
        config.set("enable_support", false);
        config.set("enable_prime_tower", false);
        config.set("machine_is_belt", false);
        config.set("elefant_foot_compensation", 0.);
        config.set("detect_thin_wall", false);
        config.set("detect_overhang_wall", false);
        config.set("enable_arc_fitting", true);
        config.set_key_value("seam_position", new ConfigOptionEnum<SeamPosition>(spAlignedBack));
        config.set_key_value("seam_gap", new ConfigOptionFloatOrPercent(10., true));
        config.set_key_value("outer_wall_speed", new ConfigOptionFloats({200.}));
        config.set_key_value("travel_speed", new ConfigOptionFloats({500.}));
        config.set_key_value("filament_max_volumetric_speed", new ConfigOptionFloats({0., 0.}));
        config.set_key_value("slow_down_for_layer_cooling", new ConfigOptionBools({true, true}));
        config.set_key_value("dont_slow_down_outer_wall", new ConfigOptionBools({false, false}));
        config.set_key_value("slow_down_layer_time", new ConfigOptionFloats({0., 0.}));
        config.set_key_value("retraction_length", new ConfigOptionFloats({0.}));
        config.set_key_value("retract_length_toolchange", new ConfigOptionFloats({0.}));
        config.set_key_value("wipe", new ConfigOptionBools({false}));
        config.set("z_direction_outwall_speed_continuous", false);
        config.set("small_area_infill_flow_compensation", false);
        config.set("texture_mapping_min_outer_wall_width", 0.32);
        config.set("texture_mapping_max_outer_wall_width", 0.95);
        config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));

        TextureMappingZone zone;
        zone.stable_id = 101;
        zone.component_ids = {1, 2};
        zone.sidewall_options.modulation_mode = TextureMappingModulationMode::LineWidth;
        zone.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::None;
        zone.sidewall_options.protect_seams = false;
        zone.sidewall_options.protect_small_perimeters = false;
        zone.sidewall_options.protect_top_visible_walls = prepare_chain_travel;
        zone.solver_options.dithering_enabled = false;
        TextureMappingManager manager;
        REQUIRE(manager.try_replace_zones({zone}, TextureMappingIdContext{2, 0}));
        const auto runtime_id = manager.runtime_id_for_stable_id(zone.stable_id);
        REQUIRE(runtime_id.has_value());
        config.set("texture_mapping_definitions", manager.serialize_definitions());

        ModelObject *object = model.add_object();
        object->name = "line-width-speed-cooling.stl";
        ModelVolume *volume = object->add_volume(make_cylinder(3.7, 0.8, double(PI) / 90.));
        add_gcode_mapping_projection(*volume);
        object->add_instance()->set_offset(Vec3d(30., 30., 0.));
        object->ensure_on_bed();
        object->config.set("extruder", 1);
        object->config.set("wall_filament", int(*runtime_id));
        volume->config.set("wall_filament", int(*runtime_id));
        print.set_status_silent();
        print.set_no_check_flag(false);
    }

    ~MappingSpeedFixture()
    {
        set_temporary_dir(previous_directory);
        boost::system::error_code ignored;
        boost::filesystem::remove_all(directory, ignored);
    }

    void install_interrupted_prepared_perimeter()
    {
        PrintObject &object = *const_cast<PrintObject *>(print.objects().front());
        REQUIRE(object.layers().size() >= 3);
        Layer &layer = *object.layers()[1];
        REQUIRE(layer.id() == 1);
        REQUIRE(layer.upper_layer != nullptr);
        REQUIRE(layer.regions().size() == 1);
        REQUIRE(layer.lslices.size() == 1);
        LayerRegion &region = *layer.regions().front();
        const Point center = object.bounding_box().center();
        const auto point = [&center](double x, double y) -> Point {
            return center + Point::new_scale(Vec2d(x, y));
        };

        // A valid open source has a horizontal protected leg and a free return
        // just outside its left endpoint. A .315 mm inward shift makes the free
        // return cross that protected leg. The real corner validator must split
        // the return into printable chains and travel across the removed gap.
        // Preparing this exact public perimeter after normal process() isolates
        // GCode/cooling integration from changes to perimeter generation.
        const Points points{point(-0.252, 0.), point(2., 0.), point(2., 2.),
                            point(-0.315, 2.), point(-0.315, -2.),
                            point(2., -2.), point(2., -3.)};
        const Polyline source(points);
        REQUIRE(source.is_valid());
        const Lines source_lines = source.lines();
        for (size_t i = 0; i < source_lines.size(); ++i) {
            REQUIRE(source_lines[i].length() * SCALING_FACTOR > 0.002);
            for (size_t j = i + 2; j < source_lines.size(); ++j) {
                Point intersection;
                REQUIRE_FALSE(source_lines[i].intersection(source_lines[j], &intersection));
            }
        }
        for (const Point &p : points)
            REQUIRE(layer.lslices.front().contains(p, true));

        Layer &upper = *layer.upper_layer;
        REQUIRE(upper.lslices.size() == 1);
        REQUIRE(upper.lslices.front().holes.empty());
        ExPolygon cover = upper.lslices.front();
        Polygon ledge{Points{point(-0.28, -0.04), point(2.02, -0.04),
                             point(2.02, 0.04), point(-0.28, 0.04)}};
        ledge.make_clockwise();
        cover.holes.push_back(std::move(ledge));
        REQUIRE(cover.is_valid());
        REQUIRE_FALSE(cover.contains(point(0., 0.), true));
        REQUIRE(cover.contains(point(-0.315, 0.), true));
        upper.lslices = {cover};
        upper.lslices_bboxes = {cover.contour.bounding_box()};

        REQUIRE_FALSE(region.perimeters.entities.empty());
        const auto *original_island = dynamic_cast<const ExtrusionEntityCollection *>(
            region.perimeters.entities.front());
        REQUIRE(original_island != nullptr);
        REQUIRE_FALSE(original_island->entities.empty());
        const auto *original_loop = dynamic_cast<const ExtrusionLoop *>(original_island->entities.front());
        REQUIRE(original_loop != nullptr);
        REQUIRE_FALSE(original_loop->paths.empty());
        const ExtrusionPath &generated = original_loop->paths.front();
        REQUIRE(generated.role() == erExternalPerimeter);
        // flow() serves ordinary slicing; Mapping reserves Wmax only while
        // generating perimeters. Reuse and verify that actual deposited flow.
        const Flow flow(generated.width, generated.height, 0.4f);
        REQUIRE(flow.width() == Approx(0.95));
        REQUIRE(generated.mm3_per_mm == Approx(flow.mm3_per_mm()));
        REQUIRE(flow.mm3_per_mm() > 0.);
        const int root_tool = region.perimeters.texture_mapping_extruder_override;
        const int island_tool = original_island->texture_mapping_extruder_override;
        const size_t physical_count = print.config().filament_diameter.values.size();
        REQUIRE(root_tool >= 0);
        REQUIRE(size_t(root_tool) < physical_count);
        REQUIRE(island_tool == root_tool);
        // Keep the actual prepared physical routing instead of assigning a tool
        // ID by hand. The second layer is the magenta layer in this fixture.
        REQUIRE(root_tool == 1);
        auto island = std::make_unique<ExtrusionEntityCollection>();
        island->no_sort = original_island->no_sort;
        island->texture_mapping_extruder_override = island_tool;
        ExtrusionPath prepared(erExternalPerimeter, flow.mm3_per_mm(), flow.width(), flow.height());
        prepared.polyline = source;
        prepared.perimeter_index = 0;
        island->entities.push_back(new ExtrusionPath(std::move(prepared)));
        region.perimeters.clear();
        region.thin_fills.clear();
        region.fills.clear();
        // GCode consumes an island collection at this level, never a bare path.
        region.perimeters.texture_mapping_extruder_override = root_tool;
        region.perimeters.entities.push_back(island.release());
    }

    std::string export_gcode()
    {
        print.apply(model, config);
        REQUIRE(print.objects().size() == 1);
        print.process();
        // Confirm Mapping really selected the second-layer magenta tool; an
        // ordinary narrow wall could otherwise pass the speed audit as well.
        const auto &layers = print.objects().front()->layers();
        REQUIRE(layers.size() >= 2);
        REQUIRE(layers[1]->regions().size() == 1);
        REQUIRE(layers[1]->regions().front()->perimeters.texture_mapping_extruder_override == 1);
        if (prepare_chain_travel)
            install_interrupted_prepared_perimeter();
        const boost::filesystem::path path = directory / "line-width-speed.gcode";
        print.export_gcode(path.string(), nullptr);
        print.wait_for_gcode_write();
        std::ifstream input(path.string(), std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
};

} // namespace

TEST_CASE("LineWidth chain travel restores the print feedrate after real cooling rewriting",
          "[texture-mapping][line-width-gcode][line-width-chain-speed]")
{
    MappingSpeedFixture fixture(true);
    const std::string output = fixture.export_gcode();
    const OuterWallSpeedAudit audit = audit_outer_wall_speed(output, 12000.);
    REQUIRE(audit.extrusions > 0);
    REQUIRE(audit.narrow_extrusions > 0);
    // This fixture must exercise interrupted modulated extrusion, rather than
    // accidentally passing through an uninterrupted ordinary extrusion path.
    REQUIRE(audit.internal_travels_followed_by_extrusion > 0);
    INFO("maximum outer-wall modal F=" << audit.maximum_feedrate);
    INFO("first excessive-speed command=" << (audit.excessive_speed_lines.empty() ?
        std::string("none") : audit.excessive_speed_lines.front()));
    CHECK(audit.excessive_speed_lines.empty());
}

TEST_CASE("Uninterrupted LineWidth output keeps its configured outer-wall speed",
          "[texture-mapping][line-width-gcode][line-width-chain-speed]")
{
    MappingSpeedFixture fixture(false);
    bool arc_fitting = true;
    SECTION("Arc fitting enabled") {}
    SECTION("Arc fitting disabled") { arc_fitting = false; }
    fixture.config.set("enable_arc_fitting", arc_fitting);
    const OuterWallSpeedAudit audit = audit_outer_wall_speed(fixture.export_gcode(), 12000.);
    REQUIRE(audit.extrusions > 0);
    REQUIRE(audit.narrow_extrusions > 0);
    // Wmax paths may already contain ordinary arcs. Only a narrow positive-E
    // arc demonstrates fitting of the final modulated LineWidth centerline.
    if (arc_fitting)
        CHECK(audit.narrow_arc_extrusions > 0);
    else
        CHECK(audit.narrow_arc_extrusions == 0);
    INFO("maximum outer-wall modal F=" << audit.maximum_feedrate);
    CHECK(audit.excessive_speed_lines.empty());
}

TEST_CASE("Cooling respects explicit extrusion-block boundaries around a LineWidth travel",
          "[texture-mapping][line-width-gcode][CoolingBuffer]")
{
    const std::string input =
        "G90\nM83\n;LAYER_CHANGE\n;Z:0.4\n;HEIGHT:0.2\n"
        ";TYPE:Outer wall\n;WIDTH:0.32\n"
        "G1 F12000;_EXTRUDE_SET_SPEED;_EXTERNAL_PERIMETER\n"
        "G1 X1 Y0 E0.01\n;_EXTRUDE_END\n"
        "G1 X1.1 Y0 F30000\n"
        "G1 F12000;_EXTRUDE_SET_SPEED;_EXTERNAL_PERIMETER\n"
        "G1 X2.1 Y0 E0.01\n;_EXTRUDE_END\n";
    const std::string rewritten = rewrite_with_cooling(input);
    const OuterWallSpeedAudit audit = audit_outer_wall_speed(rewritten, 12000.);
    REQUIRE(audit.extrusions == 2);
    REQUIRE(audit.narrow_extrusions == 2);
    REQUIRE(audit.internal_travels_followed_by_extrusion == 1);
    CHECK(audit.maximum_feedrate == Approx(12000.));
    CHECK(audit.excessive_speed_lines.empty());
    CHECK(rewritten.find("_EXTRUDE_") == std::string::npos);
}

namespace {

TEST_CASE("Cooling consumes only internal floating shell markers after protecting their extrusion speeds",
          "[FloatingShellCooling][CoolingBuffer]")
{
    const std::string input =
        "G90\nM83\n; Slow Down Start\n; Slow Down End\n"
        ";_FVS_START user note\n"
        "G1 F1800;_EXTRUDE_SET_SPEED\nG1 X1 Y0 E0.01\n;_EXTRUDE_END\n"
        ";_FVS_START\r\n;TYPE:Floating vertical shell\n;_FVS_END user note\n"
        "G1 F1800;_EXTRUDE_SET_SPEED\nG1 X2 Y0 E0.02\n;_EXTRUDE_END\n;_FVS_END\r\n"
        ";_FVS_START\nG1 F2400;_EXTRUDE_SET_SPEED\nG2 X3 Y0 I0.5 J0 E0.03\n"
        ";_EXTRUDE_END\n;_FVS_END\n"
        "G1 F1800;_EXTRUDE_SET_SPEED\nG1 X4 Y0 E0.04\n;_EXTRUDE_END\n"
        "; Slow Down Start from user\nG1 F1500;_EXTRUDE_SET_SPEED\nG1 X5 Y0 E0.05\n"
        ";_EXTRUDE_END\n; Slow Down End from user\n"
        ";user line before empty block\n;_FVS_START\r\n;_FVS_END\r\n"
        ";user line after empty block\n;_FVS_START\n;_FVS_END";

    const bool prepared = GENERATE(false, true);
    const std::string rewritten = rewrite_with_cooling(input, 20., prepared);
    CAPTURE(prepared, rewritten);
    CHECK(rewritten.find("; Slow Down Start\n; Slow Down End\n;_FVS_START user note\n") != std::string::npos);
    CHECK(rewritten.find("; Slow Down Start from user\n") != std::string::npos);
    CHECK(rewritten.find("; Slow Down End from user\n") != std::string::npos);
    CHECK(rewritten.find(";TYPE:Floating vertical shell\n;_FVS_END user note\n") != std::string::npos);
    CHECK(rewritten.find(";user line before empty block\n;user line after empty block\n") != std::string::npos);
    CHECK(rewritten.find(";_EXTRUDE_SET_SPEED") == std::string::npos);
    std::istringstream lines(rewritten);
    std::string text;
    while (std::getline(lines, text)) {
        if (!text.empty() && text.back() == '\r')
            text.pop_back();
        CHECK(text != ";_FVS_START");
        CHECK(text != ";_FVS_END");
    }

    GCodeReader reader;
    std::vector<float> feedrates;
    reader.parse_buffer(rewritten, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
        if ((line.cmd_is("G1") || line.cmd_is("G2")) && line.has_x() && line.has_e()) {
            feedrates.push_back(line.new_F(state));
            CHECK(line.x() == Approx(double(feedrates.size())));
            CHECK(line.e() == Approx(0.01 * feedrates.size()));
            CHECK(line.cmd_is("G2") == (feedrates.size() == 3));
        }
    });
    REQUIRE(feedrates.size() == 5);
    CHECK(feedrates[0] > 0.f);
    CHECK(feedrates[0] < 1800.f);
    CHECK(feedrates[1] == Approx(1800.));
    CHECK(feedrates[2] == Approx(2400.));
    CHECK(feedrates[3] == Approx(feedrates[0]));
    CHECK(feedrates[4] == Approx(1500.)); // Historical public marker prefixes still protect this block.
}

struct FinalPerimeterMove {
    Vec2d start, end;
    double length_mm = 0., extrusion = 0., feedrate = 0., width = 0.;
    int fan = 0, tool = 0;
    bool arc = false;
};

// Read the firmware stream after real cooling rewriting. Arc length, rather
// than its chord, is the physical length used to audit volumetric extrusion.
std::vector<FinalPerimeterMove> final_perimeter_moves(const std::string &gcode)
{
    std::vector<FinalPerimeterMove> result;
    Vec2d position = Vec2d::Zero();
    double z = 0., e = 0., feedrate = 0., width = 0.;
    bool relative_e = false, outer = false;
    int fan = 0, tool = 0;
    std::istringstream input(gcode);
    std::string line;
    while (std::getline(input, line)) {
        if (line.compare(0, 6, ";TYPE:") == 0)
            outer = line.compare(6, 10, "Outer wall") == 0;
        if (line.compare(0, 7, ";WIDTH:") == 0)
            width = std::stod(line.substr(7));
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command;
        if (!(words >> command)) continue;
        if (command == "M82") { relative_e = false; continue; }
        if (command == "M83") { relative_e = true; continue; }
        if (command.size() > 1 && command.front() == 'T' && std::isdigit(command[1])) {
            tool = std::stoi(command.substr(1)); continue;
        }
        if (command == "M107") { fan = 0; continue; }
        const bool motion = command == "G0" || command == "G1" || command == "G2" || command == "G3";
        if (!motion && command != "G92" && command != "M106") continue;
        Vec2d target = position, offset = Vec2d::Zero();
        double target_e = e, target_z = z, fan_value = 255.;
        bool has_e = false;
        int fan_index = 0;
        std::string word;
        while (words >> word) {
            if (word.size() < 2) continue;
            const double value = std::stod(word.substr(1));
            switch (word.front()) {
            case 'X': target.x() = value; break;
            case 'Y': target.y() = value; break;
            case 'Z': target_z = value; break;
            case 'I': offset.x() = value; break;
            case 'J': offset.y() = value; break;
            case 'E': target_e = value; has_e = true; break;
            case 'F': feedrate = value; break;
            case 'S': fan_value = value; break;
            case 'P': fan_index = int(value); break;
            default: break;
            }
        }
        if (command == "M106") { if (fan_index == 0) fan = int(std::lround(fan_value)); continue; }
        if (command == "G92") { if (has_e) e = target_e; continue; }
        const double de = has_e ? (relative_e ? target_e : target_e - e) : 0.;
        if (has_e) e = relative_e ? e + target_e : target_e;
        const bool arc = command == "G2" || command == "G3";
        double length = (target - position).norm();
        if (arc) {
            const Vec2d center = position + offset;
            const Vec2d a = position - center, b = target - center;
            double angle = std::atan2(a.x() * b.y() - a.y() * b.x(), a.dot(b));
            if (command == "G3" && angle <= 0.) angle += 2. * double(PI);
            if (command == "G2" && angle >= 0.) angle -= 2. * double(PI);
            length = a.norm() * std::abs(angle);
        }
        if (outer && std::abs(target_z - 0.4) < 1e-6 && de > 0. && length > 1e-8)
            result.push_back({position, target, length, de, feedrate, width, fan, tool, arc});
        position = target;
        z = target_z;
    }
    return result;
}

struct PerimeterPathGCodeFixture {
    std::string previous_directory = temporary_dir();
    boost::filesystem::path directory = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("texture-perimeter-path-gcode-%%%%-%%%%");
    Model model;
    Print print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    bool mapping = true, mixed_support = false, prepared_as_loop = false;
    double expected_e_per_mm = 0.;

    PerimeterPathGCodeFixture(bool bind_mapping, bool arc_fitting, double slow_speed, bool mixed = false,
                              TextureMappingModulationMode mode = TextureMappingModulationMode::PerimeterPathV2)
        : mapping(bind_mapping), mixed_support(mixed),
          prepared_as_loop(mode == TextureMappingModulationMode::LineWidth)
    {
        boost::filesystem::create_directories(directory);
        set_temporary_dir(directory.string());
        config.set_key_value("filament_colour", new ConfigOptionStrings({"#00FFFF", "#FF00FF"}));
        config.set_key_value("filament_diameter", new ConfigOptionFloats({1.75, 1.75}));
        config.set_key_value("filament_type", new ConfigOptionStrings({"PLA", "PLA"}));
        config.set_key_value("filament_soluble", new ConfigOptionBools({false, false}));
        config.set_key_value("filament_is_support", new ConfigOptionBools({false, false}));
        config.set("single_extruder_multi_material", true);
        config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        config.set_key_value("filament_map", new ConfigOptionInts({1, 1}));
        config.set_key_value("filament_map_2", new ConfigOptionInts({0, 0}));
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4}));
        config.set_key_value("min_layer_height", new ConfigOptionFloats({0.07}));
        config.set_key_value("max_layer_height", new ConfigOptionFloats({0.3}));
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(std::vector<double>(4, 0.)));
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats(std::vector<double>(4, 0.)));
        config.set_key_value("gcode_flavor", new ConfigOptionEnum<GCodeFlavor>(gcfKlipper));
        config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
        config.set("layer_height", 0.2);
        config.set("initial_layer_print_height", 0.2);
        config.set("wall_loops", 1);
        config.set("wall_filament", 1);
        config.set("sparse_infill_filament", 1);
        config.set("solid_infill_filament", 1);
        config.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));
        config.set("top_shell_layers", 0);
        config.set("bottom_shell_layers", 0);
        config.set("enable_support", false);
        config.set("enable_prime_tower", false);
        config.set("machine_is_belt", false);
        config.set("elefant_foot_compensation", 0.);
        config.set("detect_thin_wall", false);
        config.set("detect_overhang_wall", false);
        config.set("enable_arc_fitting", arc_fitting);
        config.set_key_value("seam_position", new ConfigOptionEnum<SeamPosition>(spAlignedBack));
        config.set_key_value("seam_gap", new ConfigOptionFloatOrPercent(0., false));
        config.set_key_value("outer_wall_speed", new ConfigOptionFloats({200.}));
        config.set_key_value("travel_speed", new ConfigOptionFloats({500.}));
        config.set_key_value("filament_max_volumetric_speed", new ConfigOptionFloats({0., 0.}));
        config.set_key_value("slow_down_for_layer_cooling", new ConfigOptionBools({true, true}));
        config.set_key_value("dont_slow_down_outer_wall", new ConfigOptionBools({false, false}));
        config.set_key_value("slow_down_layer_time", new ConfigOptionFloats({0., 0.}));
        config.set_key_value("retraction_length", new ConfigOptionFloats({0.}));
        config.set_key_value("retract_length_toolchange", new ConfigOptionFloats({0.}));
        config.set_key_value("wipe", new ConfigOptionBools({false}));
        config.set("z_direction_outwall_speed_continuous", false);
        config.set("small_area_infill_flow_compensation", false);
        config.set("texture_mapping_min_outer_wall_width", 0.32);
        config.set("texture_mapping_max_outer_wall_width", 0.95);
        config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
        config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));

        config.set("overhang_speed_classic", false);
        config.set("slowdown_for_curled_perimeters", false);
        config.set_key_value("enable_overhang_speed", new ConfigOptionBools({true}));
        for (const char *key : {"overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed",
                                "overhang_4_4_speed", "overhang_totally_speed"})
            config.set_key_value(key, new ConfigOptionFloatsOrPercents({FloatOrPercent{slow_speed, false}}));
        config.set_key_value("enable_overhang_bridge_fan", new ConfigOptionBools({true, true}));
        config.option<ConfigOptionEnumsGeneric>("overhang_fan_threshold")->values =
            {int(Overhang_threshold_2_4), int(Overhang_threshold_2_4)};
        config.set_key_value("overhang_fan_speed", new ConfigOptionInts({80, 80}));
        config.set_key_value("fan_min_speed", new ConfigOptionFloats({20., 20.}));
        config.set_key_value("fan_max_speed", new ConfigOptionFloats({20., 20.}));
        config.set_key_value("close_fan_the_first_x_layers", new ConfigOptionInts({0, 0}));
        config.set_key_value("full_fan_speed_layer", new ConfigOptionInts({0, 0}));
        config.set_key_value("filament_flow_ratio", new ConfigOptionFloats({1., 1.}));
        config.set("print_flow_ratio", 1.);
        config.set("resolution", 0.012);

        TextureMappingZone zone;
        zone.stable_id = 102;
        zone.component_ids = {1, 2};
        zone.sidewall_options.modulation_mode = mode;
        zone.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::None;
        zone.sidewall_options.protect_seams = false;
        zone.sidewall_options.protect_small_perimeters = false;
        zone.sidewall_options.protect_top_visible_walls = false;
        zone.solver_options.dithering_enabled = false;
        TextureMappingManager manager;
        REQUIRE(manager.try_replace_zones({zone}, TextureMappingIdContext{2, 0}));
        const auto runtime_id = manager.runtime_id_for_stable_id(zone.stable_id);
        REQUIRE(runtime_id.has_value());
        config.set("texture_mapping_definitions", manager.serialize_definitions());
        ModelObject *object = model.add_object();
        object->name = "perimeter-path-dynamic-overhang.stl";
        // Keep this speed/arc regression on its original Mapping geometry recipe.
        object->config.set("texture_mapping_max_outer_wall_width", 0.95);
        object->config.set_key_value("texture_mapping_global_strength", new ConfigOptionPercent(100.));
        ModelVolume *volume = object->add_volume(make_cylinder(3.7, 0.8, double(PI) / 90.));
        if (mapping)
            add_gcode_mapping_projection(*volume);
        object->add_instance()->set_offset(Vec3d(30., 30., 0.));
        object->ensure_on_bed();
        object->config.set("extruder", 1);
        object->config.set("wall_filament", mapping ? int(*runtime_id) : 1);
        volume->config.set("wall_filament", mapping ? int(*runtime_id) : 1);
        print.set_status_silent();
        print.set_no_check_flag(false);
    }

    ~PerimeterPathGCodeFixture()
    {
        set_temporary_dir(previous_directory);
        boost::system::error_code ignored;
        boost::filesystem::remove_all(directory, ignored);
    }

    void prepare_dynamic_overhang()
    {
        REQUIRE(print.objects().size() == 1);
        PrintObject &object = *const_cast<PrintObject *>(print.objects().front());
        REQUIRE(object.layers().size() >= 3);
        Layer &layer = *object.layers()[1];
        REQUIRE(layer.id() == 1);
        REQUIRE(layer.lower_layer != nullptr);
        REQUIRE(layer.regions().size() == 1);
        REQUIRE(layer.lslices.size() == 1);
        LayerRegion &region = *layer.regions().front();
        REQUIRE_FALSE(region.perimeters.entities.empty());
        const auto *original_island = dynamic_cast<const ExtrusionEntityCollection *>(
            region.perimeters.entities.front());
        REQUIRE(original_island != nullptr);
        const int root_tool = region.perimeters.texture_mapping_extruder_override;
        const int island_tool = original_island->texture_mapping_extruder_override;
        if (mapping) {
            REQUIRE(root_tool >= 0);
            REQUIRE(size_t(root_tool) < print.config().filament_diameter.values.size());
            REQUIRE(island_tool == root_tool);
        }
        const Point center = object.bounding_box().center();
        const auto ring = [&center](double radius, double offset_x) {
            Points points;
            for (size_t i = 0; i < 180; ++i) {
                const double angle = 2. * double(PI) * double(i) / 180.;
                const Point displacement = Point::new_scale(Vec2d(offset_x + radius * std::cos(angle), radius * std::sin(angle)));
                points.emplace_back(center + displacement);
            }
            Polygon polygon(points);
            polygon.make_counter_clockwise();
            return polygon;
        };
        const Polygon circle = ring(2.8, 0.);
        REQUIRE(circle.is_valid());
        const Polyline prepared = circle.split_at_first_point();
        REQUIRE(prepared.first_point() == prepared.last_point());
        for (const Point &point : prepared.points)
            REQUIRE(layer.lslices.front().contains(point, true));

        // This is prepared-perimeter integration, not a claim about the native
        // perimeter generator. Preserve its real island container and routing.
        // A 1.1 mm radial overhang makes every .95 mm extrusion unsupported;
        // offset support in the mixed case additionally creates real speed/fan
        // transitions, without relying on a particular painted model.
        ExPolygon support(ring(mixed_support ? 2.65 : 1.7, mixed_support ? 0.55 : 0.));
        REQUIRE(support.is_valid());
        layer.lower_layer->lslices = {support};
        layer.lower_layer->lslices_bboxes = {support.contour.bounding_box()};
        const Flow flow(0.95f, float(layer.height), 0.4f);
        expected_e_per_mm = flow.mm3_per_mm() / (double(PI) * 1.75 * 1.75 / 4.);
        auto island = std::make_unique<ExtrusionEntityCollection>();
        island->no_sort = original_island->no_sort;
        island->texture_mapping_extruder_override = island_tool;
        ExtrusionPath path(erExternalPerimeter, flow.mm3_per_mm(), flow.width(), flow.height());
        path.polyline = prepared;
        path.perimeter_index = 0;
        // LineWidth needs the real loop boundary context to join the independently
        // shifted seam endpoints. A closed standalone path instead exercises the
        // existing open-path crossing repair and deliberately introduces travel.
        if (prepared_as_loop)
            island->entities.push_back(new ExtrusionLoop(std::move(path)));
        else
            island->entities.push_back(new ExtrusionPath(std::move(path)));
        region.perimeters.clear();
        region.thin_fills.clear();
        region.fills.clear();
        region.perimeters.texture_mapping_extruder_override = root_tool;
        region.perimeters.entities.push_back(island.release());
    }

    std::vector<FinalPerimeterMove> export_moves()
    {
        print.apply(model, config);
        print.process();
        prepare_dynamic_overhang();
        const boost::filesystem::path path = directory / "perimeter-path-speed.gcode";
        print.export_gcode(path.string(), nullptr);
        print.wait_for_gcode_write();
        std::ifstream input(path.string(), std::ios::binary);
        REQUIRE(input.good());
        const std::string output{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        REQUIRE(output.find("_EXTRUDE_") == std::string::npos);
        return final_perimeter_moves(output);
    }
};

struct FinalStateRun {
    Vec2d first, last;
    double feedrate, width;
    int fan, tool;
};

std::vector<FinalStateRun> state_runs(const std::vector<FinalPerimeterMove> &moves)
{
    std::vector<FinalStateRun> result;
    for (const FinalPerimeterMove &move : moves) {
        if (result.empty() || result.back().feedrate != move.feedrate || result.back().width != move.width ||
            result.back().fan != move.fan || result.back().tool != move.tool)
            result.push_back({move.start, move.end, move.feedrate, move.width, move.fan, move.tool});
        else
            result.back().last = move.end;
    }
    return result;
}

void require_physical_extrusion(const std::vector<FinalPerimeterMove> &moves, double expected_e_per_mm)
{
    REQUIRE_FALSE(moves.empty());
    double length = 0., extrusion = 0.;
    for (size_t i = 0; i < moves.size(); ++i) {
        const auto &move = moves[i];
        INFO("move=" << i << " F=" << move.feedrate << " E=" << move.extrusion << " L=" << move.length_mm);
        REQUIRE(std::isfinite(move.length_mm));
        REQUIRE(move.length_mm > 0.);
        CHECK(move.width == Approx(0.95).margin(1e-5));
        // XY/IJ are rounded to .001 mm by the writer, E to .00001 mm.
        // The small absolute allowance covers that representation, not a
        // replacement of arc length by its endpoint chord.
        CHECK(std::abs(move.extrusion - expected_e_per_mm * move.length_mm) <
              0.00002 + expected_e_per_mm * 0.004);
        if (i > 0)
            CHECK((moves[i - 1].end - move.start).norm() < 1e-8);
        length += move.length_mm;
        extrusion += move.extrusion;
    }
    CHECK(length > 17.5);
    CHECK(length < 17.7);
    CHECK(std::abs(extrusion - expected_e_per_mm * length) < 0.002);
    CHECK((moves.front().start - moves.back().end).norm() < 1e-8);
}

// The second material layer prints the cyan target with magenta, so the
// transparent projection above yields a genuinely hidden .32 mm extrusion.
// A fallback to the original .95 mm path would fail width, E and length checks.
void require_narrow_line_width_extrusion(const std::vector<FinalPerimeterMove> &moves)
{
    REQUIRE_FALSE(moves.empty());
    const Flow flow(0.32f, 0.2f, 0.4f);
    const double expected_e_per_mm = flow.mm3_per_mm() / (double(PI) * 1.75 * 1.75 / 4.);
    double length = 0., extrusion = 0.;
    for (size_t i = 0; i < moves.size(); ++i) {
        const auto &move = moves[i];
        INFO("move=" << i << " F=" << move.feedrate << " E=" << move.extrusion << " L=" << move.length_mm);
        REQUIRE(std::isfinite(move.length_mm));
        REQUIRE(move.length_mm > 0.);
        CHECK(move.width == Approx(0.32).margin(1e-5));
        CHECK(move.tool == 1);
        CHECK(std::abs(move.extrusion - expected_e_per_mm * move.length_mm) <
              0.00002 + expected_e_per_mm * 0.004);
        if (i > 0)
            CHECK((moves[i - 1].end - move.start).norm() < 1e-8);
        length += move.length_mm;
        extrusion += move.extrusion;
    }
    // The source ring radius is 2.8. The final centerline moves inward by
    // (.95-.32)/2=.315; retaining the original path would be about17.59mm long.
    CHECK(length > 15.5);
    CHECK(length < 15.8);
    CHECK(std::abs(extrusion - expected_e_per_mm * length) < 0.002);
    CHECK((moves.front().start - moves.back().end).norm() < 1e-8);
}

// An opaque two-color projection exercises width/flow changes within the
// same final path, independently from the speed transitions in the lower layer.
void add_split_gcode_mapping_projection(ModelVolume &volume)
{
    ImageTextureData texture;
    texture.image.width = 2;
    texture.image.height = 1;
    texture.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    texture.image.pixels_rgba = {0, 255, 255, 255, 255, 0, 255, 255};
    const auto &mesh = volume.mesh().its;
    const double split_x = volume.mesh().bounding_box().center().x();
    texture.triangle_uvs.resize(mesh.indices.size());
    for (size_t i = 0; i < mesh.indices.size(); ++i) {
        const auto &triangle = mesh.indices[i];
        const double x = (mesh.vertices[triangle[0]].x() + mesh.vertices[triangle[1]].x() +
                          mesh.vertices[triangle[2]].x()) / 3.;
        const float u = x < split_x ? .25f : .75f;
        SurfaceTriangleUv &uv = texture.triangle_uvs[i];
        uv.valid = 1;
        uv.uv = {Vec2f(u, .5f), Vec2f(u, .5f), Vec2f(u, .5f)};
    }
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(texture), mesh));
}

} // namespace

TEST_CASE("Line-width modulation retains narrow physical extrusion during dynamic overhang slowdown",
          "[texture-mapping][line-width-gcode][line-width-dynamic-overhang]")
{
    const bool fitting = GENERATE(false, true);
    const double slow_speed = GENERATE(19., 20.);
    PerimeterPathGCodeFixture slowed(true, fitting, slow_speed, false, TextureMappingModulationMode::LineWidth);
    const auto slow_moves = slowed.export_moves();
    require_narrow_line_width_extrusion(slow_moves);
    for (const auto &move : slow_moves) {
        CHECK(move.feedrate == Approx(slow_speed * 60.).margin(0.01));
        CHECK(move.fan > 100);
    }
    CHECK(std::any_of(slow_moves.begin(), slow_moves.end(), [](const auto &move) { return move.arc; }) == fitting);

    PerimeterPathGCodeFixture disabled(true, fitting, slow_speed, false, TextureMappingModulationMode::LineWidth);
    disabled.config.set_key_value("enable_overhang_speed", new ConfigOptionBools({false}));
    const auto fast_moves = disabled.export_moves();
    require_narrow_line_width_extrusion(fast_moves);
    for (const auto &move : fast_moves)
        CHECK(move.feedrate == Approx(12000.).margin(0.01));
}

TEST_CASE("Line-width arc fitting preserves original-path slowdown and fan boundaries",
          "[texture-mapping][line-width-gcode][line-width-dynamic-overhang]")
{
    PerimeterPathGCodeFixture scalar(true, false, 20., true, TextureMappingModulationMode::LineWidth);
    const auto linear_moves = scalar.export_moves();
    require_narrow_line_width_extrusion(linear_moves);
    REQUIRE(std::none_of(linear_moves.begin(), linear_moves.end(), [](const auto &move) { return move.arc; }));
    PerimeterPathGCodeFixture fitted(true, true, 20., true, TextureMappingModulationMode::LineWidth);
    const auto arc_moves = fitted.export_moves();
    require_narrow_line_width_extrusion(arc_moves);
    REQUIRE(std::any_of(arc_moves.begin(), arc_moves.end(), [](const auto &move) { return move.arc; }));
    const auto expected = state_runs(linear_moves), actual = state_runs(arc_moves);
    REQUIRE(expected.size() > 1);
    REQUIRE(expected.size() == actual.size());
    REQUIRE(std::any_of(expected.begin(), expected.end(), [](const auto &run) { return run.feedrate == 1200.; }));
    REQUIRE(std::any_of(expected.begin(), expected.end(), [](const auto &run) { return run.feedrate > 1200.; }));
    REQUIRE(std::any_of(expected.begin(), expected.end(), [&](const auto &run) { return run.fan != expected.front().fan; }));
    for (size_t i = 0; i < expected.size(); ++i) {
        INFO("state run=" << i);
        CHECK(actual[i].feedrate == expected[i].feedrate);
        CHECK(actual[i].fan == expected[i].fan);
        CHECK(actual[i].tool == expected[i].tool);
        CHECK(actual[i].width == expected[i].width);
        CHECK((actual[i].first - expected[i].first).norm() < 1e-8);
        CHECK((actual[i].last - expected[i].last).norm() < 1e-8);
    }
}

TEST_CASE("Line-width slowdown preserves spatially varying widths and physical flow",
          "[texture-mapping][line-width-gcode][line-width-dynamic-overhang]")
{
    const bool fitting = GENERATE(false, true);
    PerimeterPathGCodeFixture fixture(true, fitting, 20., true, TextureMappingModulationMode::LineWidth);
    REQUIRE(fixture.model.objects.size() == 1);
    REQUIRE(fixture.model.objects.front()->volumes.size() == 1);
    add_split_gcode_mapping_projection(*fixture.model.objects.front()->volumes.front());
    const auto moves = fixture.export_moves();
    REQUIRE_FALSE(moves.empty());
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.width < .321; }));
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.width > .949; }));
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.feedrate == 1200.; }));
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.feedrate > 1200.; }));
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.fan > 100; }));
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.fan < 100; }));
    CHECK(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.arc; }) == fitting);
    for (size_t i = 0; i < moves.size(); ++i) {
        const auto &move = moves[i];
        INFO("move=" << i << " F=" << move.feedrate << " W=" << move.width << " E=" << move.extrusion);
        REQUIRE(std::isfinite(move.length_mm));
        REQUIRE(move.length_mm > 0.);
        CHECK(move.tool == 1);
        CHECK(move.width >= .32 - 1e-5);
        CHECK(move.width <= .95 + 1e-5);
        CHECK(move.feedrate > 0.);
        CHECK(move.feedrate <= 12000.01);
        const Flow actual_flow(float(move.width), 0.2f, 0.4f);
        const double e_per_mm = actual_flow.mm3_per_mm() / (double(PI) * 1.75 * 1.75 / 4.);
        CHECK(std::abs(move.extrusion - e_per_mm * move.length_mm) < 0.00002 + e_per_mm * 0.004);
    }
}

TEST_CASE("V2 mapped rings retain arcs after constant dynamic overhang slowdown",
          "[texture-mapping][perimeter-path-gcode][perimeter-path-dynamic-arcs]")
{
    double slow_speed = 20.;
    SECTION("Twenty millimeters per second") {}
    SECTION("Nineteen millimeters per second") { slow_speed = 19.; }
    PerimeterPathGCodeFixture fixture(true, true, slow_speed);
    const auto moves = fixture.export_moves();
    require_physical_extrusion(moves, fixture.expected_e_per_mm);
    REQUIRE(std::any_of(moves.begin(), moves.end(), [](const auto &move) { return move.arc; }));
    for (const auto &move : moves) {
        CHECK(move.feedrate == Approx(slow_speed * 60.).margin(0.01));
        CHECK(move.fan > 100);
        CHECK(move.tool == moves.front().tool);
    }
}

TEST_CASE("V2 arc fitting preserves final dynamic speed and fan transition anchors",
          "[texture-mapping][perimeter-path-gcode][perimeter-path-dynamic-arcs]")
{
    PerimeterPathGCodeFixture scalar(true, false, 20., true);
    const auto linear_moves = scalar.export_moves();
    require_physical_extrusion(linear_moves, scalar.expected_e_per_mm);
    REQUIRE(std::none_of(linear_moves.begin(), linear_moves.end(), [](const auto &move) { return move.arc; }));
    PerimeterPathGCodeFixture fitted(true, true, 20., true);
    const auto arc_moves = fitted.export_moves();
    require_physical_extrusion(arc_moves, fitted.expected_e_per_mm);
    REQUIRE(std::any_of(arc_moves.begin(), arc_moves.end(), [](const auto &move) { return move.arc; }));
    const auto expected = state_runs(linear_moves), actual = state_runs(arc_moves);
    REQUIRE(expected.size() > 1);
    REQUIRE(expected.size() == actual.size());
    REQUIRE(std::any_of(expected.begin(), expected.end(), [](const auto &run) { return run.feedrate == 1200.; }));
    REQUIRE(std::any_of(expected.begin(), expected.end(), [](const auto &run) { return run.feedrate > 1200.; }));
    REQUIRE(std::any_of(expected.begin(), expected.end(), [&](const auto &run) { return run.fan != expected.front().fan; }));
    for (size_t i = 0; i < expected.size(); ++i) {
        INFO("state run=" << i);
        CHECK(actual[i].feedrate == expected[i].feedrate);
        CHECK(actual[i].fan == expected[i].fan);
        CHECK(actual[i].tool == expected[i].tool);
        CHECK(actual[i].width == expected[i].width);
        CHECK((actual[i].first - expected[i].first).norm() < 1e-8);
        CHECK((actual[i].last - expected[i].last).norm() < 1e-8);
    }
}

TEST_CASE("Dynamic overhang arc controls preserve non-Mapping G1 output",
          "[texture-mapping][perimeter-path-gcode][perimeter-path-dynamic-arcs]")
{
    bool mapping = true, fitting = false;
    SECTION("Mapping with arc fitting disabled") {}
    SECTION("Ordinary perimeter with arc fitting enabled") { mapping = false; fitting = true; }
    PerimeterPathGCodeFixture fixture(mapping, fitting, 20.);
    const auto moves = fixture.export_moves();
    require_physical_extrusion(moves, fixture.expected_e_per_mm);
    CHECK(std::none_of(moves.begin(), moves.end(), [](const auto &move) { return move.arc; }));
    for (const auto &move : moves)
        CHECK(move.feedrate == Approx(1200.).margin(0.01));
}

TEST_CASE("V2 slices and exports an object-bound 350 mm wall at default sampling resolution",
          "[texture-mapping][gcode][v2-sampling-budget]")
{
    PerimeterPathGCodeFixture fixture(true, false, 20.);
    fixture.config.set("enable_mixed_color_sublayer", false);
    fixture.config.set_key_value("printable_area", new ConfigOptionPoints({
        Vec2d(0., 0.), Vec2d(400., 0.), Vec2d(400., 400.), Vec2d(0., 400.)}));

    TextureMappingZone zone;
    zone.stable_id = 102;
    zone.component_ids = {1, 2};
    zone.sidewall_options.modulation_mode = TextureMappingModulationMode::PerimeterPathV2;
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({zone}, TextureMappingIdContext{2, 0}));
    fixture.config.set("texture_mapping_definitions", manager.serialize_definitions());

    ModelObject &object = *fixture.model.objects.front();
    object.name = "350-mm-image-wall";
    object.config.erase("wall_filament");
    REQUIRE(set_texture_mapping_object_binding(object.config, zone.stable_id));
    ModelVolume &volume = *object.volumes.front();
    volume.config.erase("wall_filament");
    volume.set_mesh(make_cube(350., 20., .8));
    volume.calculate_convex_hull();
    object.invalidate_bounding_box();
    object.instances.front()->set_offset(Vec3d(10., 10., 0.));
    object.ensure_on_bed();
    ImageTextureData texture;
    texture.image.width = texture.image.height = 1;
    texture.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    texture.image.pixels_rgba = {255, 0, 255, 255};
    texture.triangle_uvs.resize(volume.mesh().its.indices.size());
    for (SurfaceTriangleUv &uv : texture.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    }
    REQUIRE(volume.surface_color_data.replace_image_texture(std::move(texture), volume.mesh().its));

    REQUIRE_NOTHROW(fixture.print.apply(fixture.model, fixture.config));
    REQUIRE_NOTHROW(fixture.print.process());
    REQUIRE(fixture.print.objects().size() == 1);
    size_t prepared_regions = 0;
    for (const Layer *layer : fixture.print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            prepared_regions += region->perimeter_path_modulation_v2_applied ? 1 : 0;
    CHECK(prepared_regions > 1);
    const auto path = fixture.directory / "long-wall.gcode";
    REQUIRE_NOTHROW(fixture.print.export_gcode(path.string(), nullptr));
    fixture.print.wait_for_gcode_write();
    std::ifstream input(path.string(), std::ios::binary);
    const std::string output{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    CHECK(output.find(";TYPE:Outer wall") != std::string::npos);
    CHECK(output.find("G1 X") != std::string::npos);
}

TEST_CASE("Custom G-code validation warns on complete floating shell cooling markers", "[FloatingShellCooling]")
{
    const bool saved_dialect = GCodeProcessor::s_IsBBLPrinter;
    ScopeGuard restore_dialect([saved_dialect] { GCodeProcessor::s_IsBBLPrinter = saved_dialect; });
    GCodeProcessor::s_IsBBLPrinter = GENERATE(false, true);

    const std::string ordinary =
        "; Slow Down Start\n; Slow Down End\n;_FVS_START user note\n;_FVS_END \r\n"
        " ;_FVS_END\nG1 X1 ;_FVS_START\n";
    std::string first;
    std::vector<std::string> tags;
    CHECK_FALSE(GCodeProcessor::contains_reserved_tag(ordinary, first));
    CHECK_FALSE(GCodeProcessor::contains_reserved_tags(ordinary, 3, tags));
    CHECK(tags.empty());

    const std::string dialect_role = GCodeProcessor::s_IsBBLPrinter ? " FEATURE: Custom" : "TYPE:Custom";
    const std::string script = ordinary + ";_FVS_END\r\n;" + dialect_role + "\n;_FVS_START";
    REQUIRE(GCodeProcessor::contains_reserved_tag(script, first));
    CHECK(first == "_FVS_END");
    REQUIRE(GCodeProcessor::contains_reserved_tags(script, 3, tags));
    REQUIRE(tags.size() == 3);
    CHECK(tags[0] == "_FVS_END");
    CHECK(tags[1] == dialect_role);
    CHECK(tags[2] == "_FVS_START");

    tags.clear();
    REQUIRE(GCodeProcessor::contains_reserved_tags(script, 1, tags));
    REQUIRE(tags.size() == 1);
    CHECK(tags.front() == first);
}
