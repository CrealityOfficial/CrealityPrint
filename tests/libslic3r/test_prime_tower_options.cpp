#include <catch2/catch.hpp>
#include "libslic3r/FDM/WipeTowerPolicy.hpp"
#include "slic3r/GUI/NoTowerOptions.hpp"
#include "slic3r/GUI/PrimeTowerOptions.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/Utils.hpp"
// Only the opt-in project fixture requires a test runner linked to libslic3r_gui.
#ifdef SLIC3R_TEST_WITH_GUI
#include "slic3r/GUI/PartPlate.hpp"
#endif
#include "libslic3r/Print.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Fill/Tower/FillLayerFilamentWipePacking.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

static DynamicPrintConfig no_tower_config()
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    config.set_key_value("flush_into_solid_skeleton", new ConfigOptionBool(false));
    config.set_key_value("time_lapse_gcode", new ConfigOptionString(""));
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    config.set_key_value("filament_soluble", new ConfigOptionBools{false, false});
    config.set_key_value("filament_is_support", new ConfigOptionBools{false, false});
    return config;
}

TEST_CASE("Multi-diameter mode disables tower gaps independently of the plate", "[PrimeTower][19368]")
{
    using namespace Slic3r::WipeTowerPolicy;
    for (auto route : {Route::Inactive, Route::Pending, Route::NoTower, Route::Native, Route::Mixed}) {
        for (bool is_k3 : {false, true})
            CHECK(field_state({route}, "prime_tower_skip_points", false, is_k3, true) == FieldState::Unsupported);
        CHECK(available(field_state({route}, "prime_tower_enable_framework", false, true, true)) == (route != Route::Mixed));
    }
    CHECK(available(field_state({}, "prime_tower_skip_points", false, true, false)));
}

TEST_CASE("Machine-linked no-tower options are visible only for capable machines with the tower disabled", "[PrimeTower][18489]")
{
    REQUIRE(show_machine_linked_no_tower_options(false, true));
    REQUIRE_FALSE(show_machine_linked_no_tower_options(false, false));
    REQUIRE_FALSE(show_machine_linked_no_tower_options(true, true));
    REQUIRE_FALSE(show_machine_linked_no_tower_options(true, false));
}

TEST_CASE("Explicitly disabling the tower applies defaults while editing presets", "[PrimeTower]")
{
    auto config = no_tower_config();
    const bool flush_support = GENERATE(false, true);
    config.set_key_value("flush_into_support", new ConfigOptionBool(flush_support));
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    // These are editing contexts, not prerequisites for entering a slicing mode.
    SECTION("default preset before adding models") {}
    SECTION("one material") {
        config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75});
    }
    SECTION("printer contains timelapse gcode") {
        config.set_key_value("time_lapse_gcode", new ConfigOptionString("M400"));
    }
    SECTION("switching away from solid skeleton flushing") {
        config.set_key_value("flush_into_solid_skeleton", new ConfigOptionBool(true));
    }
    REQUIRE(apply_prime_tower_user_change(config, false, true));
    REQUIRE_FALSE(config.opt_bool("enable_prime_tower"));
    REQUIRE(config.opt_float("sparse_infill_density") == 10);
    REQUIRE(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    // Support flushing is independent of the linked no-tower options.
    REQUIRE(config.opt_bool("flush_into_support") == flush_support);
    REQUIRE_FALSE(config.opt_bool("flush_into_solid_skeleton"));
}

TEST_CASE("Disabling the tower preserves process settings when the machine capability is off", "[PrimeTower][18254]")
{
    auto config = no_tower_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    config.set_key_value("sparse_infill_density", new ConfigOptionPercent(35));
    config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipGyroid));
    config.set_key_value("flush_into_support", new ConfigOptionBool(true));
    const auto before = config;

    REQUIRE(apply_prime_tower_user_change(config, false, false));
    REQUIRE_FALSE(config.opt_bool("enable_prime_tower"));
    REQUIRE(config.opt_float("sparse_infill_density") == 35);
    REQUIRE(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipGyroid);
    REQUIRE(config.opt_bool("flush_into_support"));

    auto expected = before;
    expected.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    REQUIRE(config.diff(expected).empty());
}

TEST_CASE("Smooth timelapse tower toggles clear ordinary infill and preserve custom geometry", "[PrimeTower][timelapse]")
{
    auto config = no_tower_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth));
    config.set_key_value("sparse_infill_density", new ConfigOptionPercent(35));
    config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipGyroid));
    config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
    config.set_key_value("flush_into_objects", new ConfigOptionBool(true));
    config.set_key_value("flush_into_support", new ConfigOptionBool(true));
    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(true));
    const auto before = config;
    auto expected = before;
    expected.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    expected.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    REQUIRE(apply_prime_tower_user_change(config, false, true));
    REQUIRE(config.diff(expected).empty());
    LinkedOptionBackup backup;
    backup.capture(before, config);
    config.set_key_value("flush_into_support", new ConfigOptionBool(false));
    REQUIRE(apply_prime_tower_user_change(config, true, true));
    backup.restore(config);
    expected = before;
    expected.set_key_value("flush_into_support", new ConfigOptionBool(false));
    REQUIRE(config.diff(expected).empty());
}

TEST_CASE("Smooth timelapse linked defaults clear ordinary infill but retain object and support choices", "[PrimeTower][timelapse]")
{
    auto config = no_tower_config();
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth));
    const bool flush = GENERATE(false, true);
    config.set_key_value("flush_into_infill", new ConfigOptionBool(flush));
    config.set_key_value("flush_into_objects", new ConfigOptionBool(flush));
    config.set_key_value("flush_into_support", new ConfigOptionBool(flush));
    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(true));
    apply_no_wipe_tower_no_purge_linked_options(config);
    REQUIRE_FALSE(config.opt_bool("flush_into_infill"));
    REQUIRE(config.opt_bool("flush_into_objects") == flush);
    REQUIRE(config.opt_bool("flush_into_support") == flush);
    REQUIRE(config.opt_bool("purge_in_prime_tower"));
}

TEST_CASE("An unchanged tower value does not apply edit defaults", "[PrimeTower]")
{
    auto config = no_tower_config();
    const bool enabled = GENERATE(false, true);
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(enabled));
    const auto original = config;
    REQUIRE_FALSE(apply_prime_tower_user_change(config, enabled, true));
    REQUIRE(config.diff(original).empty());
}

TEST_CASE("Enabling the tower preserves settings when there is no session backup", "[PrimeTower]")
{
    auto config = no_tower_config();
    auto expected = config;
    expected.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    REQUIRE(apply_prime_tower_user_change(config, true, true));
    REQUIRE(config.diff(expected).empty());
}

TEST_CASE("Re-enabling linked no-tower editing restores only linked process options", "[PrimeTower]")
{
    auto config = no_tower_config();
    config.set_key_value("sparse_infill_density", new ConfigOptionPercent(35));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.12));
    config.set_key_value("filter_out_gap_fill", new ConfigOptionFloat(0.25));
    auto system_process = config;
    system_process.set_key_value("sparse_infill_density", new ConfigOptionPercent(10));
    system_process.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    system_process.set_key_value("filter_out_gap_fill", new ConfigOptionFloat(0));
    bool linked = true;
    bool preserves_edits = false;
    SECTION("ordinary linked mode restores only linked values") {}
    SECTION("machine capability off preserves edits") {
        linked = false;
        preserves_edits = true;
    }
    SECTION("smooth timelapse preserves edits") {
        config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth));
        preserves_edits = true;
    }
    auto expected = config;
    if (!preserves_edits)
        expected.set_key_value("sparse_infill_density", new ConfigOptionPercent(10));
    expected.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    REQUIRE(apply_prime_tower_user_change(config, true, linked, &system_process));
    CHECK(config.opt_float("sparse_infill_density") == (preserves_edits ? 35 : 10));
    CHECK(config.opt_float("layer_height") == 0.12);
    CHECK(config.opt_float("filter_out_gap_fill") == 0.25);
    REQUIRE(config.diff(expected).empty());
}

TEST_CASE("Switching back restores unsaved values without overwriting later edits", "[PrimeTower]")
{
    auto before = no_tower_config();
    before.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    before.set_key_value("sparse_infill_density", new ConfigOptionPercent(35));
    before.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipGyroid));
    before.set_key_value("infill_wall_overlap", new ConfigOptionPercent(23));
    auto active = before;
    REQUIRE(apply_prime_tower_user_change(active, false, true));
    LinkedOptionBackup backup;
    backup.capture(before, active);

    SECTION("unmodified linked values return to their previous values") {
        REQUIRE(active.opt_float("sparse_infill_density") == 10);
        REQUIRE(active.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
        REQUIRE(active.opt_bool("flush_into_support") == before.opt_bool("flush_into_support"));
        REQUIRE(apply_prime_tower_user_change(active, true, true));
        backup.restore(active);
        REQUIRE(active.diff(before).empty());
    }
    SECTION("later edits survive") {
        active.set_key_value("infill_wall_overlap", new ConfigOptionPercent(31));
        active.set_key_value("layer_height", new ConfigOptionFloat(0.12));
        backup.restore(active);
        REQUIRE(active.opt_float("sparse_infill_density") == 35);
        REQUIRE(active.opt_enum<InfillPattern>("sparse_infill_pattern") == ipGyroid);
        REQUIRE(active.opt_float("infill_wall_overlap") == 31);
        REQUIRE(active.opt_float("layer_height") == 0.12);
    }
    SECTION("loading another preset invalidates the session backup") {
        backup.clear();
        const auto loaded = active;
        backup.restore(active);
        REQUIRE(active.diff(loaded).empty());
    }
    SECTION("restoring consumes the backup") {
        backup.restore(active);
        apply_no_wipe_tower_no_purge_linked_options(active);
        const auto changed = active;
        backup.restore(active);
        REQUIRE(active.diff(changed).empty());
    }
}

TEST_CASE("Toggling the tower preserves the purge-in-tower preference", "[PrimeTower][18311]")
{
    auto config = DynamicPrintConfig::full_print_config();
    const bool purge_in_tower = GENERATE(false, true);
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(purge_in_tower));
    const auto before = config;
    REQUIRE(apply_prime_tower_user_change(config, false, true));
    REQUIRE(config.opt_bool("purge_in_prime_tower") == purge_in_tower);
    LinkedOptionBackup backup;
    backup.capture(before, config);
    SECTION("re-enabling retains the original preference") {
        REQUIRE(apply_prime_tower_user_change(config, true, true));
        backup.restore(config);
        REQUIRE(config.opt_bool("purge_in_prime_tower") == purge_in_tower);
    }
    SECTION("an edit while the tower is disabled survives re-enabling") {
        config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(!purge_in_tower));
        REQUIRE(apply_prime_tower_user_change(config, true, true));
        backup.restore(config);
        REQUIRE(config.opt_bool("purge_in_prime_tower") == !purge_in_tower);
    }
}

TEST_CASE("A disabled tower cannot consume pending skeleton flush transitions", "[PrimeTower][18311]")
{
    const bool tower_enabled = GENERATE(false, true);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(tower_enabled));
    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(false));
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{0., 100., 120., 0.});
    config.set_key_value("flush_multiplier", new ConfigOptionFloat(1.));
    config.set_key_value("prime_volume", new ConfigOptionFloat(10.));
    config.set_key_value("filament_minimal_purge_on_wipe_tower", new ConfigOptionFloats{0., 0.});
    Print print;
    Model model;
    print.apply(model, config);
    ToolOrdering ordering;
    // No available skeleton capacity: both transitions must be retained for external flushing.
    ordering.layer_tools().emplace_back(0.4);
    ordering.layer_tools().back().extruders = {0, 1};
    ordering.layer_tools().emplace_back(0.6);
    ordering.layer_tools().back().extruders = {0};
    const auto baseline = FillTower::plan_layer_filament_wipe_packing(print, ordering, {}, true, false);
    REQUIRE(baseline.external_flush_transitions.size() == 2);

    config.set_key_value("purge_in_prime_tower", new ConfigOptionBool(true));
    print.apply(model, config);
    const auto enabled = FillTower::plan_layer_filament_wipe_packing(print, ordering, {}, true, false);
    REQUIRE(print.config().purge_in_prime_tower.value);
    if (tower_enabled)
        REQUIRE(enabled.external_flush_transitions.empty());
    else
        REQUIRE(enabled.external_flush_transitions == baseline.external_flush_transitions);
}

TEST_CASE("Only switching off a linked multicolor tower initializes object exclusion", "[PrimeTower][ObjectExclusion][18853]")
{
    const auto count = GENERATE(size_t(1), size_t(2), size_t(4));
    const bool linked = GENERATE(false, true);
    auto config = no_tower_config();
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("exclude_object", "1");
    REQUIRE(apply_prime_tower_user_change(config, false, linked, nullptr, count));
    CHECK(config.opt_bool("exclude_object") == !(linked && count > 1));

    config.set_deserialize_strict("exclude_object", "1");
    REQUIRE_FALSE(apply_prime_tower_user_change(config, false, linked, nullptr, count));
    CHECK(config.opt_bool("exclude_object"));
    CHECK_FALSE(no_tower_flush_suspended(config, linked, 1));
    CHECK(no_tower_flush_suspended(config, linked, 4) == linked);
}

TEST_CASE("Restored object exclusion suspends no-tower receivers without losing choices", "[PrimeTower][ObjectExclusion][18853]")
{
    auto config = no_tower_config();
    const bool support = GENERATE(false, true);
    const bool skeleton = GENERATE(false, true);
    const auto timelapse = GENERATE(tlClose, tlTraditional, tlSmooth);
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(timelapse));
    config.set_key_value("flush_into_objects", new ConfigOptionBool(false));
    config.set_key_value("flush_into_support", new ConfigOptionBool(support));
    config.set_key_value("flush_into_skeleton", new ConfigOptionBool(skeleton));
    config.set_deserialize_strict("exclude_object", "1");

    CHECK(no_tower_exclusion_conflict(config, true, 4) == (support || skeleton));
    CHECK_FALSE(no_tower_exclusion_conflict(config, true, 1));
    CHECK_FALSE(no_tower_exclusion_conflict(config, false, 4));
    for (int i = 0; i < 2; ++i) {
        normalize_flush_options(config, {true, false});
        REQUIRE(config.opt_bool("exclude_object"));
        const auto fields = flush_option_availability(config, true, 4);
        CHECK_FALSE(fields.support);
        CHECK_FALSE(fields.skeleton);
    }
    config.set_deserialize_strict("exclude_object", "0");
    normalize_flush_options(config, {true, false});
    const auto fields = flush_option_availability(config, true, 4);
    CHECK(fields.support);
    CHECK(fields.skeleton);
    CHECK(config.opt_bool("flush_into_support") == support);
    CHECK(config.opt_bool("flush_into_skeleton") == skeleton);
}

TEST_CASE("Only the no-tower camera path conflicts with a standalone flush object", "[PrimeTower][ObjectExclusion][18853]")
{
    auto config = no_tower_config();
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_objects", "1");
    config.set_deserialize_strict("exclude_object", "0");
    const auto mode = GENERATE(tlClose, tlTraditional, tlSmooth);
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(mode));
    CHECK(no_tower_exclusion_conflict(config, true, 2) == (mode == tlSmooth));

    config.set_deserialize_strict("exclude_object", "1");
    CHECK_FALSE(flush_option_availability(config, true, 2).objects);
    CHECK(config.opt_bool("flush_into_objects"));
    config.set_deserialize_strict("enable_prime_tower", "1");
    CHECK_FALSE(no_tower_exclusion_conflict(config, true, 2));
    CHECK_FALSE(no_tower_flush_suspended(config, true, 2));
    CHECK(flush_option_availability(config, true, 2).objects);
}

TEST_CASE("Re-enabling the tower restores object exclusion from the system process", "[PrimeTower][ObjectExclusionRestore]")
{
    const bool system_exclusion = GENERATE(false, true);
    const bool flush_support = GENERATE(false, true);
    auto system = DynamicPrintConfig::full_print_config();
    system.set_key_value("exclude_object", new ConfigOptionBool(system_exclusion));

    auto config = no_tower_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    config.set_key_value("exclude_object", new ConfigOptionBool(true));
    config.set_key_value("flush_into_support", new ConfigOptionBool(flush_support));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.12));

    REQUIRE(apply_prime_tower_user_change(config, false, true, &system, 2));
    REQUIRE_FALSE(config.opt_bool("exclude_object"));

    REQUIRE(apply_prime_tower_user_change(config, true, true, &system));
    REQUIRE(config.opt_bool("enable_prime_tower"));
    CHECK(config.opt_bool("exclude_object") == system_exclusion);
    CHECK(config.opt_bool("flush_into_support") == flush_support);
    CHECK(config.opt_float("layer_height") == Approx(0.12));
}

TEST_CASE("Unlinked tower edits preserve the chosen object exclusion setting", "[PrimeTower][ObjectExclusionRestore]")
{
    const bool exclusion = GENERATE(false, true);
    auto config = no_tower_config();
    config.set_key_value("exclude_object", new ConfigOptionBool(exclusion));
    auto system = config;
    system.set_key_value("exclude_object", new ConfigOptionBool(!exclusion));

    REQUIRE(apply_prime_tower_user_change(config, true, false, &system));
    CHECK(config.opt_bool("exclude_object") == exclusion);
}

TEST_CASE("Skeleton toggles preserve the chosen object exclusion setting", "[PrimeTower][ObjectExclusionRestore]")
{
    auto system = DynamicPrintConfig::full_print_config();
    system.set_key_value("exclude_object", new ConfigOptionBool(true));
    auto config = no_tower_config();
    const bool exclusion = GENERATE(false, true);
    config.set_key_value("exclude_object", new ConfigOptionBool(exclusion));

    apply_no_tower_model_user_change(config, config, "flush_into_skeleton", true, system);
    CHECK(config.opt_bool("exclude_object") == exclusion);
    apply_no_tower_model_user_change(config, config, "flush_into_skeleton", false, system);
    CHECK(config.opt_bool("exclude_object") == exclusion);
}

TEST_CASE("Object exclusion linkage does not add options to incomplete configs", "[PrimeTower][ObjectExclusion]")
{
    DynamicPrintConfig config;
    SECTION("no options") {}
    SECTION("tower option only") { config.set_deserialize_strict("enable_prime_tower", "0"); }
    SECTION("exclusion option only") { config.set_deserialize_strict("exclude_object", "1"); }
    const auto before = config;
    REQUIRE_FALSE(apply_prime_tower_user_change(config, false, true, nullptr, 2));
    REQUIRE(config.diff(before).empty());
}

TEST_CASE("No-tower option updates preserve manual independent support heights", "[PrimeTower][SupportLayerHeight][18850]")
{
    const bool independent = GENERATE(false, true);
    const bool flush_support = GENERATE(false, true);
    auto config = no_tower_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("enable_support", "1");
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlClose));
    config.set_key_value("flush_into_support", new ConfigOptionBool(flush_support));
    config.set_key_value("independent_support_layer_height", new ConfigOptionBool(independent));
    const auto system = DynamicPrintConfig::full_print_config();
    const auto normalize = [&] {
        normalize_flush_options(config, {true, false});
        const auto filament_count = config.option<ConfigOptionFloats>("filament_diameter")->size();
        config.normalize_fdm(static_cast<int>(filament_count));
        config.normalize_fdm_2(2, static_cast<int>(filament_count));
    };

    REQUIRE(apply_prime_tower_user_change(config, false, true, &system));
    normalize_flush_options(config, {true, true});
    normalize();
    CHECK_FALSE(config.opt_bool("independent_support_layer_height"));

    config.set_key_value("independent_support_layer_height", new ConfigOptionBool(independent));
    normalize();
    CHECK(config.opt_bool("independent_support_layer_height") == independent);

    config.set_key_value("flush_into_support", new ConfigOptionBool(!flush_support));
    normalize();
    CHECK(config.opt_bool("independent_support_layer_height") == independent);

    config.set_key_value("independent_support_layer_height", new ConfigOptionBool(!independent));
    normalize();
    CHECK(config.opt_bool("independent_support_layer_height") == !independent);

    config.set_num_filaments(3);
    normalize();
    CHECK(config.opt_bool("independent_support_layer_height") == !independent);
    for (const bool skeleton : {true, false}) {
        apply_no_tower_model_user_change(config, config, "flush_into_skeleton", skeleton, system);
        normalize();
        CHECK(config.opt_bool("independent_support_layer_height") == !independent);
    }
}

TEST_CASE("Only entering a capable no-tower mode initializes support height", "[PrimeTower][SupportLayerHeight][18850]")
{
    auto config = no_tower_config();
    config.set_deserialize_strict("independent_support_layer_height", "1");
    const auto system = DynamicPrintConfig::full_print_config();
    SECTION("switching from an incapable printer initializes once") {
        adapt_flush_options_to_printer(config, false, {true, false}, system);
        CHECK_FALSE(config.opt_bool("independent_support_layer_height"));
        config.set_deserialize_strict("independent_support_layer_height", "1");
        adapt_flush_options_to_printer(config, true, {true, false}, system);
        CHECK(config.opt_bool("independent_support_layer_height"));
    }
    SECTION("reopening an existing capable project preserves the saved choice") {
        adapt_flush_options_to_printer(config, true, {true, false}, system);
        CHECK(config.opt_bool("independent_support_layer_height"));
    }
    SECTION("an incapable printer preserves the saved choice") {
        normalize_flush_options(config, {false, true});
        CHECK(config.opt_bool("independent_support_layer_height"));
    }
}

TEST_CASE("Leaving automatic no-tower mode restores the system support height", "[PrimeTower][SupportLayerHeight][18850]")
{
    const bool system_independent = GENERATE(false, true);
    const bool manual_independent = GENERATE(false, true);
    auto system = DynamicPrintConfig::full_print_config();
    system.set_key_value("independent_support_layer_height", new ConfigOptionBool(system_independent));
    auto config = no_tower_config();
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("enable_support", "1");
    config.set_deserialize_strict("flush_into_support", "1");
    config.set_key_value("independent_support_layer_height", new ConfigOptionBool(system_independent));

    for (int cycle = 0; cycle != 2; ++cycle) {
        REQUIRE(apply_prime_tower_user_change(config, false, true, &system));
        normalize_flush_options(config, {true, true});
        CHECK_FALSE(config.opt_bool("independent_support_layer_height"));
        config.set_key_value("independent_support_layer_height", new ConfigOptionBool(manual_independent));
        normalize_flush_options(config, {true, false});
        CHECK(config.opt_bool("independent_support_layer_height") == manual_independent);

        REQUIRE(apply_prime_tower_user_change(config, true, true, &system));
        normalize_flush_options(config, {true, false});
        CHECK(config.opt_bool("independent_support_layer_height") == system_independent);
        CHECK(config.opt_bool("flush_into_support"));
        auto effective = config;
        effective.normalize_fdm_2(2, 2);
        CHECK_FALSE(effective.opt_bool("independent_support_layer_height"));
        CHECK(config.opt_bool("independent_support_layer_height") == system_independent);
    }
}

TEST_CASE("An enabled tower still disables independent support heights", "[PrimeTower][SupportLayerHeight][18850]")
{
    auto config = no_tower_config();
    config.set_deserialize_strict("independent_support_layer_height", "1");
    const auto system = DynamicPrintConfig::full_print_config();
    REQUIRE(apply_prime_tower_user_change(config, true, true, &system));
    SECTION("preset normalization") { config.normalize_fdm(2); }
    SECTION("print normalization") { config.normalize_fdm_2(2, 2); }
    CHECK(config.opt_bool("enable_prime_tower"));
    CHECK_FALSE(config.opt_bool("independent_support_layer_height"));
}

TEST_CASE("Disabled in-plate change preserves object exclusion and independent support heights", "[PrimeTowerOptions][MergeModeGate]")
{
    auto config = no_tower_config();
    config.set_deserialize_strict("exclude_object", "1");
    config.set_deserialize_strict("enable_support", "1");
    config.set_deserialize_strict("independent_support_layer_height", "1");
    const auto before = config;
    REQUIRE_FALSE(no_tower_flush_suspended(config, false, 2));
    REQUIRE(config.diff(before).empty());
}

TEST_CASE("Flush option editing follows machine capability and mutual exclusion",
          "[PrimeTower][FlushOptionUI]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_objects", "0");
    config.set_deserialize_strict("enable_prime_tower", "0");
    auto fields = flush_option_availability(config, false);
    CHECK_FALSE(fields.infill);
    CHECK_FALSE(fields.support);
    CHECK_FALSE(fields.skeleton);
    fields = flush_option_availability(config, true);
    CHECK_FALSE(fields.infill);
    CHECK(fields.support);
    CHECK(fields.skeleton);
    CHECK_FALSE(fields.objects);
    config.set_deserialize_strict("flush_into_skeleton", "1");
    fields = flush_option_availability(config, true);
    CHECK_FALSE(fields.infill);
    CHECK(fields.support);
    CHECK(fields.skeleton);
    config.set_deserialize_strict("flush_into_skeleton", "0");
    fields = flush_option_availability(config, true);
    CHECK_FALSE(fields.infill);
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    config.set_deserialize_strict("flush_into_infill", "1");
    fields = flush_option_availability(config, true);
    CHECK_FALSE(fields.infill);
    CHECK(fields.skeleton);
    config.set_deserialize_strict("timelapse_type", "1");
    fields = flush_option_availability(config, false);
    CHECK_FALSE(fields.infill);
    CHECK_FALSE(fields.support);
    CHECK_FALSE(fields.skeleton);
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("flush_into_infill", "0");
    fields = flush_option_availability(config, true);
    CHECK(fields.infill);
    CHECK(fields.support);
    CHECK_FALSE(fields.skeleton);
    CHECK(flush_option_availability(config, false).skeleton);
}

TEST_CASE("No-tower skeleton defaults run once and keep support independent",
          "[PrimeTower][FlushOptionLinks]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    config.set_deserialize_strict("infill_lock_depth", "1.5");
    const FlushOptionContext initialize{true, true};
    REQUIRE(normalize_flush_options(config, initialize));
    CHECK(config.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK_FALSE(config.opt_bool("flush_into_support"));
    CHECK(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    CHECK(config.opt_float("infill_lock_depth") == Approx(0.));

    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_support", "1");
    const auto saved = config;
    const FlushOptionContext refresh{true, false};
    CHECK_FALSE(normalize_flush_options(config, refresh));
    CHECK_FALSE(normalize_flush_options(config, refresh));
    CHECK(config.diff(saved).empty());
}

TEST_CASE("Loading an enabled skeleton repairs linked structure without reinitializing choices",
          "[PrimeTower][FlushOptionLinks]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    config.set_deserialize_strict("infill_lock_depth", "2");
    REQUIRE(normalize_flush_options(config, {true, false}));
    CHECK(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    CHECK(config.opt_float("infill_lock_depth") == Approx(0.));
    CHECK_FALSE(config.opt_bool("flush_into_support"));
    CHECK(config.opt_bool("flush_into_skeleton"));
}

TEST_CASE("An unavailable stored skeleton choice does not lock with-tower infill editing",
          "[PrimeTower][FlushOptionUI][InactiveSkeleton]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_deserialize_strict("flush_into_objects", "0");
    const auto unavailable = flush_option_availability(config, true);
    CHECK(unavailable.infill);
    CHECK(unavailable.support);
    CHECK_FALSE(unavailable.skeleton);
    CHECK(unavailable.objects);
    const auto available = flush_option_availability(config, false);
    CHECK_FALSE(available.infill);
    CHECK(available.support);
    CHECK(available.skeleton);
    CHECK_FALSE(available.objects);
}

TEST_CASE("A dormant whole-object flag cannot block ordinary no-tower model selection",
          "[PrimeTower][FlushOptionUI][FlushOptionLinks][InactiveSkeleton]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("timelapse_type", "0");
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_objects", "1");
    auto fields = flush_option_availability(config, true);
    CHECK(fields.skeleton);
    CHECK_FALSE(fields.objects);
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    CHECK(normalize_flush_options(config, {true, false}));
    CHECK(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
}


TEST_CASE("Disabling skeleton flushing restores the linked defaults across refreshes",
          "[PrimeTower][FlushOptionLinks][SkeletonRestore]")
{
    const bool no_tower = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(!no_tower));
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_objects", "0");
    config.set_key_value("flush_into_support", new ConfigOptionBool(support));
    config.set_deserialize_strict("sparse_infill_density", "42%");
    config.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    config.set_deserialize_strict("infill_lock_depth", "1.7");
    const FlushOptionContext refresh{no_tower, false};
    for (int cycle = 0; cycle < 2; ++cycle) {
        config.set_deserialize_strict("flush_into_skeleton", "1");
        apply_flush_into_skeleton_linked_options(config, true);
        CHECK(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
        CHECK(config.opt_float("infill_lock_depth") == 0.);

        config.set_deserialize_strict("flush_into_skeleton", "0");
        apply_flush_into_skeleton_linked_options(config, no_tower_model_structure_required(config, no_tower));
        normalize_flush_options(config, refresh);
        normalize_flush_options(config, refresh);
        for (const char* key : {"sparse_infill_pattern", "infill_lock_depth"})
            CHECK(*config.option(key) == *print_config_def.get(key)->default_value);
        CHECK_FALSE(config.opt_bool("flush_into_skeleton"));
        CHECK_FALSE(config.opt_bool("flush_into_infill"));
        CHECK(config.opt_bool("flush_into_support") == support);
        CHECK(config.opt_float("sparse_infill_density") == 42.);
        CHECK(flush_option_availability(config, no_tower).infill == !no_tower);
        CHECK_FALSE(no_tower_model_structure_required(config, no_tower));
    }
}

TEST_CASE("Object cancellation restores geometry even when skeleton settings were inherited",
          "[PrimeTower][FlushOptionLinks][SkeletonRestore]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "1");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_support", "1");
    apply_flush_into_skeleton_linked_options(parent, true);
    Model model;
    ModelObject& object = *model.add_object();
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
    auto effective = parent;
    effective.apply(object.config.get());
    apply_flush_into_skeleton_linked_options(object.config, no_tower_model_structure_required(effective, true));
    effective.apply(object.config.get());
    normalize_flush_options(effective, {true, false});
    CHECK_FALSE(effective.opt_bool("flush_into_skeleton"));
    CHECK(effective.opt_bool("flush_into_support"));
    CHECK(parent.opt_bool("flush_into_skeleton"));
    for (const char* key : {"sparse_infill_pattern", "infill_lock_depth"})
        CHECK(*effective.option(key) == *print_config_def.get(key)->default_value);
    CHECK_FALSE(object.config.has("flush_into_support"));
    CHECK_FALSE(object.config.has("sparse_infill_density"));
}


TEST_CASE("No-tower pattern fields unlock when no model receiver is selected",
          "[PrimeTower][FlushOptionUI][SkeletonRestore]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_support", "1");
    CHECK_FALSE(no_tower_model_structure_required(config, true));
    config.set_deserialize_strict("flush_into_support", "0");
    CHECK_FALSE(no_tower_model_structure_required(config, true));
    for (const char* key : {"flush_into_infill", "flush_into_skeleton"}) {
        config.set_deserialize_strict(key, "1");
        CHECK(no_tower_model_structure_required(config, true) == (std::string(key) == "flush_into_skeleton"));
        CHECK_FALSE(no_tower_model_structure_required(config, false));
        config.set_deserialize_strict("enable_prime_tower", "1");
        CHECK_FALSE(no_tower_model_structure_required(config, true));
        config.set_deserialize_strict("enable_prime_tower", "0");
        config.set_deserialize_strict(key, "0");
    }
}

TEST_CASE("Clearing an inherited skeleton ignores stale no-tower infill and restores structure",
          "[PrimeTower][FlushOptionLinks][SkeletonRestore]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "1");
    parent.set_deserialize_strict("flush_into_skeleton", "1");
    parent.set_deserialize_strict("flush_into_objects", "0");
    apply_flush_into_skeleton_linked_options(parent, true);
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
    auto effective = parent;
    effective.apply(object.config.get());
    REQUIRE_FALSE(no_tower_model_structure_required(effective, true));
    apply_flush_into_skeleton_linked_options(object.config, false);
    effective.apply(object.config.get());
    CHECK(normalize_flush_options(effective, {true, false}));
    CHECK_FALSE(effective.opt_bool("flush_into_infill"));
    CHECK_FALSE(effective.opt_bool("flush_into_skeleton"));
    for (const char* key : {"sparse_infill_pattern", "infill_lock_depth"})
        CHECK(*effective.option(key) == *print_config_def.get(key)->default_value);
    CHECK_FALSE(object.config.has("flush_into_infill"));
}


static const std::vector<const char*> model_link_regression_keys = {
    "sparse_infill_density", "ai_infill", "sparse_infill_pattern", "skin_infill_line_width",
    "top_bottom_infill_wall_overlap", "infill_anchor", "infill_anchor_max", "infill_wall_overlap",
    "external_infill_margin", "internal_solid_infill_pattern", "gap_fill_target", "infill_lock_depth",
    "locked_skin_infill_pattern", "locked_skeleton_infill_pattern", "skin_infill_density",
    "minimum_skeleton_infill_density", "skin_infill_depth"
};

TEST_CASE("No-tower model selection applies the complete tower-off geometry without changing sources",
          "[PrimeTower][NoTowerModelLinks]")
{
    const std::string selected = "flush_into_skeleton";
    const bool support = GENERATE(false, true);
    auto system = DynamicPrintConfig::full_print_config();
    auto config = system;
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict(selected, "1");
    config.set_key_value("flush_into_support", new ConfigOptionBool(support));
    config.set_deserialize_strict("layer_height", "0.12");
    config.set_deserialize_strict("ai_infill", "1");
    config.set_deserialize_strict("sparse_infill_density", "37%");
    config.set_deserialize_strict("skin_infill_density", "29%");
    auto expected = config;
    expected.set_deserialize_strict("enable_prime_tower", "1");
    REQUIRE(apply_prime_tower_user_change(expected, false, true));

    apply_no_tower_model_user_change(config, config, selected, true, system);
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*config.option(key) == *expected.option(key));
    }
    CHECK(config.opt_bool(selected));
    CHECK(config.opt_bool("flush_into_support") == support);
    CHECK_FALSE(config.opt_bool("enable_prime_tower"));
    CHECK(config.opt_float("layer_height") == Approx(0.12));
}

TEST_CASE("Disabling no-tower skeleton restores the complete system group and survives refresh",
          "[PrimeTower][NoTowerModelLinks]")
{
    const std::string selected = "flush_into_skeleton";
    const bool support = GENERATE(false, true);
    auto system = DynamicPrintConfig::full_print_config();
    system.set_deserialize_strict("ai_infill", "1");
    system.set_deserialize_strict("sparse_infill_density", "32%");
    system.set_deserialize_strict("skin_infill_density", "34%");
    system.set_deserialize_strict("skin_infill_depth", "1.3");
    system.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    auto config = system;
    config.set_deserialize_strict("enable_prime_tower", "1");
    REQUIRE(apply_prime_tower_user_change(config, false, true));
    config.set_deserialize_strict(selected, "1");
    config.set_key_value("flush_into_support", new ConfigOptionBool(support));
    config.set_deserialize_strict("layer_height", "0.12");
    config.set_deserialize_strict("flush_into_solid_skeleton", "0");
    config.set_deserialize_strict(selected, "0");
    apply_no_tower_model_linked_options(config, no_tower_model_structure_required(config, true), system);
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*config.option(key) == *system.option(key));
    }
    CHECK_FALSE(config.opt_bool("enable_prime_tower"));
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK_FALSE(config.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(config.opt_bool("flush_into_solid_skeleton"));
    CHECK(config.opt_bool("flush_into_support") == support);
    CHECK(config.opt_float("layer_height") == Approx(0.12));
    CHECK_FALSE(no_tower_model_structure_required(config, true));
    config.set_deserialize_strict("sparse_infill_density", "41%");
    const auto edited = config;
    CHECK_FALSE(normalize_flush_options(config, {true, false}));
    CHECK_FALSE(normalize_flush_options(config, {true, false}));
    CHECK(config == edited);
    config.set_deserialize_strict(selected, "1");
    apply_no_tower_model_linked_options(config, no_tower_model_structure_required(config, true), system);
    CHECK(config.opt_float("sparse_infill_density") == 10.);
    CHECK(config.opt_float("skin_infill_density") == 100.);
    CHECK_FALSE(config.opt_bool("ai_infill"));
}

TEST_CASE("No-tower object cancellation overrides linked parent geometry without changing the parent",
          "[PrimeTower][NoTowerModelLinks]")
{
    auto system = DynamicPrintConfig::full_print_config();
    system.set_deserialize_strict("sparse_infill_density", "27%");
    auto parent = system;
    parent.set_deserialize_strict("enable_prime_tower", "1");
    REQUIRE(apply_prime_tower_user_change(parent, false, true));
    parent.set_deserialize_strict("flush_into_skeleton", "1");
    parent.set_deserialize_strict("flush_into_support", "1");
    const auto saved_parent = parent;
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
    auto effective = parent;
    effective.apply(object.config.get());
    apply_no_tower_model_linked_options(object.config, no_tower_model_structure_required(effective, true), system);
    effective.apply(object.config.get());
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*effective.option(key) == *system.option(key));
    }
    CHECK(parent == saved_parent);
    CHECK_FALSE(effective.opt_bool("flush_into_skeleton"));
    CHECK(effective.opt_bool("flush_into_support"));
    CHECK_FALSE(object.config.has("flush_into_support"));
    CHECK_FALSE(object.config.has("enable_prime_tower"));
    CHECK_FALSE(object.config.has("layer_height"));
}


TEST_CASE("Full no-tower model defaults are confined to ordinary capable no-tower mode",
          "[PrimeTower][NoTowerModelLinks]")
{
    const bool tower = GENERATE(false, true);
    const bool in_plate = GENERATE(false, true);
    const bool smooth = GENERATE(false, true);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(tower));
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(smooth ? tlSmooth : tlTraditional));
    CHECK(use_no_tower_model_defaults(config, in_plate) == (!tower && in_plate && !smooth));
}

TEST_CASE("Clearing inherited stale infill retains the selected skeleton full no-tower links",
          "[PrimeTower][NoTowerModelLinks]")
{
    const std::string cleared = "flush_into_infill";
    auto system = DynamicPrintConfig::full_print_config();
    auto parent = system;
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "1");
    parent.set_deserialize_strict("flush_into_skeleton", "1");
    parent.set_deserialize_strict("flush_into_objects", "0");
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value(cleared, new ConfigOptionBool(false));
    auto effective = parent;
    effective.apply(object.config.get());
    REQUIRE(no_tower_model_structure_required(effective, true));
    apply_no_tower_model_linked_options(object.config, no_tower_model_structure_required(effective, true), system);
    effective.apply(object.config.get());
    CHECK_FALSE(effective.opt_bool(cleared));
    CHECK(effective.opt_bool(cleared == "flush_into_infill" ? "flush_into_skeleton" : "flush_into_infill"));
    CHECK(effective.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    CHECK(effective.opt_float("sparse_infill_density") == 10.);
    CHECK(effective.opt_float("skin_infill_density") == 100.);
    CHECK(effective.opt_float("infill_lock_depth") == 0.);
    const auto selected = effective;
    normalize_flush_options(effective, {true, false});
    CHECK(effective == selected);
}

TEST_CASE("Missing system process options fall back to built-in values for the entire group",
          "[PrimeTower][NoTowerModelLinks]")
{
    DynamicPrintConfig system;
    system.set_deserialize_strict("sparse_infill_density", "33%");
    auto config = DynamicPrintConfig::full_print_config();
    apply_no_tower_model_linked_options(config, true, system);
    apply_no_tower_model_linked_options(config, false, system);
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        const auto* expected = system.option(key);
        if (!expected) expected = print_config_def.get(key)->default_value.get();
        CHECK(*config.option(key) == *expected);
    }
}

TEST_CASE("Entering no-tower mode initializes skeleton geometry once and reopening preserves an explicit opt-out",
          "[PrimeTower][NoTowerModelLinks][FlushOptionMigration]")
{
    auto system = DynamicPrintConfig::full_print_config();
    system.set_deserialize_strict("sparse_infill_density", "31%");
    system.set_deserialize_strict("skin_infill_density", "28%");
    system.set_deserialize_strict("ai_infill", "1");
    const bool entering = GENERATE(false, true);
    auto config = system;
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    auto expected = system;
    if (entering) {
        expected.set_deserialize_strict("enable_prime_tower", "1");
        REQUIRE(apply_prime_tower_user_change(expected, false, true));
    }
    adapt_flush_options_to_printer(config, !entering, {true, false}, system);
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK(config.opt_bool("flush_into_skeleton") == entering);
    CHECK(config.opt_bool("flush_into_support") == system.opt_bool("flush_into_support"));
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*config.option(key) == *expected.option(key));
    }
}


TEST_CASE("Sidebar cancellation persists restored model values even when they match the parent",
          "[PrimeTower][NoTowerModelLinks][ModelLinkWriteback]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "0");
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    apply_no_tower_model_linked_options(object.config, true, parent);
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
    apply_no_tower_model_object_change(object.config, parent, "flush_into_skeleton", false, parent);
    auto reselected = parent;
    reselected.apply(object.config.get());
    CHECK_FALSE(reselected.opt_bool("flush_into_skeleton"));
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*reselected.option(key) == *parent.option(key));
    }
    CHECK_FALSE(object.config.has("layer_height"));
    CHECK_FALSE(object.config.has("flush_into_support"));
}


TEST_CASE("Each selected object restores links from its inherited skeleton choice",
          "[PrimeTower][NoTowerModelLinks][ModelLinkWriteback]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "0");
    Model model;
    auto& first = *model.add_object();
    auto& second = *model.add_object();
    for (auto* object : {&first, &second}) {
        object->config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
        object->config.set_key_value("flush_into_skeleton", new ConfigOptionBool(object == &second));
        apply_no_tower_model_linked_options(object->config, true, parent);
    }
    for (auto* object : {&first, &second}) {
        const bool selected = object == &second;
        object->config.set_key_value("flush_into_skeleton", new ConfigOptionBool(selected));
        apply_no_tower_model_object_change(object->config, parent, "flush_into_skeleton", selected, parent);
    }
    auto first_effective = parent;
    first_effective.apply(first.config.get());
    auto second_effective = parent;
    second_effective.apply(second.config.get());
    CHECK(first.config.get().opt_bool("flush_into_infill"));
    CHECK(second.config.get().opt_bool("flush_into_infill"));
    clear_no_tower_infill(first_effective);
    clear_no_tower_infill(second_effective);
    CHECK_FALSE(first_effective.opt_bool("flush_into_infill"));
    CHECK_FALSE(first_effective.opt_bool("flush_into_skeleton"));
    for (const auto* key : model_link_regression_keys) {
        INFO(key);
        CHECK(*first_effective.option(key) == *parent.option(key));
    }
    CHECK_FALSE(second_effective.opt_bool("flush_into_infill"));
    CHECK(second_effective.opt_bool("flush_into_skeleton"));
    CHECK(second_effective.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    CHECK(second_effective.opt_float("skin_infill_density") == 100.);
    CHECK(second_effective.opt_float("infill_lock_depth") == 0.);
}


TEST_CASE("Resetting a model receiver to its parent retains source and geometry inheritance",
          "[PrimeTower][NoTowerModelLinks][ModelLinkInheritance]")
{
    const std::string key = "flush_into_skeleton";
    const bool inherited = GENERATE(false, true);
    const auto system = DynamicPrintConfig::full_print_config();
    auto parent = system;
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "0");
    apply_no_tower_model_user_change(parent, parent, key, inherited, system);
    Model model;
    auto& object = *model.add_object();
    apply_no_tower_model_user_change(object.config, parent, key, !inherited, system);
    object.config.set_key_value("layer_height", new ConfigOptionFloat(0.12));
    // The sidebar reset icon has removed the source override before dispatch.
    object.config.erase(key);
    apply_no_tower_model_object_change(object.config, parent, key, inherited, system);
    CHECK_FALSE(object.config.has(key));
    apply_no_tower_model_user_change(parent, parent, key, !inherited, system);
    auto reselected = parent;
    reselected.apply(object.config.get());
    CHECK(reselected.opt_bool(key) == !inherited);
    CHECK(reselected.opt_float("layer_height") == Approx(0.12));
    for (const auto* field : model_link_regression_keys) {
        INFO(field);
        CHECK(*reselected.option(field) == *parent.option(field));
    }
}


TEST_CASE("Resetting one receiver preserves other explicit object source choices",
          "[PrimeTower][NoTowerModelLinks][ModelLinkInheritance]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "0");
    parent.set_deserialize_strict("flush_into_objects", "1");
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    object.config.set_key_value("flush_into_objects", new ConfigOptionBool(true));
    apply_no_tower_model_linked_options(object.config, true, parent);
    object.config.erase("flush_into_skeleton");
    apply_no_tower_model_object_change(object.config, parent, "flush_into_skeleton", false, parent);
    CHECK_FALSE(object.config.has("flush_into_skeleton"));
    CHECK(object.config.has("flush_into_infill"));
    CHECK(object.config.has("flush_into_objects"));
    parent.set_deserialize_strict("flush_into_infill", "1");
    auto effective = parent;
    effective.apply(object.config.get());
    CHECK_FALSE(effective.opt_bool("flush_into_infill"));
    CHECK(effective.opt_bool("flush_into_objects"));
}


TEST_CASE("Every tower-off configuration disables and clears ordinary infill flushing",
          "[PrimeTower][SkeletonOnly]")
{
    const bool in_plate = GENERATE(false, true);
    const bool skeleton = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    const auto timelapse = GENERATE(tlClose, tlTraditional, tlSmooth);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("flush_into_objects", "0");
    config.set_key_value("flush_into_skeleton", new ConfigOptionBool(skeleton));
    config.set_key_value("flush_into_support", new ConfigOptionBool(support));
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(timelapse));
    const auto before = flush_option_availability(config, in_plate);
    CHECK_FALSE(before.infill);
    CHECK(before.skeleton == in_plate);
    CHECK(before.support == in_plate);
    CHECK(normalize_flush_options(config, {in_plate, false}));
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK(config.opt_bool("flush_into_skeleton") == skeleton);
    CHECK(config.opt_bool("flush_into_support") == support);
    CHECK_FALSE(normalize_flush_options(config, {in_plate, false}));
    CHECK(no_tower_model_structure_required(config, in_plate) == (in_plate && skeleton));
}

TEST_CASE("Stale no-tower infill cannot retain model geometry or disable skeleton",
          "[PrimeTower][SkeletonOnly]")
{
    const auto system = DynamicPrintConfig::full_print_config();
    auto config = system;
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_deserialize_strict("flush_into_support", "1");
    apply_no_tower_model_linked_options(config, true, system);
    apply_no_tower_model_user_change(config, config, "flush_into_skeleton", false, system);
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK_FALSE(config.opt_bool("flush_into_skeleton"));
    CHECK(config.opt_bool("flush_into_support"));
    for (const auto* key : model_link_regression_keys)
        CHECK(*config.option(key) == *system.option(key));

    apply_no_tower_model_user_change(config, config, "flush_into_skeleton", true, system);
    apply_no_tower_model_user_change(config, config, "flush_into_infill", true, system);
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK(config.opt_bool("flush_into_skeleton"));
    CHECK(config.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
}


TEST_CASE("Explicit tower-off edits clear infill for all capabilities and timelapse modes",
          "[PrimeTower][SkeletonOnly]")
{
    const bool in_plate = GENERATE(false, true);
    const auto timelapse = GENERATE(tlClose, tlTraditional, tlSmooth);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(timelapse));
    REQUIRE(apply_prime_tower_user_change(config, false, in_plate));
    CHECK_FALSE(config.opt_bool("flush_into_infill"));
    CHECK_FALSE(flush_option_availability(config, in_plate).infill);
}

TEST_CASE("Resetting disabled no-tower infill cannot inherit a stale true value",
          "[PrimeTower][SkeletonOnly][ModelLinkInheritance]")
{
    auto parent = DynamicPrintConfig::full_print_config();
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "1");
    parent.set_deserialize_strict("flush_into_skeleton", "1");
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("skin_infill_density", new ConfigOptionPercent(77.));
    apply_no_tower_model_object_change(object.config, parent, "flush_into_infill", true, parent);
    auto effective = parent;
    effective.apply(object.config.get());
    CHECK_FALSE(effective.opt_bool("flush_into_infill"));
    CHECK(effective.opt_bool("flush_into_skeleton"));
    CHECK(effective.opt_float("skin_infill_density") == 77.);
}


TEST_CASE("No-tower skeleton edits preserve shared infill overrides for a tower plate",
          "[PrimeTower][SkeletonOnly][SharedPlateSkeletonEdit]")
{
    const bool enabled = GENERATE(false, true);
    const auto system = DynamicPrintConfig::full_print_config();
    auto parent = system;
    parent.set_deserialize_strict("enable_prime_tower", "0");
    parent.set_deserialize_strict("flush_into_infill", "0");
    parent.set_deserialize_strict("flush_into_skeleton", "0");
    Model model;
    auto& object = *model.add_object();
    object.config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
    object.config.set_key_value("flush_into_skeleton", new ConfigOptionBool(enabled));
    SECTION("sidebar object edit") {
        apply_no_tower_model_object_change(object.config, parent, "flush_into_skeleton", enabled, system);
    }
    SECTION("object context menu") {
        auto effective = parent;
        effective.apply(object.config.get());
        apply_no_tower_model_user_change(object.config, effective, "flush_into_skeleton", enabled, system, true);
    }
    CHECK(object.config.get().opt_bool("flush_into_infill"));
    auto no_tower = parent;
    no_tower.apply(object.config.get());
    clear_no_tower_infill(no_tower);
    CHECK_FALSE(no_tower.opt_bool("flush_into_infill"));
    CHECK(no_tower.opt_bool("flush_into_skeleton") == enabled);
    CHECK_FALSE(flush_option_availability(no_tower, true).infill);
    for (const auto* key : model_link_regression_keys)
        if (!enabled) CHECK(*no_tower.option(key) == *system.option(key));
    auto tower = parent;
    tower.set_deserialize_strict("enable_prime_tower", "1");
    tower.apply(object.config.get());
    clear_no_tower_infill(tower);
    CHECK(tower.opt_bool("flush_into_infill"));
    CHECK(flush_option_availability(tower, true).infill); // i8 with tower
}

TEST_CASE("A saved prime tower must fit on its own plate before slicing", "[PrimeTower][18773]")
{
    auto config = no_tower_config();
    config.set_deserialize_strict("filament_map", "1,1");
    config.set_deserialize_strict({{"enable_prime_tower", "1"}, {"wipe_tower_rotation_angle", "42"},
                                   {"printable_area", "0x0,260x0,260x260,0x260"},
                                   {"wipe_tower_x", "100,672.01"}, {"wipe_tower_y", "100,-88.5369"}});
    Model model;
    ModelObject* object = model.add_object();
    for (int tool : {1, 2}) {
        TriangleMesh mesh = make_cube(5, 5, 5);
        mesh.translate(float(tool * 5), 0.f, 0.f);
        object->add_volume(std::move(mesh))->config.set("extruder", tool);
    }
    object->add_instance()->set_offset(Vec3d(350., 40., 0.));

    Print print;
    print.set_plate_index(1);
    print.set_plate_origin(Vec3d(300., 0., 0.));
    SECTION("Entire tower outside") {}
    SECTION("Anchor inside but the rotated tower crosses the edge") {
        config.set_deserialize_strict({{"wipe_tower_x", "100,259"}, {"wipe_tower_y", "100,100"}});
    }
    SECTION("Single object sequential printing") {
        config.set_deserialize_strict({{"print_sequence", "by object"}});
    }
    print.apply(model, config);
    REQUIRE(print.validate().type == STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
    std::shared_ptr<const WipeTowerPreview> ready_preview;
    auto lookup = [&](WipeTowerPreviewInput input) {
        auto current = ready_preview;
        if (!current)
            ready_preview = std::make_shared<WipeTowerPreview>(input.estimate());
        return current;
    };
    auto validate = [&] { return print.try_validate(nullptr, nullptr, nullptr, false, lookup); };
    REQUIRE_FALSE(validate().has_value());
    REQUIRE(validate().value().type == STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);

    config.set_deserialize_strict({{"wipe_tower_x", "100,130"}, {"wipe_tower_y", "100,100"}});
    print.apply(model, config);
    REQUIRE(print.validate().type != STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
    REQUIRE(validate().value().type != STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);

    config.set_deserialize_strict({{"enable_prime_tower", "0"}, {"wipe_tower_x", "100,672.01"}});
    print.apply(model, config);
    REQUIRE(print.validate().type != STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
}

static PrintConfig tower_preview_config()
{
    PrintConfig config;
    config.prime_volume.value = 200.;
    config.filament_minimal_purge_on_wipe_tower.values = {20., 30.};
    config.purge_in_prime_tower.value = false;
    config.prime_tower_width.value = 50.;
    config.prime_tower_rib_wall.value = false;
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteChamfer;
    config.prime_tower_brim_width.value = 3.;
    config.wipe_tower_extra_spacing.value = 100.;
    config.nozzle_diameter.values = {0.4};
    config.filament_diameter.values = {1.75, 1.75};
    config.timelapse_type.value = tlTraditional;
    return config;
}

TEST_CASE("Tower preview order follows flush matrix and sequence edits", "[PrimeTower][TowerPreview][18799]")
{
    auto config = tower_preview_config();
    config.enable_prime_tower.value = true;
    config.purge_in_prime_tower.value = true;
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    config.flush_volumes_matrix.values = {0., 1., 9., 9., 0., 1., 1., 9., 0.};
    const std::vector<unsigned int> tools{0, 1, 2};
    auto plan = [&] { return ToolOrdering::preview_extruder_order(config, tools, 1).front(); };
    REQUIRE(plan() == tools);
    config.wipe_tower_x.values = {150.};
    REQUIRE(plan() == tools);

    const std::vector<unsigned int> reversed_tail{0, 2, 1};
    config.flush_volumes_matrix.values = {0., 9., 1., 1., 0., 9., 9., 1., 0.};
    REQUIRE(plan() == reversed_tail);
    config.first_layer_print_sequence.values = {2, 1, 3};
    const std::vector<unsigned int> custom{1, 0, 2};
    REQUIRE(plan() == custom);
}

TEST_CASE("Tower preview responds to actual layer height and purge line spacing", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    const auto baseline = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    const auto thin = Print::estimate_wipe_tower_preview(config, 2, 0.1, 20.);
    REQUIRE(thin.size.x() == Approx(baseline.size.x()));
    REQUIRE(thin.size.y() > baseline.size.y());
    config.wipe_tower_extra_spacing.value = 200.;
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.).size.y() > baseline.size.y());
    config.prime_tower_rib_wall.value = true;
    const auto square = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    // The real planner rounds purge rows; the nominal square mode need not
    // produce an exactly square outer envelope. Its width must be replanned.
    REQUIRE(square.size.x() != Approx(config.prime_tower_width.value));
    config.wipe_tower_extra_spacing.value = 100.;
    const auto compact = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    REQUIRE(square.size.x() > compact.size.x());
    REQUIRE(square.size.y() > compact.size.y());
}

TEST_CASE("Square tower preview counts pre-flush row spacing once", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.prime_volume.value = 300.;
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
    config.filament_pre_flush_volume.values = {20., 20.};
    config.wipe_tower_extra_spacing.value = 200.;
    const auto preview = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    REQUIRE_FALSE(preview.tower_mesh.empty());
    // Row rounding can move the wall by a few extrusion widths.
    REQUIRE(preview.size.x() == Approx(preview.size.y()).margin(2.));
}

TEST_CASE("Tower preview includes mandatory purge and every nozzle matrix", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    const auto baseline = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    config.filament_minimal_purge_on_wipe_tower.values = {20., 600.};
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.).size.y() > baseline.size.y());
    config.filament_minimal_purge_on_wipe_tower.values = {20., 30.};
    config.nozzle_diameter.values = {0.4, 0.6};
    config.filament_map.values = {1, 2};
    const auto dual = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    REQUIRE((dual.size - baseline.size).norm() > EPSILON);
    config.purge_in_prime_tower.value = true;
    config.flush_multiplier.value = 1.;
    config.flush_volumes_matrix.values = {0., 100., 100., 0., 0., 800., 600., 0.};
    const auto flushing = Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.);
    REQUIRE(flushing.size.y() > dual.size.y());
    config.flush_multiplier.value = 2.;
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.).size.y() > flushing.size.y());
}

TEST_CASE("Directional flushing uses optimized transitions instead of repeating the worst pair", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.enable_prime_tower.value = true;
    config.prime_volume.value = 1.;
    config.prime_tower_width.value = 40.;
    config.prime_tower_rib_wall.value = true;
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
    config.prime_tower_corner_rib_length.value = 10.;
    config.prime_tower_skip_points.value = false;
    config.wipe_tower_extra_spacing.value = 200.;
    config.purge_in_prime_tower.value = true;
    config.flush_multiplier.value = 0.13;
    config.filament_diameter.values = {1.75, 1.75, 1.75, 1.75, 1.75};
    config.filament_adhesiveness_category.values = {100, 100, 100, 100, 100};
    config.filament_minimal_purge_on_wipe_tower.values = {15., 15., 15., 15., 15.};
    config.flush_volumes_matrix.values = {
        0., 242., 270., 88., 270.,
        315., 0., 264., 135., 264.,
        594., 548., 0., 98., 68.,
        568., 669., 416., 0., 416.,
        594., 548., 68., 98., 0.};
    const auto preview = Print::estimate_wipe_tower_preview(config, 4, 0.2, 26., {1, 3, 4, 5});
    REQUIRE_FALSE(preview.tower_mesh.empty());
    auto bounds = preview.tower_mesh.bounding_box();
    bounds.merge(preview.brim_mesh.bounding_box());
    // Measured from a complete slice of four 26 mm cubes, using these colors
    // and purge settings. The previous worst-pair estimate was 78.4 x 58.9 mm.
    REQUIRE(bounds.size().x() == Approx(61.899).margin(0.1));
    REQUIRE(bounds.size().y() == Approx(48.899).margin(0.1));
}

TEST_CASE("Tower preview reserves reinforcement without moving its anchor", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.prime_tower_rib_wall.value = true;
    const auto plain = Print::estimate_wipe_tower_preview(config, 2, 0.2, 200.);
    SECTION("corner ribs") {
        config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
        config.prime_tower_corner_rib_length.value = 12.;
    }
    SECTION("stabilizing cone") {
        config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCone;
        config.wipe_tower_cone_angle.value = 60.;
    }
    const auto reinforced = Print::estimate_wipe_tower_preview(config, 2, 0.2, 200.);
    REQUIRE(reinforced.size.y() > plain.size.y());
    REQUIRE(reinforced.offset.y() < 0.);
    REQUIRE(reinforced.offset.x() + reinforced.size.x() / 2. == Approx(plain.size.x() / 2.));
    REQUIRE(reinforced.offset.y() + reinforced.size.y() / 2. == Approx(plain.size.y() / 2.));
    config.prime_tower_brim_width.value = -1.;
    const auto automatic = Print::estimate_wipe_tower_preview(config, 2, 0.2, 200.);
    REQUIRE(automatic.brim_width > 0.);
    REQUIRE(std::abs(automatic.brim_width - WipeTower::get_auto_brim_by_height(200.f)) < 0.5);
}

TEST_CASE("Tower placement rotates around the anchor and includes the brim once", "[PrimeTower][TowerPreview]")
{
    WipeTowerPreview preview;
    preview.size = Vec3d(20., 30., 10.);
    preview.offset = Vec2d(-5., -7.);
    preview.brim_width = 3.;
    const auto bounds = get_extents(preview.footprint(90., Vec2d(100., 200.)));
    REQUIRE(unscaled<double>(bounds.min.x()) == Approx(74.));
    REQUIRE(unscaled<double>(bounds.min.y()) == Approx(192.));
    REQUIRE(unscaled<double>(bounds.max.x()) == Approx(110.));
    REQUIRE(unscaled<double>(bounds.max.y()) == Approx(218.));
    const auto negative = get_extents(preview.footprint(-90., Vec2d(100., 200.)));
    REQUIRE(unscaled<double>(negative.min.x()) == Approx(90.));
    REQUIRE(unscaled<double>(negative.min.y()) == Approx(182.));
    REQUIRE(unscaled<double>(negative.max.x()) == Approx(126.));
    REQUIRE(unscaled<double>(negative.max.y()) == Approx(208.));
}

TEST_CASE("Tower preview handles empty plates single filament and invalid dimensions", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    REQUIRE(Print::estimate_wipe_tower_preview(config, 0, 0.2, 20.).footprint().empty());
    REQUIRE(Print::estimate_wipe_tower_preview(config, 1, 0.2, 20.).footprint().empty());
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0., 20.).footprint().empty());
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0.2, 0.).footprint().empty());
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, std::numeric_limits<double>::quiet_NaN(), 20.).footprint().empty());
    config.timelapse_type.value = tlSmooth;
    REQUIRE_FALSE(Print::estimate_wipe_tower_preview(config, 1, 0.2, 20.).footprint().empty());
    config.prime_tower_width.value = 0.;
    REQUIRE(Print::estimate_wipe_tower_preview(config, 2, 0.2, 20.).footprint().empty());
}

TEST_CASE("Corner tower preview is a tapered mesh with one skirt and a stable anchor", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.prime_volume.value = 45.;
    config.nozzle_diameter.values = {0.4, 0.4, 0.4, 0.4};
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
    config.prime_tower_corner_rib_length.value = 10.;
    config.wipe_tower_x.values = {110.};
    config.wipe_tower_y.values = {214.787};
    const auto before = config;
    const auto preview = Print::estimate_wipe_tower_preview(config, 2, 0.2, 26.);
    REQUIRE_FALSE(preview.tower_mesh.empty());
    REQUIRE_FALSE(preview.brim_mesh.empty());
    REQUIRE(preview.tower_mesh.its.vertices.size() > 8);
    BoundingBoxf3 bottom, top;
    for (const Vec3f& vertex : preview.tower_mesh.its.vertices) {
        if (vertex.z() < 0.21f) bottom.merge(vertex.cast<double>());
        if (vertex.z() > 25.9f) top.merge(vertex.cast<double>());
    }
    REQUIRE(bottom.size().x() > top.size().x());
    REQUIRE(bottom.size().y() > top.size().y());
    BoundingBoxf3 combined = preview.tower_mesh.bounding_box();
    combined.merge(preview.brim_mesh.bounding_box());
    const auto placed = get_extents(preview.footprint(0., Vec2d(110., 214.787)));
    REQUIRE(unscaled<double>(placed.min.x()) == Approx(110. + combined.min.x()).margin(1e-5));
    REQUIRE(unscaled<double>(placed.min.y()) == Approx(214.787 + combined.min.y()).margin(1e-5));
    REQUIRE(unscaled<double>(placed.size().x()) == Approx(combined.size().x()).margin(1e-5));
    REQUIRE(unscaled<double>(placed.size().y()) == Approx(combined.size().y()).margin(1e-5));
    REQUIRE(config.diff(before).empty());
}

TEST_CASE("K3 tower preview sizes from the layer bands of the plate's mapped nozzles", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.printer_model.value = "Creality K3";
    config.multi_nozzle_diameter_mode.value = true;
    config.single_extruder_multi_material.value = false;
    config.printer_nozzle_types.values = {"Direct Drive Standard"};
    config.nozzle_diameter.values = {0.4, 0.2, 0.6};
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    config.filament_map.values = {3, 1, 2};
    config.enable_prime_tower.value = true;
    config.filament_flow_ratio.values = {1., 1., 1.};
    config.filament_adhesiveness_category.values = {0, 0, 0};
    config.filament_minimal_purge_on_wipe_tower.values = {20., 30., 20.};

    bool needs_fine_grid = false;
    std::vector<unsigned int> ids = {1, 2};
    SECTION("Two coarse diameters use their own bands on the common grid") { needs_fine_grid = true; }
    SECTION("The second used filament maps to the fine nozzle") { ids = {1, 3}; needs_fine_grid = true; }
    SECTION("Two used filaments share the fine nozzle") { config.filament_map.values = {2, 2, 1}; needs_fine_grid = true; }
    SECTION("A count without plate IDs does not select the fine nozzle") { ids.clear(); config.filament_map.values = {2, 1, 3}; }
    SECTION("Single-diameter mode keeps the authored height") { ids = {1, 3}; config.multi_nozzle_diameter_mode.value = false; }

    // A 0.2 base preset has no subdivision: use it to measure the expected depth at either height.
    config.printer_variant.value = "0.2";
    auto depth = [&](double height) {
        auto preview = Print::estimate_wipe_tower_preview(config, 2, height, 26., ids);
        REQUIRE_FALSE(preview.tower_mesh.empty());
        return preview.size.y();
    };
    const double authored = depth(0.2);
    const double fine = depth(0.1);
    REQUIRE(fine > authored);
    config.printer_variant.value = "0.4";
    CHECK(depth(0.2) == Approx(needs_fine_grid ? fine : authored));
}

static PrintConfig k3_fill_preview_config()
{
    auto config = tower_preview_config();
    config.printer_model.value = "Creality K3";
    config.printer_variant.value = "0.4";
    config.multi_nozzle_diameter_mode.value = true;
    config.printer_nozzle_types.values.assign(4, "Direct Drive Standard");
    config.single_extruder_multi_material.value = false;
    config.single_extruder_multi_material_priming.value = false;
    config.nozzle_diameter.values = {0.2, 0.4, 0.6, 0.8};
    config.min_layer_height.values = {0.04, 0.08, 0.12, 0.16};
    config.max_layer_height.values = {0.14, 0.32, 0.42, 0.56};
    config.filament_map.values = {1, 2, 4, 3};
    config.filament_diameter.values.assign(4, 1.75);
    config.filament_flow_ratio.values = {0.97, 0.95, 0.95, 0.95};
    config.filament_adhesiveness_category.values.assign(4, 100);
    config.filament_ids.values.assign(4, "01001");
    config.filament_type.values.assign(4, "PLA");
    config.filament_is_support.values.assign(4, false);
    config.filament_soluble.values.assign(4, false);
    config.filament_minimal_purge_on_wipe_tower.values.assign(4, 15.);
    config.enable_prime_tower.value = true;
    config.prime_volume.value = 45.;
    config.prime_tower_width.value = 40.;
    config.prime_tower_rib_wall.value = true;
    return config;
}

TEST_CASE("K3 preview accounts for simultaneous top fill changes across instances", "[PrimeTower][TowerPreview]")
{
    auto config = k3_fill_preview_config();
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
    config.prime_tower_corner_rib_length.value = 10.;
    auto profile = DynamicPrintConfig::full_print_config();
    profile.set_key_value("wall_filament", new ConfigOptionInt(1));
    profile.set_key_value("sparse_infill_filament", new ConfigOptionInt(4));
    profile.set_key_value("solid_infill_filament", new ConfigOptionInt(3));
    profile.set_key_value("top_shell_layers", new ConfigOptionInt(5));
    profile.set_key_value("sparse_infill_density", new ConfigOptionPercent(15.));

    Model model;
    auto* object = model.add_object();
    object->add_volume(make_cube(26., 26., 26.));
    std::vector<const ModelInstance*> parts;
    for (int i = 0; i < 4; ++i) {
        auto* instance = object->add_instance();
        instance->set_offset(Vec3d(i * 30., 0., 0.));
        parts.push_back(instance);
    }
    WipeTowerPreviewInput input{config, 4, 0.2, 26., {1, 2, 3, 4}};
    input.prepare_for_plate(profile, {}, 0.2, false, parts);
    REQUIRE(input.fill_transition.copies == 4);
    const auto preview = input.estimate();
    // F039: four visits at 24.4 and 24.8 mm. Mesh bounds include 10 mm of ribs.
    CHECK(preview.body_width == Approx(57.6).margin(0.01));
    CHECK(preview.size.y() == Approx(70.2844).margin(0.01));

    // A partial final solid band does not have this repeated change.
    input.height = 25.;
    CHECK(input.estimate().body_width == Approx(36.).margin(0.01));
    input.height = 26.;
    parts.resize(1);
    input.prepare_for_plate(profile, {}, 0.2, false, parts);
    CHECK(input.fill_transition.copies == 0);
    CHECK(input.estimate().body_width < preview.body_width);
}

TEST_CASE("K3 preview sizes sparse changes when walls also print solid fill", "[PrimeTower][TowerPreview]")
{
    auto config = k3_fill_preview_config();
    config.nozzle_diameter.values = {0.4, 0.2, 0.6, 0.8};
    config.min_layer_height.values = {0.08, 0.04, 0.12, 0.16};
    config.max_layer_height.values = {0.28, 0.14, 0.42, 0.56};
    config.filament_map.values = {1, 2, 3, 4};
    config.filament_flow_ratio.values = {0.93, 0.97, 0.95, 0.95};
    auto profile = DynamicPrintConfig::full_print_config();
    profile.set_key_value("sparse_infill_density", new ConfigOptionPercent(15.));
    Model model;
    std::vector<const ModelInstance*> parts;
    auto add_part = [&](double height) {
        auto* object = model.add_object();
        object->add_volume(make_cube(20., 20., height));
        auto* instance = object->add_instance();
        instance->set_offset(Vec3d(parts.size() * 25., 0., 0.));
        parts.push_back(instance);
        return object;
    };

    SECTION("1-cube: two matching tops and a shorter part require two sparse lanes") {
        add_part(30.);
        add_part(35.);
        add_part(35.);
        profile.set_key_value("wall_filament", new ConfigOptionInt(2));
        profile.set_key_value("solid_infill_filament", new ConfigOptionInt(2));
        profile.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
        profile.set_key_value("top_shell_layers", new ConfigOptionInt(9));
        WipeTowerPreviewInput input{config, 2, 0.08, 35., {1, 2}};
        input.prepare_for_plate(profile, {}, 0.2, false, parts);
        REQUIRE(input.fill_transition.copies == 2);
        REQUIRE(input.fill_transition.staggered_tops);
        const auto preview = input.estimate();
        REQUIRE(preview.source == WipeTowerPreview::Source::MixedEstimate);
        CHECK(preview.body_width == Approx(61.2).margin(0.5));
        const double rear = 208.459 + unscale(get_extents(preview.footprint()).max).y();
        CHECK(rear >= 272.211);
        CHECK(rear == Approx(272.212).margin(0.5));
    }

    SECTION("1-infill and 2-infill: tool order determines the peak for four equal-height parts") {
        for (int i = 0; i < 4; ++i) {
            auto* object = add_part(12.);
            object->config.set("extruder", 2);
            auto* modifier = object->add_volume(make_cube(5., 5., 10.), ModelVolumeType::PARAMETER_MODIFIER);
            modifier->config.set("extruder", 1);
        }
        profile.set_key_value("wall_filament", new ConfigOptionInt(1));
        profile.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
        profile.set_key_value("top_shell_layers", new ConfigOptionInt(5));
        for (unsigned sparse : {4u, 3u}) {
            CAPTURE(sparse);
            profile.set_key_value("sparse_infill_filament", new ConfigOptionInt(int(sparse)));
            WipeTowerPreviewInput input{config, 3, 0.2, 12., {1, 2, sparse}};
            input.prepare_for_plate(profile, {}, 0.2, false, parts);
            REQUIRE(input.fill_transition.copies == 4);
            REQUIRE(input.fill_transition.has_modifiers);
            const auto preview = input.estimate();
            REQUIRE(preview.source == WipeTowerPreview::Source::MixedEstimate);
            // Measured first-plate bounds include the chamfer brim and exclude the unused default tool.
            CHECK(preview.body_width == Approx(sparse == 4 ? 25.2 : 24.3).margin(0.01));
            const double rear = 220.787 + unscale(get_extents(preview.footprint()).max).y();
            CHECK(rear == Approx(sparse == 4 ? 245.985 : 246.852).margin(0.01));

            auto custom = profile;
            custom.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
            input.config.other_layers_print_sequence_nums.value = 1;
            input.config.other_layers_print_sequence.values = {2, 9999, 1, int(sparse)};
            const auto automatic = input.fill_transition;
            input.prepare_for_plate(custom, {}, 0.2, false, parts);
            CHECK(input.fill_transition == automatic);
            input.config.other_layers_print_sequence.values = {2, 9999, int(sparse), 1};
            input.prepare_for_plate(custom, {}, 0.2, false, parts);
            CHECK_FALSE(input.fill_transition == automatic);
            const auto interrupted = input.estimate();
            CHECK(interrupted.body_width == Approx(sparse == 4 ? 50.4 : 43.2).margin(0.01));
            CHECK(220.787 + unscale(get_extents(interrupted.footprint()).max).y() ==
                  Approx(sparse == 4 ? 272.853 : 268.288).margin(0.01));

            input.prepare_for_plate(profile, {}, 0.2, true, parts);
            CHECK(input.fill_transition.copies == 0);
        }
        model.objects.front()->volumes.back()->config.set("extruder", 2);
        WipeTowerPreviewInput input{config, 3, 0.2, 12., {1, 2, 3}};
        input.prepare_for_plate(profile, {}, 0.2, false, parts);
        CHECK(input.fill_transition.copies == 0);
    }
}

TEST_CASE("Mixed K3 Prepare keeps corner ribs on the fixed shell across adhesion groups", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.printer_model.value = "Creality K3";
    config.multi_nozzle_diameter_mode.value = true;
    config.printer_nozzle_types.values = {"0.2", "0.4"};
    config.single_extruder_multi_material.value = false;
    config.nozzle_diameter.values = {0.2, 0.4};
    config.filament_map.values = {1, 2};
    config.enable_prime_tower.value = true;
    config.filament_flow_ratio.values = {1., 1.};
    config.filament_type.values = {"PLA", "PLA"};
    config.filament_soluble.values = {false, false};
    config.filament_is_support.values = {false, false};
    config.filament_adhesiveness_category.values = {100, 100};
    config.prime_tower_brim_width.value = 3.;
    config.prime_tower_rib_wall.value = true;
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCornerRib;
    config.prime_tower_corner_rib_length.value = 10.;
    const auto shared = Print::estimate_wipe_tower_preview(config, 2, 0.1, 12., {1, 2});
    REQUIRE_FALSE(shared.tower_mesh.empty());
    REQUIRE_FALSE(shared.brim_mesh.empty());
    config.filament_is_support.values[1] = true;
    const auto partitioned = Print::estimate_wipe_tower_preview(config, 2, 0.1, 12., {1, 2});
    REQUIRE_FALSE(partitioned.tower_mesh.empty());
    REQUIRE_FALSE(partitioned.brim_mesh.empty());
    // The fixed outer shell is independent of the interior adhesion groups.
    CHECK(partitioned.size.x() == Approx(shared.size.x()));
    CHECK(partitioned.size.y() == Approx(shared.size.y()));
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCone;
    const auto plain = Print::estimate_wipe_tower_preview(config, 2, 0.1, 12., {1, 2});
    REQUIRE_FALSE(plain.tower_mesh.empty());
    CHECK(shared.size.x() > plain.size.x() + 1.);
    CHECK(shared.size.y() > plain.size.y() + 1.);
}

#ifdef SLIC3R_TEST_WITH_GUI
TEST_CASE("Supplied project tower preview matches the sliced placement", "[.][TowerPreviewProject]")
{
    const char* input = std::getenv("TOWER_PREVIEW_3MF");
    REQUIRE(input != nullptr);
    if (const char* resources = std::getenv("TOWER_PREVIEW_RESOURCES"))
        set_resources_dir(resources);
    DynamicPrintConfig project_config;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::Enable);
    En3mfType type;
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    Semver version;
    Model model = Model::read_from_archive(input, &project_config, &substitutions, type,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances,
        &plates, &presets, &version);
    release_PlateData_list(plates);
    auto config = DynamicPrintConfig::full_print_config();
    if (has_nozzle_type_parameters(project_config)) {
        PresetBundle bundle;
        bundle.restore_nozzle_type_project(input, project_config, version, presets);
        config = bundle.full_config(PresetBundle::ConfigPurpose::Runtime);
    } else {
        config.apply(project_config);
    }
    for (auto* preset : presets) delete preset;
    REQUIRE_FALSE(model.objects.empty());
    Print print;
    print.apply(model, config);
    const auto used = print.used_physical_extruders();
    std::vector<unsigned int> physical_ids;
    for (unsigned int id : used) physical_ids.push_back(id + 1);
    PartPlate plate(nullptr, Vec3d::Zero(), 400, 400, 400, nullptr, &model);
    plate.set_index(0);
    plate.set_shape({Vec2d(0., 0.), Vec2d(400., 0.), Vec2d(400., 400.), Vec2d(0., 400.)},
                    {}, Vec2d::Zero(), 400.f, 400.f);
    for (size_t obj = 0; obj < model.objects.size(); ++obj)
        for (size_t inst = 0; inst < model.objects[obj]->instances.size(); ++inst)
            REQUIRE(plate.add_instance(int(obj), int(inst), false) == 0);
    const auto preview = plate.estimate_wipe_tower_preview(config, int(physical_ids.size()));
    REQUIRE_FALSE(preview.tower_mesh.empty());
    if (print.uses_multi_diameter_execution()) {
        bool ready = false;
        auto lookup = [&](WipeTowerPreviewInput) -> std::shared_ptr<const WipeTowerPreview> {
            return ready ? std::make_shared<WipeTowerPreview>(preview) : nullptr;
        };
        auto check = [&] { return print.try_validate(nullptr, nullptr, nullptr, false, lookup); };
        REQUIRE_FALSE(check().has_value());
        ready = true;
        const auto result = check();
        REQUIRE(result);
        const bool outside = std::getenv("TOWER_PREVIEW_EXPECT_OUTSIDE") != nullptr;
        REQUIRE((result->type == STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE) == outside);
        REQUIRE((print.validate().type == STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE) == outside);
        REQUIRE_FALSE(print.outside_bed_tower_preview());
        if (outside) {
            // The exclusion lies in the gap between two projected pieces, then under the brim.
            auto split = std::make_shared<WipeTowerPreview>();
            split->source = WipeTowerPreview::Source::Actual;
            split->size = Vec3d(10., 2., 1.);
            split->tower_mesh = make_cube(2., 2., 1.);
            split->brim_mesh = make_cube(2., 2., 0.2);
            split->brim_mesh.translate(8.f, 0.f, 0.f);
            auto trial = config;
            auto check_split = [&] {
                print.apply(model, trial);
                return print.try_validate(nullptr, nullptr, nullptr, false,
                    [&](WipeTowerPreviewInput) { return split; }).value().type;
            };
            trial.set_deserialize_strict({{"bed_exclude_area", "104x255,106x255,106x257,104x257"}});
            REQUIRE(check_split() != STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
            trial.set_deserialize_strict({{"bed_exclude_area", "108x255,110x255,110x257,108x257"}});
            REQUIRE(check_split() == STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
            print.apply(model, config);
        }
    }
    // Exercise the independent sliced-geometry check even when preflight rejects the estimate.
    print.process();
    REQUIRE(print.is_step_done(psWipeTower));
    if (std::getenv("TOWER_PREVIEW_EXPECT_OUTSIDE")) {
        const char* output = std::getenv("TOWER_PREVIEW_OUTPUT");
        REQUIRE(output != nullptr);
        REQUIRE_THROWS_AS(print.export_gcode(std::string(output) + ".gcode", nullptr), SlicingError);
        REQUIRE_FALSE(print.is_step_done(psGCodeExport));
        plate.set_print(&print);
        const auto rejected = plate.outside_bed_tower_preview(config);
        REQUIRE(rejected);
        REQUIRE_FALSE(rejected->tower_mesh.empty());
        std::cout << "Prepare estimated size (mm): " << preview.size.transpose()
                  << "; rejected sliced size (mm): " << rejected->size.transpose() << '\n';
        const Vec2d anchor(print.config().wipe_tower_x.get_at(0), print.config().wipe_tower_y.get_at(0));
        const double angle = print.config().wipe_tower_rotation_angle.value;
        const auto footprint = rejected->footprint(angle, anchor);
        const auto bed = Polygon::new_scale(print.config().printable_area.values);
        REQUIRE_FALSE(diff(footprint, bed).empty());
        REQUIRE(plate.estimate_wipe_tower_polygon(config, 0).poly.contour.points == footprint.points);

        if (print.uses_multi_diameter_execution()) {
            // At this position the measured tower fits but the original estimate crosses Y=260.
            config.set_key_value("wipe_tower_y", new ConfigOptionFloats({218.}));
            print.apply(model, config);
            REQUIRE_FALSE(diff(preview.footprint(angle, {anchor.x(), 218.}), bed).empty());
            REQUIRE(diff(rejected->footprint(angle, {anchor.x(), 218.}), bed).empty());
            REQUIRE(print.validate().type != STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE);
        }

        // The interior benchmark uses the same job with the tower moved to Y=30.
        config.set_key_value("wipe_tower_y", new ConfigOptionFloats({30.}));
        print.apply(model, config);
        REQUIRE(plate.outside_bed_tower_preview(config) == rejected);
        const auto moved = plate.estimate_wipe_tower_polygon(config, 0).poly.contour;
        REQUIRE(moved.points == rejected->footprint(angle, {anchor.x(), 30.}).points);
        REQUIRE(diff(moved, bed).empty());
        SECTION("Tower size changes invalidate the measured preview") {
            config.set_key_value("prime_tower_corner_rib_length", new ConfigOptionFloat(print.config().prime_tower_corner_rib_length.value + 2.));
            REQUIRE_FALSE(plate.outside_bed_tower_preview(config));
            print.apply(model, config);
            REQUIRE_FALSE(print.outside_bed_tower_preview());
        }
        if (print.uses_multi_diameter_execution()) {
            SECTION("Moving the tower after rejection reuses geometry and checks the new position") {
                bool planned_walls = false, planned_tower = false;
                const auto export_plate = [&](bool use_cache = false) {
                    print.process(nullptr, use_cache);
                    planned_walls = planned_tower = false;
                    print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
                        if (status.text == "Generating walls") planned_walls = true;
                        if (status.text == "Planning wipe tower") planned_tower = true;
                    });
                    ScopeGuard reset_callback([&] { print.set_status_silent(); });
                    print.export_gcode(std::string(output) + ".gcode", nullptr);
                };
                REQUIRE_NOTHROW(export_plate());
                CHECK_FALSE(planned_walls);
                CHECK(planned_tower);
                REQUIRE(print.sliced_execution_tower_preview());

                // A successful export can also be reused; a newly invalid pose must still fail.
                config.set_key_value("wipe_tower_x", new ConfigOptionFloats({-300.}));
                config.set_key_value("wipe_tower_rotation_angle", new ConfigOptionFloat(90.));
                print.apply(model, config);
                REQUIRE_THROWS_AS(export_plate(true), SlicingError);
                CHECK_FALSE(planned_walls);
                CHECK(planned_tower);
                REQUIRE(print.outside_bed_tower_preview());

                auto *instance = model.objects.back()->instances.front();
                instance->set_offset(instance->get_offset() + Vec3d(1., 0., 0.));
                print.apply(model, config);
                REQUIRE_THROWS_AS(export_plate(), SlicingError);
                CHECK(planned_walls);
                CHECK(planned_tower);
            }
        }
        return;
    }
    if (print.uses_multi_diameter_execution()) {
        const char* output = std::getenv("TOWER_PREVIEW_OUTPUT");
        REQUIRE(output != nullptr);
        REQUIRE_FALSE(print.sliced_execution_tower_preview());
        print.export_gcode(std::string(output) + ".gcode", nullptr);
        const auto actual = print.sliced_execution_tower_preview();
        REQUIRE(actual);
        plate.set_print(&print);
        plate.update_slice_result_valid_state(true);
        REQUIRE(plate.can_reuse_wipe_tower_preview(config));
        if (std::getenv("TOWER_PREVIEW_EXPECT_EMPTY")) {
            REQUIRE(actual->tower_mesh.empty());
            REQUIRE(actual->brim_mesh.empty());
            REQUIRE(plate.estimate_wipe_tower_polygon(config, 0).poly.contour.empty());
            return;
        }
        REQUIRE_FALSE(actual->tower_mesh.empty());
        if (const char* mesh_path = std::getenv("TOWER_PREVIEW_MESH_OUTPUT")) {
            auto mesh = actual->tower_mesh;
            REQUIRE(store_stl(mesh_path, &mesh, true));
        }
        REQUIRE(actual->brim_mesh.empty() == (actual->brim_width == 0.));
        const Vec2d anchor(print.config().wipe_tower_x.get_at(0), print.config().wipe_tower_y.get_at(0));
        const double angle = print.config().wipe_tower_rotation_angle.value;
        const auto footprint = actual->footprint(angle, anchor);
        const auto arranged = plate.estimate_wipe_tower_polygon(config, 0);
        REQUIRE(footprint.points == arranged.poly.contour.points);
        const auto before = get_extents(preview.footprint(angle, anchor));
        const auto after = get_extents(footprint);
        std::cout << "Prepare estimated XY: " << unscale(before.min).transpose() << " -> " << unscale(before.max).transpose() << '\n'
                  << "Prepare sliced XY: " << unscale(after.min).transpose() << " -> " << unscale(after.max).transpose() << '\n';
        config.set_key_value("prime_tower_corner_rib_length", new ConfigOptionFloat(print.config().prime_tower_corner_rib_length.value + 2.));
        REQUIRE_FALSE(plate.can_reuse_wipe_tower_preview(config));
        print.apply(model, config);
        REQUIRE_FALSE(print.sliced_execution_tower_preview());
        print.set_gcode_file_ready();
        REQUIRE(print.is_step_done(psGCodeExport));
        REQUIRE_FALSE(print.sliced_execution_tower_preview());
        return;
    }
    REQUIRE(print.wipe_tower_data().wipe_tower_mesh_data.has_value());
    const auto& real = *print.wipe_tower_data().wipe_tower_mesh_data;
    auto actual = real.real_wipe_tower_mesh;
    actual.merge(real.real_brim_mesh);
    auto predicted = preview.tower_mesh;
    predicted.merge(preview.brim_mesh);
    const auto a = actual.bounding_box();
    const auto p = predicted.bounding_box();
    std::cout << "Tower predicted local XY: " << p.min.head<2>().transpose() << " -> " << p.max.head<2>().transpose() << '\n'
              << "Tower actual local XY: " << a.min.head<2>().transpose() << " -> " << a.max.head<2>().transpose() << '\n'
              << "Tower saved XY: " << print.config().wipe_tower_x.get_at(0) << ", " << print.config().wipe_tower_y.get_at(0) << '\n';
    if (const char* output = std::getenv("TOWER_PREVIEW_OUTPUT")) {
        store_stl((std::string(output) + "-predicted.stl").c_str(), &predicted, true);
        store_stl((std::string(output) + "-actual.stl").c_str(), &actual, true);
    }
    REQUIRE(print.config().wipe_tower_x.get_at(0) == Approx(config.option<ConfigOptionFloats>("wipe_tower_x")->get_at(0)));
    REQUIRE(print.config().wipe_tower_y.get_at(0) == Approx(config.option<ConfigOptionFloats>("wipe_tower_y")->get_at(0)));
    std::cout << "Tower predicted/actual height: " << p.max.z() << " / " << a.max.z() << '\n';
    REQUIRE(std::abs(a.max.z() - p.max.z()) < 0.25);
    REQUIRE((a.min.head<2>() - p.min.head<2>()).norm() < 0.1);
    REQUIRE((a.max.head<2>() - p.max.head<2>()).norm() < 0.1);
}
#endif

TEST_CASE("Stabilizing cone preview narrows at intermediate heights", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCone;
    config.prime_volume.value = 45.;
    config.prime_tower_enable_framework.value = false;
    config.wipe_tower_cone_angle.value = 30.;
    config.wipe_tower_no_sparse_layers.value = false;
    const auto preview = Print::estimate_wipe_tower_preview(config, 2, 0.2, 80.);
    REQUIRE_FALSE(preview.tower_mesh.empty());
    BoundingBoxf3 bottom, middle;
    for (const Vec3f& vertex : preview.tower_mesh.its.vertices) {
        if (vertex.z() < 0.21f) bottom.merge(vertex.cast<double>());
        if (vertex.z() > 35.f && vertex.z() < 45.f) middle.merge(vertex.cast<double>());
    }
    REQUIRE(middle.defined);
    REQUIRE(bottom.size().y() > middle.size().y() + 5.);
}

TEST_CASE("Tower preview survives repeated width edits", "[PrimeTower][TowerPreview]")
{
    auto config = tower_preview_config();
    config.prime_volume.value = 45.;
    config.prime_tower_enhance_type.value = PrimeTowerEnhanceType::pteCone;
    config.prime_tower_enable_framework.value = false;
    config.wipe_tower_cone_angle.value = 30.;
    for (double width : {40., 20., 10., 60., 20., 40.}) {
        CAPTURE(width);
        config.prime_tower_width.value = width;
        const auto preview = Print::estimate_wipe_tower_preview(config, 2, 0.2, 27.);
        REQUIRE_FALSE(preview.tower_mesh.empty());
        REQUIRE_FALSE(preview.footprint().empty());
        REQUIRE(preview.size.x() == Approx(width).margin(0.5));
    }
}
