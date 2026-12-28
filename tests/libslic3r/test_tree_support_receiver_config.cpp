#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <initializer_list>
#include <utility>
#include <string>
#include <sstream>
#include <exception>

using namespace Slic3r;

namespace {
struct AutomaticPolicyFixture {
    Model model;
    Print print;
    DynamicPrintConfig config;

    AutomaticPolicyFixture() : config(DynamicPrintConfig::full_print_config())
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        config.set_num_filaments(2);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
        const std::initializer_list<std::pair<const char*, const char*>> values = {
            {"enable_prime_tower", "0"}, {"flush_into_solid_skeleton", "0"},
            {"single_extruder_multi_material", "1"}, {"nozzle_diameter", "0.4"},
            // Keep the same explicit physical-material arrays as the verified
            // integration fixture, rather than relying on unrelated defaults.
            {"filament_diameter", "1.75,1.75"},
            {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
            {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
            {"filament_flow_ratio", "1,1"}, {"nozzle_temperature", "210,210"},
            {"nozzle_temperature_initial_layer", "210,210"}, {"print_flow_ratio", "1"},
            {"printer_model", "AutomaticPolicyTest"}, {"gcode_flavor", "marlin2"},
            {"print_sequence", "by layer"}, {"spiral_mode", "0"}, {"timelapse_type", "-1"},
            {"time_lapse_gcode", ""}, {"enable_support", "1"}, {"support_type", "tree(auto)"},
            {"support_style", "tree_hybrid"}, {"independent_support_layer_height", "0"},
            {"support_filament", "0"}, {"support_interface_filament", "0"},
            {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "2"},
            {"sparse_infill_density", "0%"},
            {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
            {"flush_into_objects", "0"}, {"flush_into_infill", "0"},
            {"flush_into_support", "0"}, {"flush_into_skeleton", "0"},
            {"brim_type", "no_brim"}, {"skirt_loops", "0"}, {"exclude_object", "0"},
            {"flush_volumes_matrix", "0,80,80,0"}
        };
        for (const auto& value : values) {
            REQUIRE(print_config_def.get(value.first) != nullptr);
            config.set_deserialize_strict(value.first, value.second);
        }
        REQUIRE(config.option<ConfigOptionFloats>("filament_diameter")->values.size() == 2);
        REQUIRE(config.option<ConfigOptionInts>("filament_map")->values.size() == 2);
        REQUIRE(config.option<ConfigOptionInts>("filament_map_2")->values.size() == 2);
        for (int material = 1; material <= 2; ++material) {
            ModelObject* object = model.add_object();
            object->add_volume(make_cube(2., 2., 1.))->config.set_key_value("extruder", new ConfigOptionInt(material));
            object->add_instance()->set_offset(Vec3d(material * 30., 30., 0.));
            object->ensure_on_bed();
        }
        print.set_status_silent();
        try {
            print.apply(model, config);
        } catch (const std::exception& error) {
            std::ostringstream details;
            details << "input diameter=" << config.opt_serialize("filament_diameter")
                    << " colour=" << config.opt_serialize("filament_colour")
                    << " map=" << config.opt_serialize("filament_map")
                    << " map2=" << config.opt_serialize("filament_map_2")
                    << " runtime diameter=" << print.config().filament_diameter.size()
                    << " colour=" << print.config().filament_colour.size() << " logical_used=";
            for (const auto tool : print.object_used_extruders()) details << tool << ',';
            for (const auto* object : print.objects())
                for (const auto& region : object->all_regions())
                    details << " region(wall,sparse,solid)=" << region.get().config().wall_filament.value << ','
                            << region.get().config().sparse_infill_filament.value << ',' << region.get().config().solid_infill_filament.value;
            INFO(details.str());
            FAIL(error.what());
        }
        print.process();
        REQUIRE(print.used_physical_extruders().size() == 2);
        REQUIRE(automatic_no_wipe_tower_mode_enabled(print));
    }
};
}

TEST_CASE("Automatic tree reuse has no separate master or tree permission option", "[Config][TreeFlushReceiver]")
{
    const auto& keys = Preset::print_options();
    for (const char* removed : {"enable_support_flush_receivers", "enable_tree_support_flush_receivers"}) {
        CHECK(print_config_def.get(removed) == nullptr);
        CHECK(std::find(keys.begin(), keys.end(), removed) == keys.end());
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        CHECK_FALSE(config.has(removed));
    }
}

TEST_CASE("Legacy object flushing checkboxes do not select the automatic no-tower policy", "[Config][TreeFlushReceiver][Automatic]")
{
    const char* permission = GENERATE("flush_into_objects", "flush_into_infill", "flush_into_support", "flush_into_skeleton");
    INFO("legacy checkbox " << permission);
    AutomaticPolicyFixture fixture;
    for (ModelObject* object : fixture.model.objects)
        object->config.set_key_value(permission, new ConfigOptionBool(true));
    fixture.print.apply(fixture.model, fixture.config);
    CHECK(automatic_no_wipe_tower_mode_enabled(fixture.print));
    CHECK(no_wipe_tower_no_purge_mode_enabled(fixture.print));
    for (ModelObject* object : fixture.model.objects)
        object->config.set_key_value(permission, new ConfigOptionBool(false));
    fixture.print.apply(fixture.model, fixture.config);
    CHECK(automatic_no_wipe_tower_mode_enabled(fixture.print));
}

TEST_CASE("Automatic no-tower policy keeps its original basic job boundaries", "[Config][TreeFlushReceiver][Automatic]")
{
    const int boundary = GENERATE(0, 1, 2, 3, 4, 5, 6);
    INFO("automatic basic boundary " << boundary);
    AutomaticPolicyFixture fixture;
    // This inspects entrance selection after native apply. Unsupported modes do
    // not need to be sliced or exported just to prove they select another policy.
    if (boundary == 0) fixture.config.set_deserialize_strict("enable_prime_tower", "1");
    if (boundary == 1) fixture.config.set_deserialize_strict("flush_into_solid_skeleton", "1");
    if (boundary == 2) fixture.config.set_deserialize_strict("print_sequence", "by object");
    if (boundary == 3) fixture.config.set_deserialize_strict("spiral_mode", "1");
    if (boundary == 4) fixture.config.set_deserialize_strict("filament_soluble", "1,0");
    if (boundary == 5) {
        fixture.config.set_deserialize_strict("timelapse_type", "0");
        fixture.config.set_deserialize_strict("time_lapse_gcode", "G4 P0\n");
    }
    if (boundary == 6)
        fixture.model.objects.back()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    fixture.print.apply(fixture.model, fixture.config);
    // The retired hidden option no longer chooses a separate policy.
    CHECK(automatic_no_wipe_tower_mode_enabled(fixture.print) == (boundary == 1));
    CHECK(no_wipe_tower_no_purge_mode_enabled(fixture.print) == (boundary == 1));
}

TEST_CASE("Support permission changes retain native support and invalidate shared infill", "[Config][TreeFlushReceiver][Invalidation]")
{
    AutomaticPolicyFixture fixture;
    const PrintObject* object = fixture.print.get_object(std::size_t(0));
    REQUIRE(object->is_step_done(posSupportMaterial));
    REQUIRE(object->is_step_done(posSimplifySupportPath));
    REQUIRE(object->is_step_done(posPerimeters));
    REQUIRE(object->is_step_done(posInfill));
    for (bool permission : {true, false}) {
        fixture.model.objects.front()->config.set_key_value("flush_into_support", new ConfigOptionBool(permission));
        fixture.print.apply(fixture.model, fixture.config);
        REQUIRE(fixture.print.get_object(std::size_t(0)) == object);
        CHECK(object->is_step_done(posSupportMaterial));
        CHECK(object->is_step_done(posSimplifySupportPath));
        CHECK(object->is_step_done(posPerimeters));
        CHECK_FALSE(object->is_step_done(posInfill));
        CHECK(automatic_no_wipe_tower_mode_enabled(fixture.print));
    }
}
