#include <catch2/catch.hpp>
#include <boost/nowide/cstdio.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Print.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/ModelVolume.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

SCENARIO("PrintObject: Perimeter generation", "[PrintObject]") {
    GIVEN("20mm cube and default config") {
        WHEN("make_perimeters() is called")  {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, { { "fill_density", 0 } });
			const PrintObject &object = *print.objects().front();
			THEN("67 layers exist in the model") {
                REQUIRE(object.layers().size() == 66);
            }
            THEN("Every layer in region 0 has 1 island of perimeters") {
                for (const Layer *layer : object.layers())
                    REQUIRE(layer->regions().front()->perimeters.entities.size() == 1);
            }
            THEN("Every layer in region 0 has 3 paths in its perimeters list.") {
                for (const Layer *layer : object.layers())
                    REQUIRE(layer->regions().front()->perimeters.items_count() == 3);
            }
        }
    }
}

SCENARIO("Print: Skirt generation", "[Print]") {
    GIVEN("20mm cube and default config") {
        WHEN("Skirts is set to 2 loops")  {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
            	{ "skirt_height", 	1 },
        		{ "skirt_distance", 1 },
        		{ "skirts", 		2 }
            });
            THEN("Skirt Extrusion collection has 2 loops in it") {
                REQUIRE(print.skirt().items_count() == 2);
                REQUIRE(print.skirt().flatten().entities.size() == 2);
            }
        }
    }
}

SCENARIO("Print: Changing number of solid surfaces does not cause all surfaces to become internal.", "[Print]") {
    GIVEN("sliced 20mm cube and config with top_solid_surfaces = 2 and bottom_solid_surfaces = 1") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
		config.set_deserialize_strict({
			{ "top_solid_layers",		2 },
			{ "bottom_solid_layers",	1 },
			{ "layer_height",			0.25 }, // get a known number of layers
			{ "first_layer_height",		0.25 }
			});
        Slic3r::Print print;
        Slic3r::Model model;
        Slic3r::Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
        // Precondition: Ensure that the model has 2 solid top layers (39, 38)
        // and one solid bottom layer (0).
		auto test_is_solid_infill = [&print](size_t obj_id, size_t layer_id) {
		    const Layer &layer = *(print.objects().at(obj_id)->get_layer((int)layer_id));
		    // iterate over all of the regions in the layer
		    for (const LayerRegion *region : layer.regions()) {
		        // for each region, iterate over the fill surfaces
		        for (const Surface &surface : region->fill_surfaces.surfaces)
		            CHECK(surface.is_solid());
		    }
		};
        print.process();
        test_is_solid_infill(0,  0); // should be solid
        test_is_solid_infill(0, 79); // should be solid
        test_is_solid_infill(0, 78); // should be solid
        WHEN("Model is re-sliced with top_solid_layers == 3") {
			config.set("top_solid_layers", 3);
			print.apply(model, config);
            print.process();
            THEN("Print object does not have 0 solid bottom layers.") {
                test_is_solid_infill(0, 0);
            }
            AND_THEN("Print object has 3 top solid layers") {
                test_is_solid_infill(0, 79);
                test_is_solid_infill(0, 78);
                test_is_solid_infill(0, 77);
            }
        }
    }
}

SCENARIO("Print: Brim generation", "[Print]") {
    GIVEN("20mm cube and default config, 1mm first layer width") {
        WHEN("Brim is set to 3mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "first_layer_extrusion_width", 	1 },
	        	{ "brim_width", 					3 }
	        });
            THEN("Brim Extrusion collection has 3 loops in it") {
                //REQUIRE(print.brim().items_count() == 3);
            }
        }
        WHEN("Brim is set to 6mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "first_layer_extrusion_width", 	1 },
	        	{ "brim_width", 					6 }
	        });
            THEN("Brim Extrusion collection has 6 loops in it") {
                //REQUIRE(print.brim().items_count() == 6);
            }
        }
        WHEN("Brim is set to 6mm, extrusion width 0.5mm")  {
	        Slic3r::Print print;
	        Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
	        	{ "first_layer_extrusion_width", 	1 },
	        	{ "brim_width", 					6 },
	        	{ "first_layer_extrusion_width", 	0.5 }
	        });
			print.process();
            THEN("Brim Extrusion collection has 12 loops in it") {
                //REQUIRE(print.brim().items_count() == 14);
            }
        }
    }
}

TEST_CASE("Print: automatic filament mapping stays unchanged after G-code export", "[Print][FilamentMap]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    // These counts must also be explicit when preset option metadata is not initialized.
    config.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(2, 0.4);
    config.option<ConfigOptionFloats>("filament_diameter")->values.assign(2, 1.75);
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#ff0000", "#00ff00"};
    config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmAutoForSaving;
    config.option<ConfigOptionInts>("filament_map")->values.assign(2, 1);
    config.option<ConfigOptionInts>("filament_map_2")->values.assign(2, 0);
    config.option<ConfigOptionInts>("filament_volume_map")->values.assign(2, 0);
    // Runtime IDs must resolve even without flush-volume optimization data.
    config.option<ConfigOptionFloats>("flush_volumes_matrix")->values.clear();

    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, {"#ff0000", "#00ff00"});
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Print print;
    Model model;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    model.objects.front()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(3));
    print.apply(model, config);

    REQUIRE(print.mixed_filament_manager().mixed_filaments().size() == 1);
    REQUIRE(print.mixed_filament_manager().expand_filament_usage({3}, 2).valid());

    const boost::filesystem::path output = boost::filesystem::absolute(boost::filesystem::unique_path("filament-map-%%%%-%%%%.gcode"));
    print.process();
    REQUIRE_FALSE(print.tool_ordering().empty());
    REQUIRE_FALSE(print.tool_ordering().all_extruders().empty());
    for (const LayerTools& layer_tools : print.tool_ordering())
        for (const unsigned int physical_tool : layer_tools.extruders) {
            CAPTURE(layer_tools.layer_index, physical_tool);
            CHECK(physical_tool < 2);
        }
    for (const unsigned int physical_tool : print.tool_ordering().all_extruders())
        CHECK(physical_tool < 2);
    GCodeProcessorResult result;
    print.export_gcode(output.string(), &result, nullptr);
    print.wait_for_gcode_write();
    REQUIRE(print.finished());

    CHECK(print.apply(model, config) == PrintBase::APPLY_STATUS_UNCHANGED);
    CHECK(print.finished());
    boost::nowide::remove(output.string().c_str());
}

TEST_CASE("Print: prepared automatic nozzle mappings retain physical filament slots", "[Print][FilamentMap]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    // These counts must also be explicit when preset option metadata is not initialized.
    config.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(4, 0.4);
    config.option<ConfigOptionFloats>("filament_diameter")->values.assign(4, 1.75);
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#ff0000", "#00ff00", "#0000ff", "#ffffff"};
    config.option<ConfigOptionBool>("support_filament_nozzle_mapping")->value = true;
    config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmAutoForSaving;
    const std::vector<int> prepared_map = {2, 2, 4, 4};
    const std::vector<int> prepared_map_2 = {1, 1, 3, 3};
    config.option<ConfigOptionInts>("filament_map")->values = prepared_map;
    config.option<ConfigOptionInts>("filament_map_2")->values = prepared_map_2;
    config.option<ConfigOptionInts>("filament_volume_map")->values.assign(4, 0);

    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, {"#ff0000", "#00ff00", "#0000ff", "#ffffff"});
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Print print;
    Model model;
    Test::init_print({make_cube(2, 2, 0.6)}, print, model, config);
    model.objects.front()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(5));
    print.apply(model, config);

    REQUIRE(print.mixed_filament_manager().mixed_filaments().size() == 1);
    REQUIRE(print.mixed_filament_manager().expand_filament_usage({5}, 4).valid());

    // F5 is a recipe using F1/F2, not a fifth physical filament. Preserve the
    // prepared nozzle choices as well as the physical-only mapping length.
    REQUIRE(print.config().filament_map.values == prepared_map);
    REQUIRE(print.config().filament_map_2.values == prepared_map_2);
    REQUIRE(print.full_print_config().option<ConfigOptionInts>("filament_map")->values == prepared_map);
    CHECK(print.apply(model, config) == PrintBase::APPLY_STATUS_UNCHANGED);

    SECTION("Mixed filament slicing restores the prepared physical mapping") {
        REQUIRE_NOTHROW(print.process());
        REQUIRE_FALSE(print.objects().front()->layers().empty());
        CHECK(print.config().filament_map.values == prepared_map);
        CHECK(print.config().filament_map_2.values == prepared_map_2);
        CHECK(print.full_print_config().option<ConfigOptionInts>("filament_map")->values == prepared_map);
        CHECK(print.apply(model, config) == PrintBase::APPLY_STATUS_UNCHANGED);
    }

    SECTION("A real prepared mapping change is still applied") {
        config.option<ConfigOptionInts>("filament_map")->values = {4, 4, 2, 2};
        config.option<ConfigOptionInts>("filament_map_2")->values = {3, 3, 1, 1};
        CHECK(print.apply(model, config) != PrintBase::APPLY_STATUS_UNCHANGED);
        CHECK(print.config().filament_map.values == std::vector<int>{4, 4, 2, 2});
    }

    SECTION("An incomplete prepared mapping is rejected before slicing") {
        config.option<ConfigOptionInts>("filament_map")->values = {2, 2, 4};
        print.apply(model, config);
        REQUIRE_THROWS_WITH(print.process(),
            "Filament nozzle mapping count (3) does not match project filament count (4).");
    }

    SECTION("A virtual entry in the prepared mapping is rejected before slicing") {
        config.option<ConfigOptionInts>("filament_map")->values = {2, 2, 4, 4, 2};
        print.apply(model, config);
        REQUIRE_THROWS_WITH(print.process(),
            "Filament nozzle mapping count (5) does not match project filament count (4).");
    }

    SECTION("An unavailable mapped nozzle is rejected before slicing") {
        config.option<ConfigOptionInts>("filament_map")->values = {5, 2, 4, 4};
        REQUIRE_THROWS_WITH(print.apply(model, config),
            "Filament mapping references an unavailable physical nozzle.");
    }
}
