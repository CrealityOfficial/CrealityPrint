// Compile the public tool-order header first to catch include-order dependencies.
#include "libslic3r/GCode/ToolOrdering.hpp"
#include <catch2/catch.hpp>
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include <algorithm>

using namespace Slic3r;

TEST_CASE("Automatic no-tower packing exposes no additional support or motion options",
          "[Config][FlushReceiver][Automatic]")
{
    const auto& process_keys = Preset::print_options();
    const auto& printer_keys = Preset::printer_options();
    const DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const PrintConfig typed;
    const PrintObjectConfig object;
    for (const char* key : {"enable_support_flush_receivers", "enable_tree_support_flush_receivers",
                            "flush_receiver_toolchange_protocol"}) {
        INFO(key);
        CHECK(print_config_def.get(key) == nullptr);
        CHECK(std::find(process_keys.begin(), process_keys.end(), key) == process_keys.end());
        CHECK(std::find(printer_keys.begin(), printer_keys.end(), key) == printer_keys.end());
        CHECK_FALSE(config.has(key));
        CHECK(typed.option(key) == nullptr);
        CHECK(object.option(key) == nullptr);
    }
}

TEST_CASE("Retired receiver selections load without restoring policy or changing geometry",
          "[Config][FlushReceiver][Legacy][Automatic]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("sparse_infill_density", "27%");
    config.set_deserialize_strict("skin_infill_depth", "1.4");
    const DynamicPrintConfig baseline = config;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Disable);
    for (const char* value : {"0", "1"}) {
        config.set_deserialize("enable_support_flush_receivers", value, substitutions);
        config.set_deserialize("enable_tree_support_flush_receivers", value, substitutions);
    }
    for (const char* value : {"full_template", "optional_motion_v1"})
        config.set_deserialize("flush_receiver_toolchange_protocol", value, substitutions);
    // The common legacy loader records ignored keys for import reporting.
    // They must remain inert rather than creating hidden runtime options.
    CHECK(substitutions.unrecogized_keys.size() == 3);
    CHECK(substitutions.substitutions.empty());
    CHECK(config.diff(baseline).empty());
    CHECK_FALSE(config.has("enable_support_flush_receivers"));
    CHECK_FALSE(config.has("enable_tree_support_flush_receivers"));
    CHECK_FALSE(config.has("flush_receiver_toolchange_protocol"));
}

#include "libslic3r/Print.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"

TEST_CASE("No-tower toolchange cannot bypass the printer capability through legacy packing",
          "[FlushReceiver][MergeModeGate][SelectionGate]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    for (const auto& option : std::initializer_list<std::pair<const char*, const char*>>{
             {"single_extruder_multi_material", "1"}, {"multicolor_method", "1"},
             {"filament_diameter", "1.75,1.75"}, {"filament_map", "1,1"},
             {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"}, {"filament_type", "PLA;PLA"}})
        config.set_deserialize_strict(option.first, option.second);
    for (const auto* key : {"enable_prime_tower", "flush_into_solid_skeleton", "flush_into_objects",
                           "flush_into_infill", "flush_into_support", "flush_into_skeleton", "spiral_mode"})
        config.set_deserialize_strict(key, "0");
    config.set_deserialize_strict("timelapse_type", "-1");
    config.set_deserialize_strict("time_lapse_gcode", "");
    config.set_deserialize_strict("filament_soluble", "0,0");
    config.set_deserialize_strict("filament_is_support", "0,0");
    Model model;
    for (int tool : {1, 2}) {
        auto* object = model.add_object();
        object->add_volume(make_cube(5., 5., 5.))->config.set_key_value("extruder", new ConfigOptionInt(tool));
        object->add_instance()->set_offset(Vec3d(20. * tool, 20., 0.));
        object->ensure_on_bed();
    }
    Print print;
    for (bool enabled : {false, true, false}) {
        config.set_key_value("prime_tower_toolchange_at_start", new ConfigOptionBool(enabled));
        print.apply(model, config);
        REQUIRE(print.used_physical_extruders().size() == 2);
        CHECK(automatic_no_wipe_tower_mode_enabled(print) == enabled);
        CHECK(no_wipe_tower_no_purge_mode_enabled(print) == enabled);
    }
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("enable_prime_tower", "1");
    print.apply(model, config);
    CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(print));
    CHECK_FALSE(no_wipe_tower_no_purge_mode_enabled(print));

    SECTION("Saved permissions cannot enable a disabled printer") {
        config.set_deserialize_strict("enable_prime_tower", "0");
        config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
        config.set_deserialize_strict("filament_minimal_purge_on_wipe_tower", "0,0");
        for (const char* key : {"flush_into_infill", "flush_into_support", "flush_into_skeleton",
                                "flush_into_solid_skeleton"}) {
            DYNAMIC_SECTION(key) {
                auto legacy = config;
                legacy.set_deserialize_strict(key, "1");
                print.apply(model, legacy);
                CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(print));
                CHECK_FALSE(no_wipe_tower_no_purge_mode_enabled(print));
                CHECK_FALSE(print.has_prime_volume_solid_skeleton());
            }
        }
    }

    SECTION("With-tower skeleton packing retains the supported printer boundary") {
        config.set_deserialize_strict("flush_into_skeleton", "1");
        for (const char* printer : {"Creality K2", "SPARKX i8", "SPARKX i7"}) {
            config.set_deserialize_strict("printer_model", printer);
            // Changing just the model name does not load the printer's capability.
            config.set_deserialize_strict("prime_tower_toolchange_at_start", std::string(printer) == "Creality K2" ? "0" : "1");
            print.apply(model, config);
            CHECK_FALSE(print.should_collect_support_receiver_metadata());
            CHECK(flush_into_skeleton_packing_mode_enabled(print) == (std::string(printer) == "Creality K2"));
            auto conflict = config;
            conflict.set_deserialize_strict("flush_into_infill", "1");
            print.apply(model, conflict);
            CHECK((print.validate().opt_key == "flush_into_skeleton") == (std::string(printer) == "Creality K2"));
        }
    }

    SECTION("The retired solid-skeleton flag cannot select a separate no-tower path") {
        config.set_deserialize_strict("enable_prime_tower", "0");
        config.set_deserialize_strict("flush_into_solid_skeleton", "1");
        config.set_deserialize_strict("filament_minimal_purge_on_wipe_tower", "0,0");
        print.apply(model, config);
        CHECK(automatic_no_wipe_tower_mode_enabled(print));
        CHECK_FALSE(print.has_prime_volume_solid_skeleton());
        for (const auto* object : print.objects()) {
            const auto selection = no_tower_receiver_selection(print.config(), object->config());
            CHECK_FALSE(selection.support);
            CHECK_FALSE(selection.model_enabled());
        }
    }

    SECTION("Unsupported no-tower timing cannot revive the legacy path") {
        config.set_deserialize_strict("enable_prime_tower", "0");
        config.set_deserialize_strict("timelapse_type", "0");
        print.apply(model, config);
        CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(print));
        CHECK_FALSE(no_wipe_tower_no_purge_mode_enabled(print));
    }
}

TEST_CASE("No-tower source selection uses effective object permissions and the printer capability",
          "[FlushReceiver][SelectionPolicy]")
{
    struct Mode { bool tower; bool in_plate; bool capable; };
    const Mode modes[] = {{false, false, false}, {false, true, true},
                          {true, false, false}, {true, true, false}};
    using ModelReceiver = NoTowerModelReceiver;
    struct Selection {
        bool infill; bool support; bool skeleton;
        ModelReceiver expected_model; bool expected_support;
    };
    const Selection selections[] = {
        {false, false, false, ModelReceiver::None, false},
        {false, true,  false, ModelReceiver::None, true},
        {true,  false, false, ModelReceiver::None, false},
        {true,  true,  false, ModelReceiver::None, true},
        {false, false, true,  ModelReceiver::Skeleton, false},
        {false, true,  true,  ModelReceiver::Skeleton, true},
        {true,  false, true,  ModelReceiver::Skeleton, false},
        {true,  true,  true,  ModelReceiver::Skeleton, true}
    };
    for (const Mode mode : modes) {
        CAPTURE(mode.tower, mode.in_plate);
        CHECK(no_tower_flush_capability(mode.tower, mode.in_plate) == mode.capable);
        PrintConfig config;
        config.enable_prime_tower.value = mode.tower;
        config.prime_tower_toolchange_at_start.value = mode.in_plate;
        for (const Selection selection : selections) {
            CAPTURE(selection.infill, selection.support, selection.skeleton);
            PrintObjectConfig object;
            object.flush_into_infill.value = selection.infill;
            object.flush_into_support.value = selection.support;
            object.flush_into_skeleton.value = selection.skeleton;
            const auto actual = no_tower_receiver_selection(config, object);
            CHECK(actual.model == (mode.capable ? selection.expected_model : ModelReceiver::None));
            CHECK(actual.support == (mode.capable && selection.expected_support));
        }
    }
}

TEST_CASE("Effective infill and skeleton conflicts are rejected only with a supported tower",
          "[FlushReceiver][FlushOptionConflict]")
{
    auto config = DynamicPrintConfig::full_print_config();
    const bool tower = GENERATE(false, true);
    const bool in_plate = GENERATE(false, true);
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(tower));
    config.set_key_value("prime_tower_toolchange_at_start", new ConfigOptionBool(in_plate));
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("printer_model", "Creality K2");
    Model model;
    auto* object = model.add_object();
    object->add_volume(make_cube(5., 5., 5.));
    object->add_instance();
    object->config.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    Print print;
    print.apply(model, config);
    const auto error = print.validate();
    // apply() can disable an unused tower in this single-filament fixture.
    CHECK((error.opt_key == "flush_into_skeleton") ==
          print.config().enable_prime_tower.value);
}


TEST_CASE("No-tower receiver authorization ignores stale ordinary infill in every selection",
          "[FlushReceiver][SkeletonOnly]")
{
    const bool in_plate = GENERATE(false, true);
    const bool skeleton = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    PrintConfig config;
    config.enable_prime_tower.value = false;
    config.prime_tower_toolchange_at_start.value = in_plate;
    PrintObjectConfig object;
    object.flush_into_infill.value = true;
    object.flush_into_skeleton.value = skeleton;
    object.flush_into_support.value = support;
    const auto actual = no_tower_receiver_selection(config, object);
    CHECK(actual.model_enabled() == (in_plate && skeleton));
    CHECK(actual.support == (in_plate && support));
    if (in_plate && skeleton)
        CHECK(actual.model == NoTowerModelReceiver::Skeleton);
}
