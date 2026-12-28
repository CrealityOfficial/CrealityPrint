#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/BoundingBox.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <optional>
#include <sstream>
#include <boost/regex.hpp>

using namespace Slic3r;
using namespace Slic3r::Test;

boost::regex perimeters_regex("G1 X[-0-9.]* Y[-0-9.]* E[-0-9.]* ; perimeter");
boost::regex infill_regex("G1 X[-0-9.]* Y[-0-9.]* E[-0-9.]* ; infill");
boost::regex skirt_regex("G1 X[-0-9.]* Y[-0-9.]* E[-0-9.]* ; skirt");

SCENARIO( "PrintGCode basic functionality", "[PrintGCode]") {
    GIVEN("A default configuration and a print test object") {
        WHEN("the output is executed with no support material") {
            Slic3r::Print print;
            Slic3r::Model model;
            Slic3r::Test::init_print({TestMesh::cube_20x20x20}, print, model, {
                { "layer_height",					0.2 },
                { "first_layer_height",				0.2 },
                { "first_layer_extrusion_width",	0 },
                { "gcode_comments",					true },
                { "start_gcode",					"" }
                });
            std::string gcode = Slic3r::Test::gcode(print);
            THEN("Some text output is generated.") {
                REQUIRE(gcode.size() > 0);
            }
            THEN("Exported text contains slic3r version") {
                REQUIRE(gcode.find(SLIC3R_VERSION) != std::string::npos);
            }
            //THEN("Exported text contains git commit id") {
            //    REQUIRE(gcode.find("; Git Commit") != std::string::npos);
            //    REQUIRE(gcode.find(SLIC3R_BUILD_ID) != std::string::npos);
            //}
            THEN("Exported text contains extrusion statistics.") {
                REQUIRE(gcode.find("; external perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; solid infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; top infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; support material extrusion width") == std::string::npos);
                REQUIRE(gcode.find("; first layer extrusion width") == std::string::npos);
            }
            THEN("Exported text does not contain cooling markers (they were consumed)") {
                REQUIRE(gcode.find(";_EXTRUDE_SET_SPEED") == std::string::npos);
            }

            THEN("GCode preamble is emitted.") {
                REQUIRE(gcode.find("G21 ; set units to millimeters") != std::string::npos);
            }

            THEN("Config options emitted for print config, default region config, default object config") {
                REQUIRE(gcode.find("; first_layer_temperature") != std::string::npos);
                REQUIRE(gcode.find("; layer_height") != std::string::npos);
                REQUIRE(gcode.find("; fill_density") != std::string::npos);
            }
            THEN("Infill is emitted.") {
                boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, infill_regex));
            }
            THEN("Perimeters are emitted.") {
				boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, perimeters_regex));
            }
            THEN("Skirt is emitted.") {
                boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, skirt_regex));
            }
            THEN("final Z height is 20mm") {
                double final_z = 0.0;
                GCodeReader reader;
                reader.apply_config(print.config());
                reader.parse_buffer(gcode, [&final_z] (GCodeReader& self, const GCodeReader::GCodeLine& line) {
                    final_z = std::max<double>(final_z, static_cast<double>(self.z())); // record the highest Z point we reach
                });
                REQUIRE(final_z == Approx(20.));
            }
        }
        WHEN("output is executed with complete objects and two differently-sized meshes") {
            Slic3r::Print print;
            Slic3r::Model model;
            Slic3r::Test::init_print({TestMesh::cube_20x20x20,TestMesh::cube_20x20x20}, print, model, {
                { "first_layer_extrusion_width",    0 },
                { "first_layer_height",             0.3 },
                { "layer_height",                   0.2 },
                { "support_material",               false },
                { "raft_layers",                    0 },
                { "complete_objects",               true },
                { "gcode_comments",                 true },
                { "between_objects_gcode",          "; between-object-gcode" }
                });
            std::string gcode = Slic3r::Test::gcode(print);
            THEN("Some text output is generated.") {
                REQUIRE(gcode.size() > 0);
            }
            THEN("Infill is emitted.") {
                boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, infill_regex));
            }
            THEN("Perimeters are emitted.") {
                boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, perimeters_regex));
            }
            THEN("Skirt is emitted.") {
                boost::smatch has_match;
                REQUIRE(boost::regex_search(gcode, has_match, skirt_regex));
            }
            THEN("Between-object-gcode is emitted.") {
                REQUIRE(gcode.find("; between-object-gcode") != std::string::npos);
            }
            THEN("final Z height is 20.1mm") {
                double final_z = 0.0;
                GCodeReader reader;
                reader.apply_config(print.config());
                reader.parse_buffer(gcode, [&final_z] (GCodeReader& self, const GCodeReader::GCodeLine& line) {
                    final_z = std::max(final_z, static_cast<double>(self.z())); // record the highest Z point we reach
                });
                REQUIRE(final_z == Approx(20.1));
            }
            THEN("Z height resets on object change") {
                double final_z = 0.0;
                bool reset = false;
                GCodeReader reader;
                reader.apply_config(print.config());
                reader.parse_buffer(gcode, [&final_z, &reset] (GCodeReader& self, const GCodeReader::GCodeLine& line) {
                    if (final_z > 0 && std::abs(self.z() - 0.3) < 0.01 ) { // saw higher Z before this, now it's lower
                        reset = true;
                    } else {
                        final_z = std::max(final_z, static_cast<double>(self.z())); // record the highest Z point we reach
                    }
                });
                REQUIRE(reset == true);
            }
            THEN("Shorter object is printed before taller object.") {
                double final_z = 0.0;
                bool reset = false;
                GCodeReader reader;
                reader.apply_config(print.config());
                reader.parse_buffer(gcode, [&final_z, &reset] (GCodeReader& self, const GCodeReader::GCodeLine& line) {
                    if (final_z > 0 && std::abs(self.z() - 0.3) < 0.01 ) { 
                        reset = (final_z > 20.0);
                    } else {
                        final_z = std::max(final_z, static_cast<double>(self.z())); // record the highest Z point we reach
                    }
                });
                REQUIRE(reset == true);
            }
        }
        WHEN("the output is executed with support material") {
            std::string gcode = ::Test::slice({TestMesh::cube_20x20x20}, {
                { "first_layer_extrusion_width",    0 },
                { "support_material",               true },
                { "raft_layers",                    3 },
                { "gcode_comments",                 true }
                });
            THEN("Some text output is generated.") {
                REQUIRE(gcode.size() > 0);
            }
            THEN("Exported text contains extrusion statistics.") {
                REQUIRE(gcode.find("; external perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; solid infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; top infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; support material extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; first layer extrusion width") == std::string::npos);
            }
            THEN("Raft is emitted.") {
                REQUIRE(gcode.find("; raft") != std::string::npos);
            }
        }
        WHEN("the output is executed with a separate first layer extrusion width") {
			std::string gcode = ::Test::slice({ TestMesh::cube_20x20x20 }, {
                { "first_layer_extrusion_width", "0.5" }
                });
            THEN("Some text output is generated.") {
                REQUIRE(gcode.size() > 0);
            }
            THEN("Exported text contains extrusion statistics.") {
                REQUIRE(gcode.find("; external perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; perimeters extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; solid infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; top infill extrusion width") != std::string::npos);
                REQUIRE(gcode.find("; support material extrusion width") == std::string::npos);
                REQUIRE(gcode.find("; first layer extrusion width") != std::string::npos);
            }
        }
        WHEN("Cooling is enabled and the fan is disabled.") {
			std::string gcode = ::Test::slice({ TestMesh::cube_20x20x20 }, {
				{ "cooling",                    true },
                { "disable_fan_first_layers",   5 }
                });
            THEN("GCode to disable fan is emitted."){
                REQUIRE(gcode.find("M107") != std::string::npos);
            }
        }
        WHEN("end_gcode exists with layer_num and layer_z") {
			std::string gcode = ::Test::slice({ TestMesh::cube_20x20x20 }, {
				{ "end_gcode",              "; Layer_num [layer_num]\n; Layer_z [layer_z]" },
                { "layer_height",           0.1 },
                { "first_layer_height",     0.1 }
                });
            THEN("layer_num and layer_z are processed in the end gcode") {
                REQUIRE(gcode.find("; Layer_num 199") != std::string::npos);
                REQUIRE(gcode.find("; Layer_z 20") != std::string::npos);
            }
        }
        WHEN("current_extruder exists in start_gcode") {
            {
				std::string gcode = ::Test::slice({ TestMesh::cube_20x20x20 }, {
					{ "start_gcode", "; Extruder [current_extruder]" }
                });
                THEN("current_extruder is processed in the start gcode and set for first extruder") {
                    REQUIRE(gcode.find("; Extruder 0") != std::string::npos);
                }
            }
			{
                DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
                config.set_num_extruders(4);
                config.set_deserialize_strict({
                    { "start_gcode",                    "; Extruder [current_extruder]" },
                    { "infill_extruder",                2 },
                    { "solid_infill_extruder",          2 },
                    { "perimeter_extruder",             2 },
                    { "support_material_extruder",      2 },
                    { "support_material_interface_extruder", 2 }
                });
                std::string gcode = Slic3r::Test::slice({TestMesh::cube_20x20x20}, config);
                THEN("current_extruder is processed in the start gcode and set for second extruder") {
                    REQUIRE(gcode.find("; Extruder 1") != std::string::npos);
                }
            }
        }

        WHEN("layer_num represents the layer's index from z=0") {
			std::string gcode = ::Test::slice({ TestMesh::cube_20x20x20, TestMesh::cube_20x20x20 }, {
				{ "complete_objects",               true },
                { "gcode_comments",                 true },
                { "layer_gcode",                    ";Layer:[layer_num] ([layer_z] mm)" },
                { "layer_height",                   0.1 },
                { "first_layer_height",             0.1 }
                });
			// End of the 1st object.
            std::string token = ";Layer:199 ";
			size_t pos = gcode.find(token);
			THEN("First and second object last layer is emitted") {
				// First object
				REQUIRE(pos != std::string::npos);
				pos += token.size();
				REQUIRE(pos < gcode.size());
				double z = 0;
				REQUIRE((sscanf(gcode.data() + pos, "(%lf mm)", &z) == 1));
				REQUIRE(z == Approx(20.));
				// Second object
				pos = gcode.find(";Layer:399 ", pos);
				REQUIRE(pos != std::string::npos);
				pos += token.size();
				REQUIRE(pos < gcode.size());
				REQUIRE((sscanf(gcode.data() + pos, "(%lf mm)", &z) == 1));
				REQUIRE(z == Approx(20.));
			}
        }
    }
}


static DynamicPrintConfig two_filament_timelapse_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // Define both physical material slots on the default single nozzle.
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    config.set_key_value("filament_colour", new ConfigOptionStrings{"#F2754E", "#F2754E"});
    config.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "PLA"});
    config.set_key_value("filament_soluble", new ConfigOptionBools{false, false});
    config.set_key_value("filament_is_support", new ConfigOptionBools{false, false});
    config.set_key_value("filament_map", new ConfigOptionInts{1, 1});
    config.set_key_value("filament_map_2", new ConfigOptionInts{0, 0});
    config.set_deserialize_strict({
        {"timelapse_type", "1"},
        {"multicolor_method", "1"},
        {"single_extruder_multi_material", "1"},
        {"flush_into_infill", "0"},
        {"flush_into_objects", "0"},
        {"flush_into_support", "0"},
        {"flush_into_skeleton", "0"},
        {"flush_into_solid_skeleton", "0"},
        {"sparse_infill_pattern", "locked-zag"},
        {"sparse_infill_density", "10%"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"bottom_shell_layers", "1"},
        {"top_shell_layers", "1"},
        {"top_shell_thickness", "0"},
        {"bottom_shell_thickness", "0"},
        {"bottom_fill_flush_layers", "0"},
        {"top_fill_flush_layers", "0"},
        {"wall_loops", "2"},
        {"skirt_loops", "0"},
        {"brim_type", "no_brim"},
        {"flush_volumes_matrix", "0,30,30,0"},
        {"filament_minimal_purge_on_wipe_tower", "0,0"},
        {"prime_tower_width", "20"},
        {"prime_tower_brim_width", "0"},
        {"wipe_tower_x", "10"},
        {"wipe_tower_y", "10"},
        {"machine_start_gcode", "G90\nM83\n"},
        {"machine_end_gcode", ""},
        {"filament_start_gcode", ";,;"},
        {"filament_end_gcode", ";,;"}
    });
    return config;
}

static void add_timelapse_cubes(Model& model, double width, double height, std::optional<double> second_height = std::nullopt)
{
    for (int tool = 1; tool <= 2; ++tool) {
        ModelObject* object = model.add_object();
        object->name = "timelapse_" + std::to_string(tool);
        TriangleMesh mesh = make_cube(width, width, tool == 1 ? height : second_height.value_or(height));
        mesh.translate(Vec3f(60.f + 45.f * (tool - 1), 60.f, 0.f));
        object->add_volume(std::move(mesh));
        object->add_instance();
        object->config.set_key_value("extruder", new ConfigOptionInt(tool));
        object->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(tool));
    }
}

TEST_CASE("Smooth timelapse keeps automatic no-tower infill material changes", "[PrintGCode][timelapse][no_wipe_tower]")
{
    DynamicPrintConfig config = two_filament_timelapse_config();
    config.set_deserialize_strict({
        {"printer_model", "SPARKX i7"},
        {"enable_prime_tower", "0"},
        // These prime-tower preferences must not change the camera tower's tool or height.
        {"wipe_tower_filament", "1"},
        {"wipe_tower_no_sparse_layers", "1"},
        {"change_filament_gcode", "; OUTSIDE_PURGE\nT[next_extruder]\n"},
        {"time_lapse_gcode", "; CAMERA_SHOT\nG1 X267 Y110 F24000\n"}
    });
    Print print;
    Model model;
    add_timelapse_cubes(model, 30., 3.);
    print.apply(model, config);
    print.set_status_silent();

    REQUIRE_FALSE(print.has_wipe_tower());
    REQUIRE(print.needs_timelapse_tower());
    const std::string output = Test::gcode(print);
    CHECK_FALSE(print.config().enable_prime_tower.value);
    REQUIRE(output.find("; NO_WIPE_TOWER_NO_PURGE_") != std::string::npos);
    REQUIRE(output.find("; CAMERA_SHOT\n") != std::string::npos);
    REQUIRE(output.find("; CP EMPTY GRID START") != std::string::npos);
    CHECK(output.find("[change_filament_gcode]") == std::string::npos);
    CHECK(output.find("[deretraction") == std::string::npos);
    REQUIRE_FALSE(print.first_layer_wipe_tower_corners().empty());
    REQUIRE_FALSE(print.wipe_tower_data().tool_changes.empty());
    CHECK(print.wipe_tower_data().priming->empty());
    CHECK(print.wipe_tower_data().final_purge->gcode.empty());
    CHECK(print.wipe_tower_data().number_of_toolchanges == 0);
    size_t tower_layer = 0;
    for (const LayerTools& layer : print.tool_ordering()) {
        if (!layer.has_wipe_tower)
            continue;
        REQUIRE(tower_layer < print.wipe_tower_data().tool_changes.size());
        const auto& paths = print.wipe_tower_data().tool_changes[tower_layer++];
        REQUIRE(paths.size() == 1);
        CHECK(paths.front().initial_tool == paths.front().new_tool);
        CHECK(paths.front().new_tool == int(layer.extruders.back()));
        CHECK(paths.front().purge_volume == 0.f);
        CHECK_FALSE(paths.front().is_tool_change);
        CHECK(paths.front().print_z == Approx(layer.print_z));
    }
    CHECK(tower_layer == print.wipe_tower_data().tool_changes.size());

    // Check the emitted order on every complete model layer: both model tools,
    // then one photo and one camera-tower path, without a tower toolchange.
    size_t layer_begin = output.find(";LAYER_CHANGE\n");
    size_t camera_count = 0;
    while (layer_begin != std::string::npos) {
        const size_t next = output.find(";LAYER_CHANGE\n", layer_begin + 1);
        const size_t block_end = next == std::string::npos ? output.find("; EXECUTABLE_BLOCK_END", layer_begin) : next;
        const std::string block = output.substr(layer_begin, block_end - layer_begin);
        const size_t shot = block.find("; CAMERA_SHOT\n");
        REQUIRE(shot != std::string::npos);
        CHECK(block.find("; CAMERA_SHOT\n", shot + 1) == std::string::npos);
        const size_t tower = block.find("; CP EMPTY GRID START");
        REQUIRE(tower != std::string::npos);
        CHECK(shot < tower);
        CHECK(block.find("\nT", shot) == std::string::npos);
        ++camera_count;
        layer_begin = next;
    }
    CHECK(camera_count == tower_layer);
}

TEST_CASE("Standalone time flush returns to the zero-offset tower entry before changing tools",
          "[PrintGCode][time_flush][standalone_flush_return]")
{
    DynamicPrintConfig config = two_filament_timelapse_config();
    config.set_deserialize_strict({
        {"printer_model", "SPARKX i8"},
        {"enable_prime_tower", "1"},
        {"prime_tower_toolchange_at_start", "1"},
        {"prime_tower_start_offset", "2"},
        // Pre-flush places the purge start 2 mm inside the toolchange entry.
        {"filament_pre_flush_volume", "20,20"},
        {"wipe_tower_no_sparse_layers", "0"},
        {"timelapse_type", "-1"},
        {"z_hop", "3"},
        {"travel_slope", "1"},
        {"time_flush_interval", "1"},
        {"time_flush_gcode", "G0 X266 Y110 F30000\nM400\n"},
        {"change_filament_gcode", "T[next_extruder]\n"}
    });
    Print print;
    Model model;
    add_timelapse_cubes(model, 20., 0.4);
    print.apply(model, config);
    const std::string output = Test::gcode(print);

    const size_t layer = output.find(";LAYER_CHANGE\n;Z:0.4\n");
    REQUIRE(layer != std::string::npos);
    const size_t flush = output.find("; TIME_FLUSH_START\n", layer);
    REQUIRE(flush != std::string::npos);
    const size_t end = output.find("; TIME_FLUSH_END\n", flush);
    REQUIRE(end != std::string::npos);
    const size_t change = output.find("\nT", flush);
    REQUIRE(change != std::string::npos);
    REQUIRE(change > end);
    const size_t prime = output.find("\nG1 E", change);
    REQUIRE(prime != std::string::npos);

    // The short ramp reaches the entry before the flush, so cooling can remove
    // the otherwise redundant XY move between the flush and the descent.
    GCodeReader reader;
    reader.parse_buffer(output.substr(layer, flush - layer));
    REQUIRE(reader.z() == Approx(3.4));
    const Vec2f entry(reader.x(), reader.y());
    reader.parse_buffer(output.substr(flush, end - flush));
    CHECK(reader.x() == Approx(entry.x()));
    CHECK(reader.y() == Approx(entry.y()));
    reader.parse_buffer(output.substr(end, change - end));
    CHECK(reader.z() == Approx(0.4));
    CHECK(reader.x() == Approx(entry.x()));
    CHECK(reader.y() == Approx(entry.y()));
    reader.parse_buffer(output.substr(change, prime - change));
    CHECK((Vec2f(reader.x(), reader.y()) - entry).norm() == Approx(2.));
}

static DynamicPrintConfig in_tower_timelapse_config()
{
    DynamicPrintConfig config = two_filament_timelapse_config();
    config.set_deserialize_strict({
        {"printer_model", "SPARKX i8"},
        {"printable_area", "0x0,260x0,260x260,0x260"},
        {"enable_prime_tower", "1"},
        {"prime_tower_toolchange_at_start", "1"},
        {"change_filament_gcode", "; IN_TOWER_CHANGE\nT[next_extruder]\n"},
        {"time_lapse_gcode", R"({if !spiral_mode && print_sequence != "by object" && layer_num != 0}
;don't support timelapse gcode in spiral_mode and by object sequence for I3 structure printer
;time lapse begin
M5001 G92 E0
M5001 G17
M5001 G2 Z{layer_z + 0.4} I0.86 J0.86 P1 F20000 ; spiral lift a little
M5001 G1 X267 Y110 F24000 ; move to safe pos
M5001 P15
M5001 M400 P300
M5001 G92 E0
;time lapse end
{endif})"}
    });
    return config;
}

TEST_CASE("In-tower lift aims at the camera only when the ramp stays on the plate",
          "[PrintGCode][timelapse][in_tower_timelapse]")
{
    enum class Approach { Normal, RampOutside, ArcOutside, Vertical };
    const auto approach = GENERATE(Approach::Normal, Approach::RampOutside, Approach::ArcOutside, Approach::Vertical);
    const bool vertical = approach == Approach::Vertical;
    const bool long_ramp = approach == Approach::RampOutside || approach == Approach::ArcOutside;
    // At X259 the ramp fits, but the following I0.86 J0.86 circle reaches X261.08.
    const std::string camera_x = approach == Approach::ArcOutside ? "259" : "267";
    CAPTURE(vertical, long_ramp, camera_x);
    DynamicPrintConfig config = in_tower_timelapse_config();
    auto& script = config.opt_string("time_lapse_gcode");
    script.replace(script.find("267"), 3, camera_x);
    config.set_deserialize_strict({
        {"wipe_tower_no_sparse_layers", "0"},
        {"travel_speed", "500"},
        // 5 mm at 1 degree gives a 286 mm run, even from the far end of the tower wipe.
        {"z_hop", long_ramp ? "5" : "0.4"},
        {"travel_slope", vertical ? "90" : "1"}
    });
    Print print;
    Model model;
    add_timelapse_cubes(model, 8., 0.4);
    print.apply(model, config);
    const std::string output = Test::gcode(print);
    REQUIRE(print.has_wipe_tower());
    CHECK(output.find("_TIMELAPSE_TOWER_RETURN") == std::string::npos);

    // The first layer expands to an empty script. Its lift still belongs to the tower block.
    const size_t first = output.find("; CP TOOLCHANGE START\n");
    const size_t first_change = output.find("; IN_TOWER_CHANGE\n", first);
    const size_t second = output.find(";LAYER_CHANGE\n;Z:0.4\n");
    REQUIRE(second != std::string::npos);
    REQUIRE(first < first_change);
    REQUIRE(first_change < second);
    GCodeReader reader;
    float first_lift_z = 0.f;
    reader.parse_buffer(output.substr(first, first_change - first), [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        if (line.travel() && line.has_z())
            first_lift_z = std::max(first_lift_z, line.z());
    });
    const double hop = long_ramp ? 5. : 0.4;
    CHECK(first_lift_z == Approx(0.2 + hop));

    const size_t camera = output.find("\nM5001 ");
    REQUIRE(camera > second);
    const size_t change = output.find("; IN_TOWER_CHANGE\n", second);
    REQUIRE(change != std::string::npos);
    REQUIRE(camera < change);
    CHECK(output.find("\nM5001 G92 E0\nM5001 G17\n"
                      "M5001 G2 Z0.8 I0.86 J0.86 P1 F20000 ; spiral lift a little\n"
                      "M5001 G1 X" + camera_x + " Y110 F24000 ; move to safe pos\n"
                      "M5001 P15\nM5001 M400 P300\nM5001 G92 E0\n", second) == camera);

    // Derive the real entry from a camera-off slice, independently of the ramp direction.
    config.set_deserialize_strict({{"timelapse_type", "-1"}});
    Print control;
    control.apply(model, config);
    const std::string reference = Test::gcode(control);
    const size_t reference_layer = reference.find(";LAYER_CHANGE\n;Z:0.4\n");
    REQUIRE(reference_layer != std::string::npos);
    const size_t reference_change = reference.find("; IN_TOWER_CHANGE\n", reference_layer);
    REQUIRE(reference_change != std::string::npos);
    reader.parse_buffer(reference.substr(reference_layer, reference_change - reference_layer));
    const Vec2f tower(reader.x(), reader.y());

    // Keep only positioning after the last extrusion or wipe.
    reader.reset();
    Vec2f departure = Vec2f::Zero();
    std::vector<GCodeReader::GCodeLine> moves;
    reader.parse_buffer(output.substr(second, camera - second), [&](GCodeReader& pos, const GCodeReader::GCodeLine& line) {
        if (line.has_e() && (line.has_x() || line.has_y()))
            moves.clear();
        else if ((line.travel() || line.cmd_is("G0")) && (line.has_x() || line.has_y() || line.has_z())) {
            departure = Vec2f(pos.x(), pos.y());
            moves.push_back(line);
        }
    });
    REQUIRE(moves.size() == 1);
    const auto& lift = moves.front();
    REQUIRE(lift.has_z());
    CHECK(lift.z() == Approx(0.4 + hop));
    if (vertical) {
        CHECK_FALSE(lift.has_x());
        CHECK_FALSE(lift.has_y());
    } else {
        REQUIRE(lift.has_x());
        REQUIRE(lift.has_y());
        const Vec2f top(lift.x(), lift.y());
        CAPTURE(departure.x(), departure.y(), top.x(), top.y(), tower.x(), tower.y());
        CHECK(top.minCoeff() >= 0.f);
        CHECK(top.maxCoeff() <= 260.f);
        const Vec2f target = long_ramp ? tower : Vec2f(267.f, 110.f);
        CHECK((top - departure).normalized().dot((target - departure).normalized()) == Approx(1.).margin(1e-6));
        if (long_ramp) {
            const Vec2f park(std::stof(camera_x), 110.f);
            REQUIRE((park - departure).norm() < hop / std::tan(PI / 180.));
            CHECK((top - tower).norm() < 0.001f);
        }
    }

    // Even when the ramp reached the tower, firmware may have executed M5001.
    moves.clear();
    reader.parse_buffer(output.substr(camera, change - camera), [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        if ((line.travel() || line.cmd_is("G0")) && (line.has_x() || line.has_y() || line.has_z()))
            moves.push_back(line);
    });
    REQUIRE(moves.size() == 2);
    const auto& entry = moves.front();
    REQUIRE(entry.has_x());
    REQUIRE(entry.has_y());
    REQUIRE(entry.has_f());
    CHECK(entry.x() == Approx(tower.x()));
    CHECK(entry.y() == Approx(tower.y()));
    CHECK(entry.f() == Approx(30000.));
    CHECK_FALSE(entry.has_z());
    CHECK_FALSE(moves.back().has_x());
    CHECK_FALSE(moves.back().has_y());
    CHECK(moves.back().z() == Approx(0.4));
}

TEST_CASE("In-tower timelapse returns directly to the tower whether or not a merged flush is due",
          "[PrintGCode][timelapse][time_flush][in_tower_timelapse][timelapse_flush_return]")
{
    const bool due = GENERATE(false, true);
    const bool long_ramp = GENERATE(false, true);
    CAPTURE(due, long_ramp);
    // The longer ramp would reach the off-plate camera, so the lift ends at the tower instead.
    const double top_z = long_ramp ? 5.4 : 0.8;
    const double prime_speed = long_ramp ? 100. : 30.;
    DynamicPrintConfig config = in_tower_timelapse_config();
    config.set_key_value("deretraction_speed", new ConfigOptionFloats{prime_speed});
    config.set_deserialize_strict({
        {"wipe_tower_no_sparse_layers", "0"},
        {"prime_tower_start_offset", "0"},
        {"retraction_speed", "30"},
        {"retract_length_toolchange", "0.8"},
        {"travel_speed", "500"},
        {"z_hop", long_ramp ? "5" : "0.4"},
        {"travel_slope", long_ramp ? "1" : "3"},
        {"time_flush_interval", due ? "1" : "10800"},
        {"change_filament_gcode", "{if !time_flush_has_toolchange}\nT[next_extruder]\n{endif}\n"},
        {"time_flush_gcode", "{if time_flush_has_toolchange}\nG0 X266 F30000\nT[next_extruder]\n"
                             "G0 X{return_x} F30000\n{endif}\n"}
    });
    Print print;
    Model model;
    add_timelapse_cubes(model, 20., 0.4);
    print.apply(model, config);
    const std::string output = Test::gcode(print);

    const size_t layer = output.find(";LAYER_CHANGE\n;Z:0.4\n");
    REQUIRE(layer != std::string::npos);
    const size_t camera = output.find("\nM5001 ", layer);
    REQUIRE(camera != std::string::npos);
    const size_t change = output.find("\nT", camera);
    REQUIRE(change != std::string::npos);
    // With zero offset, both branches must reach the same entry listed in the candidate marker.
    const size_t marker = output.find(";TIME_FLUSH_TOOLCHANGE: ", camera);
    REQUIRE(marker < change);
    std::istringstream target(output.substr(marker, output.find('\n', marker) - marker));
    std::string tag;
    size_t id;
    float tower_x, tower_y;
    REQUIRE(static_cast<bool>(target >> tag >> id >> tower_x >> tower_y));

    GCodeReader reader;
    reader.parse_buffer(output.substr(layer, camera - layer));
    REQUIRE(reader.z() == Approx(top_z));
    if (long_ramp) {
        REQUIRE(reader.x() == Approx(tower_x));
        REQUIRE(reader.y() == Approx(tower_y));
    }
    const size_t flush = output.find("; TIME_FLUSH_START\n", marker);
    REQUIRE((flush < change) == due);
    const size_t end = due ? output.find("; TIME_FLUSH_END\n", change) : change;
    REQUIRE(end != std::string::npos);
    std::vector<GCodeReader::GCodeLine> moves;
    reader.parse_buffer(output.substr(camera, end - camera), [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        if ((line.cmd_is("G0") || line.cmd_is("G1")) && (line.has_x() || line.has_y() || line.has_z()))
            moves.push_back(line);
    });
    if (due) {
        // M5001 can leave Z at 0.8 and Y at 110. The script restores only X.
        REQUIRE(moves.size() >= 4);
        if (long_ramp)
            CHECK(moves.front().z() == Approx(top_z));
        for (const auto& move : moves)
            if (move.has_z())
                CHECK(move.z() <= top_z + 0.001);
        CHECK_FALSE(moves[moves.size() - 3].has_y());
    } else {
        REQUIRE(moves.size() == 2);
    }
    const auto& entry = moves[moves.size() - 2];
    REQUIRE(entry.has_x());
    REQUIRE(entry.has_y());
    CHECK(entry.x() == Approx(tower_x));
    CHECK(entry.y() == Approx(tower_y));
    CHECK_FALSE(entry.has_z());
    CHECK(moves.back().z() == Approx(0.4));

    // Cooling may omit a repeated F when the replaced approach and prime both run at 100 mm/s.
    const size_t prime = output.find("\nG1 E", end);
    REQUIRE(prime != std::string::npos);
    reader.parse_buffer(output.substr(end, output.find('\n', prime + 1) - end));
    CHECK(reader.f() == Approx(prime_speed * 60.));
}

TEST_CASE("A timelapse lift from a low tower clears the model before moving sideways",
          "[PrintGCode][timelapse][in_tower_timelapse][low_tower_camera]")
{
    const double z_offset = GENERATE(0., 0.12);
    const bool due = GENERATE(false, true);
    CAPTURE(z_offset, due);
    DynamicPrintConfig config = in_tower_timelapse_config();
    config.set_deserialize_strict({
        {"timelapse_type", "0"},
        {"wipe_tower_no_sparse_layers", "1"},
        {"wipe_tower_extra_interlayer_wipe_layers", "0"},
        {"travel_slope", "3"},
        {"z_hop", "0.4"},
        {"time_flush_interval", due ? "1" : "10800"},
        {"change_filament_gcode", "{if !time_flush_has_toolchange}\nT[next_extruder]\n{endif}\n"},
        {"time_flush_gcode", "{if time_flush_has_toolchange}\nG0 X266 F30000\nT[next_extruder]\n"
                             "G0 X{return_x} F30000\n{endif}\n"}
    });
    config.set_key_value("z_offset", new ConfigOptionFloat(z_offset));
    Print print;
    Model model;
    add_timelapse_cubes(model, 12., 3.2);
    // Print both cubes in one filament for ten layers, leaving the tower below the model.
    for (auto* object : model.objects)
        object->layer_config_ranges[{0.6, 2.6}].set("extruder", 1);
    print.apply(model, config);
    const std::string output = Test::gcode(print);
    const size_t layer = output.find(";LAYER_CHANGE\n;Z:2.8\n");
    REQUIRE(layer != std::string::npos);
    const size_t next = output.find(";LAYER_CHANGE\n", layer + 1);
    const size_t camera = output.find("\nM5001 ", layer);
    REQUIRE(next != std::string::npos);
    REQUIRE(camera < next);
    const size_t wiped = output.rfind("; WIPE_TOWER_END", camera);
    REQUIRE(wiped != std::string::npos);
    REQUIRE(wiped > layer);

    GCodeReader reader;
    reader.parse_buffer(output.substr(layer, wiped - layer));
    REQUIRE(reader.z() == Approx(1.0 + z_offset));
    reader.parse_buffer(output.substr(wiped, camera - wiped), [&](GCodeReader&, const GCodeReader::GCodeLine& line) {
        if (line.has_x() || line.has_y() || line.has_z()) {
            CHECK(line.cmd_is("G1"));
            CHECK_FALSE(line.has_x());
            CHECK_FALSE(line.has_y());
        }
    });
    CHECK(reader.z() == Approx(3.2 + z_offset));
    CHECK((output.find("; TIME_FLUSH_START\n", camera) < next) == due);
}

TEST_CASE("In-tower timelapse uses the new model layer when the tool changes before the first extrusion",
          "[PrintGCode][timelapse][in_tower_timelapse][timelapse_layer_z]")
{
    const double z_offset = GENERATE(0., 0.12);
    CAPTURE(z_offset);
    DynamicPrintConfig config = in_tower_timelapse_config();
    config.set_deserialize_strict({
        {"timelapse_type", "0"},
        {"wipe_tower_no_sparse_layers", "1"},
        {"wipe_tower_extra_interlayer_wipe_layers", "0"},
        {"z_hop", "0.4"}
    });
    config.set_key_value("z_offset", new ConfigOptionFloat(z_offset));
    Print print;
    Model model;
    // The T1 cube ends on layer three. Layer four starts with a change to T0
    // before any model move advances the writer from Z0.6 to Z0.8.
    add_timelapse_cubes(model, 12., 3., 0.6);
    print.apply(model, config);
    const std::string output = Test::gcode(print);

    const size_t layer = output.find(";LAYER_CHANGE\n;Z:0.8\n");
    REQUIRE(layer != std::string::npos);
    const size_t next = output.find(";LAYER_CHANGE\n", layer + 1);
    REQUIRE(next != std::string::npos);
    const size_t camera = output.find("M5001 G2 ", layer);
    REQUIRE(camera < next);
    REQUIRE(output.find("; IN_TOWER_CHANGE\nT0", camera) < next);

    GCodeReader reader;
    reader.parse_buffer(output.substr(layer, camera - layer));
    CHECK(reader.z() == Approx(1.2 + z_offset));
    reader.parse_line(output.substr(camera, output.find('\n', camera) - camera),
                      [&](GCodeReader&, const GCodeReader::GCodeLine& arc) {
                          REQUIRE(arc.has_z());
                          CHECK(arc.z() == Approx(1.2 + z_offset));
                      });
}
