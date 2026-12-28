#include <catch2/catch.hpp>
#include <boost/filesystem.hpp>
#include <limits>
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/Thread.hpp"

using namespace Slic3r;

TEST_CASE("Retired inner-wall selectors are silently ignored by config readers", "[Config][InnerWallFilamentRemoved]")
{
    const auto rule = GENERATE(ForwardCompatibilitySubstitutionRule::Disable, ForwardCompatibilitySubstitutionRule::Enable);
    const std::string value = GENERATE("4", "invalid-legacy-value");
    ConfigSubstitutionContext context{rule};
    DynamicPrintConfig config;
    CHECK(print_config_def.get("inner_wall_filament") == nullptr);
    CHECK_FALSE(DynamicPrintConfig::full_print_config().has("inner_wall_filament"));
    REQUIRE_NOTHROW(config.set_deserialize("inner_wall_filament", value, context));
    CHECK_FALSE(config.has("inner_wall_filament"));
    CHECK(context.unrecogized_keys.empty());
    CHECK(context.substitutions.empty());

    REQUIRE_NOTHROW(config.set_deserialize("different_settings_to_system",
        "wall_filament;inner_wall_filament;sparse_infill_filament", context));
    const std::string overrides = config.opt_serialize("different_settings_to_system");
    CHECK(overrides.find("inner_wall_filament") == std::string::npos);
    CHECK(overrides.find("wall_filament") != std::string::npos);
    CHECK(overrides.find("sparse_infill_filament") != std::string::npos);
    CHECK(context.unrecogized_keys.empty());

    LegacyProjectRecovery recovery{true};
    REQUIRE(read_legacy_project_setting(config, "inner_wall_filament", value, context, recovery));
    REQUIRE(read_legacy_project_setting(config, "inner_wall_filament", value, context, recovery, true));
    CHECK_FALSE(config.has("inner_wall_filament"));
    CHECK(recovery.skipped.empty());
    CHECK(context.unrecogized_keys.empty());
    CHECK(context.substitutions.empty());
}

TEST_CASE("Legacy K3 project recovery keeps valid preset overrides and slot ownership", "[Config][19210]")
{
    DynamicPrintConfig printer, project, target, embedded;
    printer.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.6, 0.8});
    project.set_key_value("filament_settings_id", new ConfigOptionStrings{"PLA", "PLA", "PETG", "PLA", "PLA"});
    project.set_key_value("filament_map", new ConfigOptionInts{1, 2, 3, 2, 1});
    target.set_key_value("filament_nozzle_types", new ConfigOptionStrings{"Direct Drive Standard"});
    target.set_key_value("filament_long_retractions_when_cut", new ConfigOptionBoolsNullable{true});
    target.set_key_value("filament_retraction_length", new ConfigOptionFloatsNullable{0.5});
    target.set_key_value("nozzle_temperature", new ConfigOptionInts{230});
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    LegacyProjectRecovery recovery{true};
    const auto restore = [&](size_t slot) {
        DynamicPrintConfig result = target;
        apply_legacy_k3_preset_values(result, embedded, NozzleParameterTable::Filament, project, printer, slot, {}, true,
                                      LegacyK3PresetSource::EmbeddedPreset, &recovery);
        apply_legacy_k3_preset_values(result, project, NozzleParameterTable::Filament, project, printer, slot, {}, true);
        return result;
    };

    SECTION("A detached preset without selectors can share identical rows, including nil") {
        REQUIRE(read_legacy_project_setting(embedded, "filament_long_retractions_when_cut", "nil,nil,nil,nil", context, recovery));
        REQUIRE(read_legacy_project_setting(embedded, "filament_retraction_length", "0.8,0.8,0.8,0.8", context, recovery));
        const auto result = restore(1);
        CHECK(recovery.skipped.empty());
        CHECK(result.option("filament_long_retractions_when_cut")->is_nil());
        CHECK(result.option("filament_retraction_length")->serialize() == "0.8");
    }
    SECTION("Ambiguous overrides retain the baseline and a valid aggregate still wins") {
        REQUIRE(read_legacy_project_setting(embedded, "filament_retraction_length", "0.9,0.8,0.7,0.6", context, recovery));
        CHECK(restore(1).option("filament_retraction_length")->serialize() == "0.5");
        REQUIRE(read_legacy_project_setting(project, "filament_retraction_length", "1,2,3,4,5", context, recovery));
        CHECK(restore(1).option("filament_retraction_length")->serialize() == "2");
        CHECK(restore(3).option("filament_retraction_length")->serialize() == "4");
        CHECK(recovery.skipped.count("filament_retraction_length") == 1);
    }
    SECTION("One bad cell keeps its embedded value without shifting the other slots") {
        REQUIRE(read_legacy_project_setting(embedded, "nozzle_temperature", "245", context, recovery));
        REQUIRE(read_legacy_project_setting(project, "nozzle_temperature", "214,215,invalid,217,218", context, recovery));
        CHECK(restore(0).opt_int("nozzle_temperature", 0u) == 214);
        CHECK(restore(2).opt_int("nozzle_temperature", 0u) == 245);
        CHECK(recovery.skipped.at("nozzle_temperature") == std::set<size_t>{3});
        CHECK(restore(3).opt_int("nozzle_temperature", 0u) == 217);
    }
    SECTION("Hardware identities, mapping and material restrictions stay strict") {
        for (const char *key : {"nozzle_diameter", "filament_map", "filament_self_index", "filament_nozzle_variant",
                                "filament_type", "filament_extruder_compatibility", "filament_allowed_nozzle_variants"})
            CHECK_FALSE(can_recover_legacy_project_setting(key));
        project.set_key_value("filament_map", new ConfigOptionInts{1, 2, 9, 2, 1});
        CHECK_THROWS_AS(restore(2), ConfigurationError);
    }
}

TEST_CASE("Repeated K3 custom presets inherit missing cells from their parent, not a previous slot", "[Config][19210]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                        ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    const Preset *parent = bundle.filaments.find_preset_baseline("Hyper PLA @Creality K3 0.4 nozzle");
    REQUIRE(parent != nullptr);
    const int inherited = parent->config.opt_int("nozzle_temperature", 0u);
    Preset custom(Preset::TYPE_FILAMENT, "My legacy PLA");
    custom.is_project_embedded = true;
    custom.config.opt_string("inherits", true) = "Hyper PLA @Creality F039";
    DynamicPrintConfig project;
    project.opt_string("printer_model", true) = "Creality F039";
    project.opt_string("printer_settings_id", true) = "Creality F039";
    project.opt_string("print_settings_id", true) = "0.20mm Standard @Creality F039";
    project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.4, 0.4});
    project.set_key_value("filament_settings_id", new ConfigOptionStrings{custom.name, custom.name});
    project.set_key_value("filament_map", new ConfigOptionInts{1, 1});
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    LegacyProjectRecovery recovery{true};
    REQUIRE(read_legacy_project_setting(project, "nozzle_temperature", std::to_string(inherited - 4) + ",invalid", context, recovery));
    recover_legacy_k3_filament_map(project, {"1", "9"}, recovery);
    REQUIRE(bundle.restore_legacy_k3_project("shared.3mf", project, Semver(), {&custom}));
    CHECK_FALSE(bundle.m_project_filament_mapping_pending);
    CHECK(bundle.project_config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 2});
    const auto saved = bundle.full_config_secure(PresetBundle::ConfigPurpose::Project);
    CHECK(saved.option<ConfigOptionInts>("nozzle_temperature")->values == std::vector<int>{inherited - 4, inherited});
}

TEST_CASE("Anonymous F039 filament keeps its slot without importing detached overrides", "[Config][19210]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                        ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    Preset detached(Preset::TYPE_FILAMENT, "(.3mf)");
    detached.is_project_embedded = true;
    detached.config.set_key_value("nozzle_temperature", new ConfigOptionInts{250});
    DynamicPrintConfig project;
    project.opt_string("printer_model", true) = "Creality F039";
    project.opt_string("printer_settings_id", true) = "Creality F039";
    project.opt_string("print_settings_id", true) = "0.20mm Standard @Creality F039";
    project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.4, 0.4});
    const std::string pla = "Hyper PLA @Creality F039 0.4 nozzle";
    project.set_key_value("filament_settings_id", new ConfigOptionStrings{
        pla, "CR-PETG @Creality F039 0.4 nozzle", pla, pla, detached.name});
    project.set_key_value("filament_ids", new ConfigOptionStrings{"01001", "06001", "01001", "01001", ""});
    project.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "PETG", "PLA", "PLA", "PLA"});
    LegacyProjectRecovery recovery{true};
    auto result = bundle.prepare_legacy_k3_project("anonymous.3mf", project, Semver(), {&detached}, nullptr, {}, &recovery);
    REQUIRE(result->filament_presets.size() == 5);
    CHECK(result->filament_presets[4] == result->filament_presets[0]);
    CHECK(result->filament_presets[1] != result->filament_presets[0]);
    CHECK(recovery.skipped.at("filament_settings_id") == std::set<size_t>{5});
    project.option<ConfigOptionStrings>("filament_type")->values[4] = "ABS";
    CHECK_THROWS_AS(bundle.prepare_legacy_k3_project("anonymous.3mf", project, Semver(), {&detached}, nullptr, {}), ConfigurationError);
}

TEST_CASE("Legacy K3 invalid process values only remove their own override", "[Config][19210]")
{
    DynamicPrintConfig local, printer, process;
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    LegacyProjectRecovery recovery{true};
    printer.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.6, 0.8});
    process.set_key_value("print_nozzle_types", new ConfigOptionStrings{"Direct Drive Standard"});
    REQUIRE(read_legacy_project_setting(local, "wall_loops", "5", context, recovery, true));
    CHECK_FALSE(read_legacy_project_setting(local, "wall_loops", "2bad", context, recovery, true));
    CHECK_FALSE(read_legacy_project_setting(local, "top_shell_layers", "-1", context, recovery, true));
    CHECK_FALSE(read_legacy_project_setting(local, "sparse_infill_pattern", "obsolete_pattern", context, recovery, true));
    REQUIRE(read_legacy_project_setting(local, "bottom_shell_layers", "3,3,3,3", context, recovery, true));
    CHECK_FALSE(read_legacy_project_setting(local, "bottom_shell_layers", "1,2,3,4", context, recovery, true));
    REQUIRE(read_legacy_project_setting(local, "outer_wall_speed", "180,200", context, recovery, true));
    const auto result = migrate_legacy_k3_local_process(local, printer, printer, process, true, {}, &recovery);
    CHECK(recovery.skipped.count("outer_wall_speed") == 1);
    CHECK(result.opt_int("wall_loops") == 5);
    CHECK_FALSE(result.has("top_shell_layers"));
    CHECK_FALSE(result.has("sparse_infill_pattern"));
    CHECK(result.opt_int("bottom_shell_layers") == 3);
    CHECK_FALSE(result.has("outer_wall_speed"));
    CHECK_FALSE(result.has("print_nozzle_types"));
}

TEST_CASE("Legacy K3 distinguishes damaged local rows from explicit inheritance", "[Config][19210]")
{
    DynamicPrintConfig local, printer, process;
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    LegacyProjectRecovery recovery{true};
    printer.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4});
    process.set_key_value("print_nozzle_types", new ConfigOptionStrings{"Direct Drive Standard"});
    const auto migrate = [&](const LegacyK3ChooseLocalValue &choose) {
        const DynamicPrintConfig copy(local);
        return migrate_legacy_k3_local_process(copy, printer, printer, process, false, choose, &recovery);
    };

    REQUIRE(read_legacy_project_setting(local, "outer_wall_speed", "broken,200", context, recovery, true));
    CHECK(migrate({}).opt_float("outer_wall_speed") == Approx(200.));
    CHECK(recovery.skipped.at("outer_wall_speed") == std::set<size_t>{1});

    REQUIRE(read_legacy_project_setting(local, "outer_wall_speed", "nil,200", context, recovery, true));
    CHECK_THROWS_AS(migrate({}), ConfigurationError);
    const auto inherited = migrate([](const LegacyK3LocalConflict &conflict) {
        REQUIRE(conflict.candidates.size() == 2);
        CHECK(conflict.candidates.front().inherited);
        return size_t{0};
    });
    CHECK_FALSE(inherited.has("outer_wall_speed"));
    CHECK_FALSE(inherited.has("print_nozzle_types"));
}

TEST_CASE("Legacy names and their override markers use the same conversion", "[Config][19210]")
{
    DynamicPrintConfig config;
    LegacyProjectRecovery recovery;
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    REQUIRE(read_legacy_project_setting(config, "gcode_flavor_test", "right_below", context, recovery));
    REQUIRE(read_legacy_project_setting(config, "different_settings_to_system", "gcode_flavor_test;perimeter_feed_rate", context, recovery));
    CHECK(config.opt_serialize("prime_tower_position_type") == "Right Below");
    CHECK(config.option<ConfigOptionStrings>("different_settings_to_system")->values ==
          std::vector<std::string>{"prime_tower_position_type", "inner_wall_speed"});
}

TEST_CASE("Ordinary Creality projects retain valid slots and report only skipped settings", "[Config][19210]")
{
    DynamicPrintConfig project;
    LegacyProjectRecovery recovery;
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    REQUIRE(read_legacy_project_setting(project, "wall_loops", "4", context, recovery));
    CHECK_FALSE(read_legacy_project_setting(project, "wall_loops", "invalid", context, recovery));
    CHECK_FALSE(read_legacy_project_setting(project, "wall_loops", "-2", context, recovery));
    CHECK(project.opt_int("wall_loops") == 4);
    CHECK(recovery.skipped.size() == 1);
    REQUIRE(read_legacy_project_setting(project, "nozzle_temperature", "211,bad,233", context, recovery));
    const auto *temps = project.option<ConfigOptionInts>("nozzle_temperature");
    REQUIRE(temps != nullptr);
    CHECK_FALSE(temps->nullable());
    const auto *defaults = print_config_def.get("nozzle_temperature")->get_default_value<ConfigOptionInts>();
    CHECK(temps->values == std::vector<int>{211, defaults->get_at(0), 233});
    CHECK(recovery.skipped.at("nozzle_temperature") == std::set<size_t>{2});
    project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4});
    project.set_key_value("different_settings_to_system", new ConfigOptionStrings{
        "top_shell_layers;outer_wall_speed;wall_loops", "nozzle_temperature", "nozzle_temperature;filament_flow_ratio",
        "nozzle_temperature", ""});
    REQUIRE(read_legacy_project_setting(project, "outer_wall_speed", "171,180", context, recovery));
    CHECK_FALSE(read_legacy_project_setting(project, "top_shell_layers", "broken", context, recovery));
    reconcile_legacy_project_overrides(project, 3, recovery);
    CHECK_FALSE(project.has("outer_wall_speed"));
    CHECK(project.option<ConfigOptionStrings>("different_settings_to_system")->values ==
          std::vector<std::string>{"wall_loops", "nozzle_temperature", "filament_flow_ratio", "nozzle_temperature", ""});
}

TEST_CASE("An edited first slot cannot overwrite the inherited temperature of another slot", "[Config][19210]")
{
    PresetBundle bundle;
    const std::string name = "Hyper PLA @Creality K2 Plus 0.4 nozzle";
    DynamicPrintConfig base(bundle.filaments.default_preset().config);
    base.option<ConfigOptionInts>("nozzle_temperature")->values = {220};
    bundle.filaments.load_preset("", name, base, false).is_system = true;
    DynamicPrintConfig project = DynamicPrintConfig::full_print_config();
    project.set_num_filaments(2);
    project.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFFFF", "#000000"};
    project.option<ConfigOptionStrings>("filament_settings_id", true)->values = {name, name};
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values =
        {"", "nozzle_temperature", "nozzle_temperature", ""};
    LegacyProjectRecovery recovery;
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Enable};
    REQUIRE(read_legacy_project_setting(project, "nozzle_temperature", "214,invalid", context, recovery));
    reconcile_legacy_project_overrides(project, 2, recovery);
    bundle.load_config_model("temperatures.3mf", project);
    REQUIRE(bundle.filament_presets.size() == 2);
    CHECK(bundle.filament_presets[0] != bundle.filament_presets[1]);
    CHECK(bundle.filament_presets[1] == name);
    CHECK(bundle.filaments.get_edited_preset().config.opt_int("nozzle_temperature", 0u) == 214);
    CHECK(bundle.filaments.find_preset_baseline(name)->config.opt_int("nozzle_temperature", 0u) == 220);
}

TEST_CASE("Damaged legacy K3 assignments retain original positions and material specification", "[Config][19210]")
{
    DynamicPrintConfig project;
    LegacyProjectRecovery recovery{true};
    project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.6});
    project.set_key_value("filament_settings_id", new ConfigOptionStrings{"PLA", "PETG", "PLA"});
    project.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmAutoForSaving));
    SECTION("Unknown assignment retains an independently saved diameter") {
        project.set_key_value("nozzle_variant_diameters", new ConfigOptionFloats{0.4, 0.6});
        project.set_key_value("nozzle_variant_extruder_ids", new ConfigOptionInts{1, 2});
        project.set_key_value("filament_nozzle_variant", new ConfigOptionInts{0, 1, 0});
        project.set_key_value("filament_extruder_variant", new ConfigOptionStrings(3, "Direct Drive Standard"));
        recover_legacy_k3_filament_map(project, {"1", "2old", "1"}, recovery);
        CHECK(project.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 0, 1});
        CHECK(project.option<ConfigOptionStrings>("filament_diameter_map")->values[1] == "0.6");
        CHECK(project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value == fmmAutoForSaving);
        CHECK(recovery.skipped.at("filament_map") == std::set<size_t>{2});
    }
    SECTION("A short flow table inherits missing positions without overwriting explicit Standard") {
        project.set_key_value("nozzle_volume_type", new ConfigOptionEnumsGeneric{nvtHighFlow, nvtTPUHighFlow});
        project.set_key_value("filament_volume_map", new ConfigOptionInts{int(nvtStandard)});
        recover_legacy_k3_filament_map(project, {"1", "2", "1"}, recovery);
        CHECK(project.option<ConfigOptionInts>("filament_volume_map")->values ==
              std::vector<int>{nvtStandard, nvtTPUHighFlow, nvtHighFlow});
    }
    SECTION("Missing flow follows the installed catalog selection, including shared positions") {
        project.set_key_value("nozzle_variant_ids", new ConfigOptionStrings{"A", "B", "C"});
        project.set_key_value("nozzle_variant_diameters", new ConfigOptionFloats{0.4, 0.6, 0.6});
        project.set_key_value("nozzle_variant_extruder_ids", new ConfigOptionInts{1, 2, 2});
        project.set_key_value("nozzle_variant_volume_types", new ConfigOptionEnumsGeneric{nvtStandard, nvtStandard, nvtTPUHighFlow});
        project.set_key_value("variant_index", new ConfigOptionInts{0, 1});
        recover_legacy_k3_filament_map(project, {"1", "2", "2"}, recovery);
        CHECK(project.option<ConfigOptionInts>("filament_volume_map")->values ==
              std::vector<int>{nvtStandard, nvtTPUHighFlow, nvtTPUHighFlow});
    }
    SECTION("A saved selector recovers both diameter and flow without a physical ID") {
        project.set_key_value("nozzle_variant_diameters", new ConfigOptionFloats{0.4, 0.6});
        project.set_key_value("nozzle_variant_extruder_ids", new ConfigOptionInts{1, 2});
        project.set_key_value("nozzle_variant_volume_types", new ConfigOptionEnumsGeneric{nvtStandard, nvtTPUHighFlow});
        project.set_key_value("filament_nozzle_variant", new ConfigOptionInts{0, 1, 0});
        project.set_key_value("filament_extruder_variant", new ConfigOptionStrings{
            "Direct Drive Standard", "Direct Drive TPU High Flow", "Direct Drive Standard"});
        recover_legacy_k3_filament_map(project, {"1", "0", "1"}, recovery);
        CHECK(project.option<ConfigOptionStrings>("filament_diameter_map")->values[1] == "0.6");
        CHECK(project.option<ConfigOptionInts>("filament_volume_map")->values[1] == int(nvtTPUHighFlow));
    }
    SECTION("Incomplete rows are padded in place and excess rows do not create new slots") {
        recover_legacy_k3_filament_map(project, {"2", "-1"}, recovery);
        CHECK(project.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{2, 0, 0});
        CHECK(recovery.skipped.at("filament_map") == std::set<size_t>{2, 3});
        recover_legacy_k3_filament_map(project, {"1", "2", "1", "2"}, recovery);
        CHECK(project.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 2, 1});
    }
    SECTION("A valid saved assignment remains unchanged") {
        recover_legacy_k3_filament_map(project, {"2", "1", "2"}, recovery);
        CHECK(recovery.skipped.empty());
        CHECK(project.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{2, 1, 2});
        CHECK(project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value == fmmAutoForSaving);
    }
}

TEST_CASE("K3 direct feed asks about distinct usable specifications per filament", "[Config][FilamentMap][19332]")
{
    using Action = DirectFeedGrouping;
    using Status = FilamentCompatibilityStatus;
    const std::vector<PhysicalNozzleSpec> rack {
        {PhysicalNozzleIndex{0}, 0.6, nvtStandard}, {PhysicalNozzleIndex{1}, 0.6, nvtStandard},
        {PhysicalNozzleIndex{2}, 0.6, nvtTPUHighFlow}};
    auto matrix = build_filament_compatibility_matrix({DynamicPrintConfig{}, DynamicPrintConfig{}}, rack);
    REQUIRE(matrix.results.size() == 2);
    REQUIRE(matrix.results[0].size() == 3);
    // PLA cannot use the TPU recipe. An idle TPU spool must not affect PLA.
    matrix.results[0][2].status = Status::InvalidConfiguration;
    CHECK(matrix.direct_feed_grouping(0, 0, {}) == Action::Ready);
    CHECK(matrix.direct_feed_grouping(0, 9, {}) == Action::Ready);
    CHECK(matrix.direct_feed_grouping(1, 1, {}) == Action::ChooseSpecification);
    CHECK_FALSE(matrix.needs_direct_feed_grouping({0, 1}, {}, {{0}}));
    CHECK(matrix.needs_direct_feed_grouping({0, 1}, {}, {{0}, {1}}));
    CHECK_FALSE(matrix.needs_direct_feed_grouping({}, {true, true, false}, {{0, 1}}));
    CHECK(matrix.direct_feed_grouping(1, 1, {true, true, false}) == Action::Ready);
    CHECK(matrix.direct_feed_grouping(0, 1, {false, false, true}) == Action::Unavailable);
    matrix.results[1][0].status = matrix.results[1][1].status = Status::Forbidden;
    CHECK(matrix.direct_feed_grouping(1, 0, {}) == Action::Ready);
    CHECK_FALSE(matrix.needs_direct_feed_grouping({1, 3}, {}, {{0, 1}}));
    matrix.results[1][2].status = Status::Warning;
    CHECK(matrix.direct_feed_grouping(1, 0, {}) == Action::ReviewRisk);
    CHECK(matrix.direct_feed_grouping(1, 3, {}) == Action::Ready);
    CHECK(matrix.remap_compatible_nozzles({1, 0}, {}, {}) == std::vector<int>{1, 0});
}

TEST_CASE("Legacy K3 mapping recovery uses the original specification before preset projection", "[Config][19332]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                        ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    DynamicPrintConfig project;
    project.opt_string("printer_model", true) = "Creality K3";
    project.opt_string("printer_settings_id", true) = "Creality K3 0.4 nozzle";
    project.opt_string("print_settings_id", true) = "0.20mm Standard @Creality K3 0.4 nozzle";
    project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.4, 0.8});
    project.set_key_value("support_filament_nozzle_mapping", new ConfigOptionBool(false));
    project.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmAutoForSaving));
    const std::string pla = "Hyper PLA @Creality K3 0.4 nozzle";
    project.set_key_value("filament_settings_id", new ConfigOptionStrings(4, pla));
    LegacyProjectRecovery recovery{true};
    auto restore = [&](const std::vector<std::string> &cells) {
        recover_legacy_k3_filament_map(project, cells, recovery);
        return bundle.prepare_legacy_k3_project("columns.3mf", project, Semver(), {}, nullptr, {}, &recovery);
    };

    SECTION("An old automatic placeholder preserves the 0.8 mm slot and its custom speed") {
        project.set_key_value("filament_max_volumetric_speed", new ConfigOptionFloats{23., 23., 23., 100.});
        const auto loaded = restore({"1"});
        REQUIRE(loaded);
        CHECK(has_independent_nozzle_mapping(loaded->printers.get_edited_preset().config));
        CHECK_FALSE(loaded->m_project_filament_mapping_pending);
        CHECK(recovery.skipped.count("filament_map") == 0);
        const auto &state = loaded->project_config;
        CHECK(state.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value == fmmAutoForSaving);
        CHECK(state.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 2, 3, 4});
        CHECK(state.option<ConfigOptionInts>("filament_map_2")->values == std::vector<int>{0, 1, 2, 3});
        CHECK(state.option<ConfigOptionStrings>("filament_diameter_map")->values ==
              std::vector<std::string>{"0.4", "0.4", "0.4", "0.8"});
        const auto runtime = loaded->full_config();
        CHECK(runtime.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values[3] == Approx(100.));
    }

    SECTION("An invalid assignment on a mixed rack without a known specification stays unresolved") {
        project.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        const auto loaded = restore({"1", "2", "3", "9"});
        REQUIRE(loaded);
        CHECK(loaded->m_project_filament_mapping_pending);
        CHECK(loaded->project_config.option<ConfigOptionInts>("filament_map")->values[3] == 0);
        CHECK(loaded->project_config.option<ConfigOptionStrings>("filament_diameter_map")->values[3].empty());
        CHECK(recovery.skipped.at("filament_map") == std::set<size_t>{4});
    }

    SECTION("Six materials can share four equivalent positions without a grouping prompt") {
        project.set_key_value("nozzle_diameter", new ConfigOptionFloats(4, 0.4));
        project.set_key_value("filament_settings_id", new ConfigOptionStrings(6, pla));
        const auto loaded = restore({"1"});
        REQUIRE(loaded);
        CHECK_FALSE(loaded->m_project_filament_mapping_pending);
        const auto &mapping = loaded->project_config.option<ConfigOptionInts>("filament_map")->values;
        REQUIRE(mapping.size() == 6);
        CHECK(validate_complete_filament_map(mapping, 6, 4).empty());
        CHECK(recovery.skipped.count("filament_map") == 0);
    }

    SECTION("A complete shared assignment survives the obsolete capability flag") {
        project.set_key_value("nozzle_diameter", new ConfigOptionFloats(4, 0.4));
        const auto loaded = restore({"1", "2", "1", "1"});
        REQUIRE(loaded);
        loaded->sync_project_filament_mapping_mode();
        CHECK(loaded->project_config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 2, 1, 1});
    }

    SECTION("A damaged ID with one matching specification preserves all other slots") {
        project.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        project.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4, 0.6, 0.8});
        project.set_key_value("filament_settings_id", new ConfigOptionStrings(5, pla));
        project.set_key_value("nozzle_variant_diameters", new ConfigOptionFloats{0.4, 0.6});
        project.set_key_value("nozzle_variant_extruder_ids", new ConfigOptionInts{1, 3});
        project.set_key_value("filament_nozzle_variant", new ConfigOptionInts{0, 0, 1, 0, 0});
        project.set_key_value("filament_extruder_variant", new ConfigOptionStrings(5, "Direct Drive Standard"));
        const auto loaded = restore({"1", "2", "9", "2", "1"});
        REQUIRE(loaded);
        CHECK_FALSE(loaded->m_project_filament_mapping_pending);
        CHECK(recovery.skipped.count("filament_map") == 0);
        CHECK(loaded->project_config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 2, 3, 2, 1});
    }
}

TEST_CASE("Process option comparison shares row matches only within one preset comparison", "[Config][NozzleParameterComparison]")
{
    DynamicPrintConfig reference, edited, printer;
    const std::string standard = "Direct Drive Standard";
    const std::string high = "Direct Drive High Flow";
    printer.option<ConfigOptionStrings>("printer_nozzle_types", true)->values = {standard, high};
    reference.option<ConfigOptionStrings>("print_nozzle_types", true)->values = {standard, high};
    edited.option<ConfigOptionStrings>("print_nozzle_types", true)->values = {high, standard};
    reference.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {40., 60.};
    edited.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {65., 40.};
    reference.option<ConfigOptionFloats>("support_speed", true)->values = {50.};
    edited.option<ConfigOptionFloats>("support_speed", true)->values = {50., 50.};
    const auto table = NozzleParameterTable::Process;
    std::vector<PresetVariantOptionDiff> differences;

    SECTION("Reordered rows and shared defaults preserve per-field reset markers") {
        const NozzleParameterComparison comparison(reference, printer, edited, printer, table);
        REQUIRE(comparison.valid());
        REQUIRE(comparison.compare("initial_layer_speed", differences));
        REQUIRE(differences.size() == 1);
        CHECK(differences.front().extruder_variant == high);
        CHECK(differences.front().edited_index == 0);
        CHECK(differences.front().reference_index == 1);
        REQUIRE(comparison.compare("support_speed", differences));
        CHECK(differences.empty());
    }
    SECTION("Missing matches and duplicate identities have distinct fallback paths") {
        auto &types = edited.option<ConfigOptionStrings>("print_nozzle_types")->values;
        types[1] = GENERATE("Bowden Standard", "Direct Drive High Flow");
        const NozzleParameterComparison comparison(reference, printer, edited, printer, table);
        CHECK(comparison.valid() == (types[1] != high));
        CHECK_FALSE(comparison.compare("initial_layer_speed", differences));
        CHECK(differences.empty());
    }
    SECTION("A serialization error does not escape or suppress comparisons of other keys") {
        edited.option<ConfigOptionFloats>("initial_layer_speed")->values[0] = std::numeric_limits<double>::infinity();
        const NozzleParameterComparison comparison(reference, printer, edited, printer, table);
        CHECK_FALSE(comparison.compare("initial_layer_speed", differences));
        CHECK(comparison.compare("support_speed", differences));
        CHECK(differences.empty());
    }
}

TEST_CASE("Compact machine mode values compare against both modes of each nozzle type", "[Config][NozzleParameterComparison]")
{
    DynamicPrintConfig saved, edited;
    saved.option<ConfigOptionStrings>("printer_nozzle_types", true)->values = {"Direct Drive Standard", "Direct Drive High Flow"};
    saved.option<ConfigOptionBool>("silent_mode", true)->value = true;
    saved.option<ConfigOptionFloats>("machine_max_speed_x", true)->values = {500., 250.};
    edited = saved;
    edited.option<ConfigOptionFloats>("machine_max_speed_x")->values = {500., 250., 500., 200.};
    std::vector<PresetVariantOptionDiff> differences;
    REQUIRE(compare_nozzle_parameter_option_by_identity(saved, saved, edited, edited,
        NozzleParameterTable::Printer, "machine_max_speed_x", differences));
    REQUIRE(differences.size() == 1);
    CHECK(differences.front().reference_index == 1);
    CHECK(differences.front().edited_index == 3);
}

TEST_CASE("K3 projects restore newly introduced settings using registered defaults", "[Config][K3ProjectDefaults]")
{
    PresetBundle author;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    author.set_is_validation_mode(true);
    author.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                        ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    auto select = [](PresetCollection &collection, const std::string &name) {
        Preset *preset = collection.find_preset(name, false, true);
        REQUIRE(preset != nullptr);
        preset->is_visible = true;
        collection.select_preset_by_name(name, true);
        REQUIRE(collection.get_selected_preset_name() == name);
    };
    select(author.printers, "Creality K3 0.4 nozzle");
    select(author.prints, "0.20mm Standard @Creality K3 0.4 nozzle");
    author.set_num_filaments(2, "#FFFFFF");
    author.filament_presets = {"Generic PLA @Creality K3 0.4 nozzle", "Hyper PLA @Creality K3 0.4 nozzle"};
    select(author.filaments, author.filament_presets.front());
    author.project_config.option<ConfigOptionStrings>("filament_diameter_map", true)->values = {"0.4", "0.4"};
    author.project_config.option<ConfigOptionInts>("filament_map", true)->values = {1, 2};
    author.project_config.option<ConfigOptionInts>("filament_volume_map", true)->values = {0, 0};

    const auto purpose = PresetBundle::ConfigPurpose::Project;
    auto project = author.full_config_secure(purpose);
    auto embedded = author.get_current_project_embedded_presets();
    std::vector<std::unique_ptr<Preset>> owned;
    for (Preset *preset : embedded)
        owned.emplace_back(preset);
    auto erase_from_archive = [&](const char *key) {
        REQUIRE(project.has(key));
        project.erase(key);
        for (Preset *preset : embedded)
            preset->config.erase(key);
    };
    PresetBundle reopened;
    auto restore = [&] { reopened.restore_nozzle_type_project("defaults.3mf", project, Semver(), embedded); };
    const char *speed = "vertical_shell_speed";
    const char *flow = "filament_max_volumetric_speed";
    const char *flush = "filament_pre_flush_volume";

    SECTION("A missing physical ID alone does not mean a pending material substitution") {
        project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
        project.option<ConfigOptionInts>("filament_map")->values = {1, 0};
        restore();
        CHECK_FALSE(reopened.m_project_filament_mapping_pending);
        CHECK(reopened.project_config.option<ConfigOptionInts>("filament_map")->values[1] > 0);
    }
    SECTION("Refresh cannot accept an imported diameter change or a TPU substitution") {
        DynamicPrintConfig source, target;
        source.set_key_value("filament_settings_id", new ConfigOptionStrings{"Foreign PLA", "Foreign TPU", "Foreign PLA"});
        source.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "TPU", "PLA"});
        source.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", "0.4", "0.4"});
        target.opt_string("printer_settings_id", true) = author.printers.get_selected_preset_name();
        target.opt_string("print_settings_id", true) = author.prints.get_selected_preset_name();
        std::vector<size_t> pending;
        const auto converted = author.prepare_foreign_nozzle_project(source, target, pending);
        REQUIRE(converted);
        CHECK(pending == std::vector<size_t>{0, 1});
        converted->synchronize_nozzle_type_preset_sources();
        converted->revalidate_nozzle_printer_switch_mapping();
        const auto &state = converted->project_config;
        CHECK(state.option<ConfigOptionStrings>("filament_diameter_map")->values[0] == "0.2");
        CHECK(state.option<ConfigOptionInts>("filament_map")->values[0] == 0);
        CHECK(state.option<ConfigOptionInts>("filament_map")->values[1] == 0);
        CHECK(state.option<ConfigOptionInts>("filament_map")->values[2] > 0);
        REQUIRE(state.has("filament_replacement_pending"));
        CHECK(state.option<ConfigOptionBools>("filament_replacement_pending")->values == std::vector<unsigned char>{1, 1, 0});
    }
    SECTION("A return from a single-diameter printer restores only unambiguous sibling recipes") {
        const std::string base = "Hyper PLA @Creality K3 0.4 nozzle";
        const std::string large = "Hyper PLA @Creality K3 0.8 nozzle";
        author.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values =
            {0.4, 0.2, 0.6, 0.8};
        author.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = true;
        author.project_config.option<ConfigOptionStrings>("filament_diameter_map")->values = {"0.4", "0.8"};
        author.project_config.option<ConfigOptionInts>("filament_map")->values = {1, 4};
        author.project_config.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFF00", "#0080FF"};
        author.project_config.option<ConfigOptionStrings>("filament_multi_colour", true)->values = {"#FFFF00", "#0080FF"};
        author.project_config.option<ConfigOptionStrings>("filament_colour_type", true)->values = {"1", "1"};
        author.filament_presets = {base, large};
        select(author.filaments, base);
        author.cache_nozzle_printer_switch_state();
        author.reset_project_nozzle_state_for_printer_switch();
        author.filament_presets[1] = base;
        std::string expected = base, diameter = "0.4";
        int nozzle = 1;
        SECTION("The same spool passed through the base recipe") {
            expected = large;
            diameter = "0.8";
            nozzle = 4;
        }
        SECTION("The user replaced the material") {
            author.filament_presets[1] = expected = "CR-PLA @Creality K3 0.4 nozzle";
        }
        SECTION("The user selected another diameter") {
            author.filament_presets[1] = expected = "Hyper PLA @Creality K3 0.6 nozzle";
            author.project_config.option<ConfigOptionStrings>("filament_diameter_map")->values[1] = diameter = "0.6";
            nozzle = 3;
        }
        SECTION("The slot colour changed") {
            author.project_config.option<ConfigOptionStrings>("filament_colour")->values[1] = "#FF0000";
        }
        SECTION("Two base recipes with the same colour are ambiguous") {
            author.project_config.option<ConfigOptionStrings>("filament_colour")->values[0] = "#0080FF";
            author.project_config.option<ConfigOptionStrings>("filament_multi_colour")->values[0] = "#0080FF";
        }
        REQUIRE(author.restore_nozzle_printer_switch_state(false));
        CHECK(author.filament_presets[1] == expected);
        CHECK(author.project_config.option<ConfigOptionStrings>("filament_diameter_map")->values[1] == diameter);
        CHECK(author.project_config.option<ConfigOptionInts>("filament_map")->values[1] == nozzle);
    }
    SECTION("Replacement markers follow matching materials on printer return and stop at a new project") {
        author.project_config.set_key_value("filament_replacement_pending", new ConfigOptionBools{true, true});
        author.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmManual;
        author.revalidate_nozzle_printer_switch_mapping();
        author.cache_nozzle_printer_switch_state();
        author.reset_project_nozzle_state_for_printer_switch();
        CHECK_FALSE(author.project_config.has("filament_replacement_pending"));
        author.filament_presets[0] = "CR-PLA @Creality K3 0.4 nozzle";
        select(author.filaments, author.filament_presets[0]);
        REQUIRE(author.restore_nozzle_printer_switch_state(false));
        REQUIRE(author.project_config.has("filament_replacement_pending"));
        CHECK(author.project_config.option<ConfigOptionBools>("filament_replacement_pending")->values ==
              std::vector<unsigned char>{0, 1});
        CHECK(author.m_project_filament_mapping_pending);
        author.reset_project_embedded_presets();
        CHECK_FALSE(author.project_config.has("filament_replacement_pending"));
    }
    SECTION("A pending diameter change is recognized when reopening an older typed project") {
        project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
        project.option<ConfigOptionInts>("filament_map")->values = {0, 2};
        project.option<ConfigOptionStrings>("filament_diameter_map")->values = {"0.2", "0.4"};
        restore();
        CHECK(reopened.m_project_filament_mapping_pending);
        CHECK(reopened.project_config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{0, 2});
        CHECK(reopened.project_config.option<ConfigOptionStrings>("filament_diameter_map")->values[0] == "0.2");
    }
    SECTION("An unconfirmed imported replacement survives a project round trip") {
        project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
        project.option<ConfigOptionInts>("filament_map")->values = {1, 0};
        project.set_key_value("filament_replacement_pending", new ConfigOptionBools{false, true});
        restore();
        CHECK(reopened.m_project_filament_mapping_pending);
        CHECK_FALSE(reopened.full_config().has("filament_replacement_pending"));
        const auto saved = reopened.full_config_secure(purpose);
        CHECK(saved.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 0});
        REQUIRE(saved.has("filament_replacement_pending"));
        CHECK(saved.option<ConfigOptionBools>("filament_replacement_pending")->values[1]);
        PresetBundle again;
        again.restore_nozzle_type_project("pending.3mf", saved, Semver(), embedded);
        CHECK(again.m_project_filament_mapping_pending);
        CHECK(again.project_config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 0});
    }
    SECTION("Opening a K3 project from K2 refreshes unselected filament choices without replacing project slots") {
        reopened = author;
        const std::string k2 = "Creality K2 0.4 nozzle";
        const std::string k3 = author.printers.get_selected_preset_name();
        select(reopened.printers, k2);
        select(reopened.prints, "0.20mm Standard @" + k2);
        reopened.filament_presets = {"Hyper PLA @" + k2};
        select(reopened.filaments, reopened.filament_presets.front());
        const auto compatible = [&](const std::string &printer) {
            const Preset *preset = reopened.filaments.find_preset_baseline("CR-PETG @" + printer);
            REQUIRE(preset != nullptr);
            return preset->is_compatible;
        };
        reopened.update_compatible(PresetSelectCompatibleType::Never);
        REQUIRE(compatible(k2));
        REQUIRE_FALSE(compatible(k3));

        restore();
        CHECK(reopened.printers.get_selected_preset_name() == k3);
        CHECK(compatible(k3));
        CHECK_FALSE(compatible(k2));
        CHECK(reopened.filament_presets == author.filament_presets);
        CHECK(*reopened.project_config.option("filament_colour") == *project.option("filament_colour"));
    }
    SECTION("Absent process, printer and filament settings use correctly shaped defaults") {
        for (const char *key : {speed, flow, flush, "filament_pre_flush_speed_ratio", "retraction_speed"})
            erase_from_archive(key);
        restore();
        const auto saved = reopened.full_config_secure(purpose);
        CHECK(saved.option<ConfigOptionFloatsOrPercentsNullable>(speed)->values ==
              std::vector<FloatOrPercent>{FloatOrPercent(80., true)});
        CHECK(saved.option<ConfigOptionFloats>("retraction_speed")->values ==
              author.printers.default_preset().config.option<ConfigOptionFloats>("retraction_speed")->values);
        CHECK(saved.option<ConfigOptionFloats>(flow)->values == std::vector<double>{2., 2.});
        CHECK(saved.option<ConfigOptionFloats>(flush)->values == std::vector<double>{0., 0.});
        CHECK(saved.option<ConfigOptionPercents>("filament_pre_flush_speed_ratio")->values == std::vector<double>{20., 20.});
    }
    SECTION("Explicit process zero and distinct values for each filament survive reopening") {
        project.option<ConfigOptionFloatsOrPercentsNullable>(speed)->values = {FloatOrPercent(0., false)};
        project.option<ConfigOptionFloats>(flow)->values = {8., 19.};
        project.option<ConfigOptionFloats>(flush)->values = {0., 12.};
        restore();
        const auto saved = reopened.full_config_secure(purpose);
        for (const char *key : {speed, flow, flush})
            CHECK(*saved.option(key) == *project.option(key));
    }
    SECTION("An inactive archived material can be selected later and reopened under its original name") {
        auto first = std::find_if(embedded.begin(), embedded.end(), [](const Preset *preset) {
            return preset->type == Preset::TYPE_FILAMENT;
        });
        REQUIRE(first != embedded.end());
        Preset spare(**first);
        spare.name = "Spare PLA";
        spare.config.option<ConfigOptionStrings>("filament_settings_id")->values = {spare.name};
        spare.config.erase(flow);
        spare.config.erase(flush);
        embedded.push_back(&spare);
        restore();
        const size_t preset_count = reopened.filaments.size();
        restore();
        REQUIRE(reopened.filaments.size() == preset_count);
        REQUIRE(reopened.filaments.find_preset_baseline(spare.name) != nullptr);
        reopened.set_filament_preset(1, spare.name);
        const auto saved = reopened.full_config_secure(purpose);
        REQUIRE(saved.option<ConfigOptionStrings>("filament_settings_id")->values.at(1) == spare.name);
        CHECK(saved.option<ConfigOptionFloats>(flow)->values.at(1) == 2.);
        CHECK(saved.option<ConfigOptionFloats>(flush)->values.at(1) == 0.);
    }
    SECTION("An archived process value cannot silently replace a missing project edit") {
        project.erase(speed);
        for (Preset *preset : embedded)
            if (preset->type == Preset::TYPE_PRINT)
                preset->config.set_key_value(speed, new ConfigOptionFloatsOrPercentsNullable{FloatOrPercent(65., true)});
        REQUIRE_THROWS_WITH(restore(), "Missing complete project parameter: vertical_shell_speed");
    }
    SECTION("A single legacy outer-wall cooling flag applies to every filament") {
        const char *key = "dont_slow_down_outer_wall";
        const unsigned char flag = GENERATE(0, 1);
        project.option<ConfigOptionBools>(key)->values = {flag};
        restore();
        const auto saved = reopened.full_config_secure(purpose);
        CHECK(saved.option<ConfigOptionBools>(key)->values == std::vector<unsigned char>{flag, flag});
    }
    SECTION("Per-filament outer-wall cooling flags survive reopening") {
        const char *key = "dont_slow_down_outer_wall";
        project.option<ConfigOptionBools>(key)->values = {1, 0};
        restore();
        const auto saved = reopened.full_config_secure(purpose);
        CHECK(*saved.option(key) == *project.option(key));
    }
    SECTION("An oversized outer-wall cooling column is invalid") {
        project.option<ConfigOptionBools>("dont_slow_down_outer_wall")->values = {1, 0, 1};
        REQUIRE_THROWS_WITH(restore(), "Invalid project material common parameter: dont_slow_down_outer_wall");
    }
    SECTION("A stored filament column must still contain every material row") {
        project.option<ConfigOptionFloats>(flow)->values = {8.};
        REQUIRE_THROWS_WITH(restore(), "Invalid type project filament parameter rows: filament_max_volumetric_speed");
    }
    SECTION("Loading a type-based project requires explicit diameter selections") {
        project.erase("filament_diameter_map");
        REQUIRE_THROWS_WITH(reopened.load_config_model("missing-targets.3mf", project),
                            "Missing nozzle project state: filament_diameter_map");
    }
    SECTION("The physical filament map cannot be defaulted") {
        project.erase("filament_map");
        REQUIRE_THROWS_WITH(restore(), "Missing nozzle project state: filament_map");
    }
    SECTION("Missing filament constraints cannot acquire unrestricted defaults") {
        erase_from_archive("filament_extruder_compatibility");
        erase_from_archive("filament_allowed_nozzle_variants");
        REQUIRE_THROWS_AS(restore(), ConfigurationError);
    }
}

TEST_CASE("Legacy project nozzle indices do not discard single-row overrides", "[Config][18082]")
{
    const bool filament = GENERATE(false, true);
    const auto type = filament ? Preset::TYPE_FILAMENT : Preset::TYPE_PRINT;
    const char* key = filament ? "filament_max_volumetric_speed" : "initial_layer_speed";
    const char* selector = filament ? "filament_nozzle_variant" : "print_nozzle_variant";
    DynamicPrintConfig source = DynamicPrintConfig::full_print_config();
    source.option<ConfigOptionInts>(selector, true)->values = {0};
    source.option<ConfigOptionFloats>(key)->values = {40.};
    DynamicPrintConfig project(source);
    project.option<ConfigOptionInts>(selector)->values = {2};
    project.option<ConfigOptionFloats>(key)->values = {41.};
    project.option<ConfigOptionFloats>("nozzle_diameter", true)->values = {0.6};
    project.option<ConfigOptionStrings>("nozzle_variant_ids", true)->values.clear();

    bool preserve = true;
    SECTION("Legacy single nozzle") {}
    SECTION("Structured nozzle identities must still match") {
        project.option<ConfigOptionStrings>("nozzle_variant_ids", true)->values = {"N06"};
        preserve = false;
    }
    SECTION("Unknown printer topology must not enable legacy fallback") {
        project.erase("nozzle_diameter");
        preserve = false;
    }
    SECTION("Multiple physical nozzles must not enable legacy fallback") {
        project.option<ConfigOptionFloats>("nozzle_diameter", true)->values = {0.4, 0.6};
        preserve = false;
    }
    SECTION("Flow type mismatch must still fall back") {
        project.option<ConfigOptionStrings>(filament ? "filament_extruder_variant" : "print_extruder_variant")->values = {"Direct Drive High Flow"};
        preserve = false;
    }
    DynamicPrintConfig target(project);
    restore_project_variant_overrides(type, target, project, source, {key, selector});
    REQUIRE(target.option<ConfigOptionFloats>(key)->values == std::vector<double>{preserve ? 41. : 40.});
    REQUIRE(target.option<ConfigOptionInts>(selector)->values == std::vector<int>{0});
}

TEST_CASE("A legacy project restores its own filament diameter selections", "[Config][18941]")
{
    PresetBundle bundle;
    DynamicPrintConfig project = DynamicPrintConfig::full_print_config();
    project.set_num_filaments(2);
    project.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFFFF", "#000000"};
    project.option<ConfigOptionStrings>("filament_settings_id", true)->values.assign(2, bundle.filaments.default_preset().name);
    project.option<ConfigOptionInts>("filament_map", true)->values = {1, 1};

    const char *targets = "filament_diameter_map";
    bundle.project_config.option<ConfigOptionStrings>(targets, true)->values = {"0.2", "0.8"};

    SECTION("An omitted selection clears the previous project's diameters") {
        project.erase(targets);
        bundle.load_config_model("single-nozzle.3mf", project);
        REQUIRE(bundle.project_config.option<ConfigOptionStrings>(targets)->empty());
        REQUIRE(bundle.full_config().option<ConfigOptionInts>("filament_map")->values == std::vector<int>{1, 1});
    }
    SECTION("An explicit selection remains subject to nozzle schema validation") {
        project.option<ConfigOptionStrings>(targets, true)->values = {"0.4", "0.6"};
        bundle.load_config_model("explicit-targets.3mf", project);
        REQUIRE(bundle.project_config.option<ConfigOptionStrings>(targets)->values == std::vector<std::string>{"0.4", "0.6"});
        REQUIRE_THROWS_AS(bundle.full_config(), ConfigurationError);
    }
}

TEST_CASE("External process import retains legacy project speed", "[Config][18082]")
{
    PresetBundle bundle;
    DynamicPrintConfig base(bundle.prints.default_preset().config);
    base.option<ConfigOptionFloats>("initial_layer_speed")->values = {40.};
    base.option<ConfigOptionInts>("print_nozzle_variant", true)->values = {0};
    auto& preset = bundle.prints.load_preset("", "K2 process", base, false);
    preset.is_system = true;
    DynamicPrintConfig project(base);
    project.option<ConfigOptionFloats>("nozzle_diameter", true)->values = {0.6};
    project.option<ConfigOptionInts>("print_nozzle_variant")->values = {2};
    project.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {41.};
    const bool inherited = GENERATE(false, true);
    project.option<ConfigOptionString>("inherits", true)->value = inherited ? "K2 process" : "";
    bundle.prints.load_external_preset("c2.3mf", "c2.3mf", inherited ? "custom" : "K2 process",
        project, {"initial_layer_speed"}, PresetCollection::LoadAndSelect::Always);
    REQUIRE(bundle.prints.get_edited_preset().config.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{41.});
    REQUIRE_FALSE(bundle.prints.get_edited_preset().config.has("nozzle_diameter"));
}

TEST_CASE("Equivalent project filament slots reuse one imported preset", "[Config][18462]")
{
    PresetBundle bundle;
    const std::string filament_name = "Hyper PLA @Creality K2 Plus 0.4 nozzle";
    DynamicPrintConfig system_config(bundle.filaments.default_preset().config);
    system_config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75};
    auto &system = bundle.filaments.load_preset("", filament_name, system_config, false);
    system.is_system = true;

    DynamicPrintConfig project = DynamicPrintConfig::full_print_config();
    project.set_num_filaments(2);
    project.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFFFF", "#000000"};
    project.option<ConfigOptionStrings>("filament_settings_id", true)->values = {filament_name, filament_name};
    project.option<ConfigOptionStrings>("filament_ids", true)->values = {"01001", "01001"};
    project.option<ConfigOptionFloats>("filament_diameter", true)->values = {1.8, 1.8};
    project.option<ConfigOptionFloats>("pellet_flow_coefficient", true)->values = {0.392975, 0.392975};
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values = {
        "", "filament_diameter;pellet_flow_coefficient",
        "filament_diameter;pellet_flow_coefficient", ""};

    bundle.load_config_model("same-filaments.3mf", project);

    REQUIRE(bundle.filament_presets.size() == 2);
    REQUIRE(bundle.filament_presets[0] == filament_name);
    REQUIRE(bundle.filament_presets[1] == filament_name);
    REQUIRE(bundle.filaments.get_edited_preset().is_dirty);
    REQUIRE(bundle.filaments.get_project_embedded_presets().empty());
    REQUIRE(bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values ==
            std::vector<std::string>{"#FFFFFF", "#000000"});
}

TEST_CASE("Different project filament overrides remain separate presets", "[Config][18462]")
{
    PresetBundle bundle;
    const std::string filament_name = "Hyper PLA @Creality K2 Plus 0.4 nozzle";
    DynamicPrintConfig system_config(bundle.filaments.default_preset().config);
    system_config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75};
    auto &system = bundle.filaments.load_preset("", filament_name, system_config, false);
    system.is_system = true;

    DynamicPrintConfig project = DynamicPrintConfig::full_print_config();
    project.set_num_filaments(2);
    project.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFFFF", "#000000"};
    project.option<ConfigOptionStrings>("filament_settings_id", true)->values = {filament_name, filament_name};
    project.option<ConfigOptionStrings>("filament_ids", true)->values = {"01001", "01001"};
    project.option<ConfigOptionFloats>("filament_diameter", true)->values = {1.8, 1.9};
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values = {
        "", "filament_diameter", "filament_diameter", ""};

    bundle.load_config_model("different-filaments.3mf", project);

    REQUIRE(bundle.filament_presets.size() == 2);
    REQUIRE(bundle.filament_presets[0] == filament_name);
    REQUIRE(bundle.filament_presets[1] != bundle.filament_presets[0]);
    REQUIRE(bundle.filaments.get_project_embedded_presets().size() == 1);
}
TEST_CASE("Structured process table restores only the matching nozzle row", "[Config][18082]")
{
    DynamicPrintConfig source = DynamicPrintConfig::full_print_config();
    source.option<ConfigOptionInts>("print_extruder_id")->values = {1, 1};
    source.option<ConfigOptionStrings>("print_extruder_variant")->values = {"Direct Drive Standard", "Direct Drive Standard"};
    source.option<ConfigOptionInts>("print_nozzle_variant", true)->values = {0, 2};
    source.option<ConfigOptionFloats>("initial_layer_speed")->values = {40., 60.};
    DynamicPrintConfig project(source);
    project.option<ConfigOptionInts>("print_extruder_id")->values = {1};
    project.option<ConfigOptionStrings>("print_extruder_variant", true)->values = {"Direct Drive Standard"};
    project.option<ConfigOptionInts>("print_nozzle_variant")->values = {2};
    project.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {41.};
    DynamicPrintConfig target(project);
    restore_project_variant_overrides(Preset::TYPE_PRINT, target, project, source, {"initial_layer_speed"});
    REQUIRE(target.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{40., 41.});
}

namespace {
class RenameTestCollection : public PresetCollection
{
public:
    using PresetCollection::PresetCollection;
    using PresetCollection::update_map_system_profile_renamed;
    static void rebuild_renames(PresetCollection &collection)
    {
        const auto rebuild = &RenameTestCollection::update_map_system_profile_renamed;
        (collection.*rebuild)();
    }
};
}

TEST_CASE("K3 renamed project presets preserve legacy nozzle overrides", "[Config][18126]")
{
    const auto type = GENERATE(Preset::TYPE_PRINT, Preset::TYPE_PRINTER, Preset::TYPE_FILAMENT);
    const bool inherited = GENERATE(false, true);
    PresetBundle bundle;
    const PresetCollection &defaults = type == Preset::TYPE_PRINT ? bundle.prints :
        type == Preset::TYPE_PRINTER ? static_cast<const PresetCollection &>(bundle.printers) : bundle.filaments;
    RenameTestCollection collection(type, defaults.default_preset().config.keys(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()));
    const bool filament = type == Preset::TYPE_FILAMENT;
    const std::string scope = filament ? "filament" : type == Preset::TYPE_PRINT ? "print" : "printer";
    const std::string prefix = filament ? "Hyper PLA @" : type == Preset::TYPE_PRINT ? "0.20mm Standard @" : "";
    const std::string key = filament ? "filament_max_volumetric_speed" :
        type == Preset::TYPE_PRINT ? "initial_layer_speed" : "retraction_length";
    const std::string old_name = prefix + "Creality F039 0.4 nozzle";
    const std::string new_name = prefix + "Creality K3";
    const size_t rows = filament ? 4 : 16;
    DynamicPrintConfig source(defaults.default_preset().config);
    source.option<ConfigOptionStrings>(scope + "_extruder_variant", true)->values.assign(rows, "Direct Drive Standard");
    auto &nozzles = source.option<ConfigOptionInts>(scope + "_nozzle_variant", true)->values;
    nozzles.resize(rows);
    for (size_t i = 0; i < rows; ++i)
        nozzles[i] = int(i % 4);
    if (!filament) {
        auto &extruders = source.option<ConfigOptionInts>(scope + "_extruder_id", true)->values;
        extruders.resize(rows);
        for (size_t i = 0; i < rows; ++i)
            extruders[i] = int(i / 4 + 1);
    }
    if (type == Preset::TYPE_PRINTER)
        source.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(4, 0.4);
    source.option<ConfigOptionFloats>(key)->values.assign(rows, 40.);
    auto &system = collection.load_preset("", new_name, source, false);
    system.is_system = true;
    VendorProfile vendor;
    vendor.id = "Creality";
    system.vendor = &vendor;
    collection.update_map_system_profile_renamed();
    REQUIRE(collection.canonical_preset_name(old_name) == new_name);

    DynamicPrintConfig project(defaults.default_preset().config);
    project.option<ConfigOptionFloats>(key)->values = {41.};
    if (type == Preset::TYPE_PRINTER)
        project.option<ConfigOptionFloats>(key)->values = {41., 42., 43., 44.};
    project.opt_string("inherits", true) = inherited ? old_name : "";
    collection.load_external_preset("boat.3mf", "boat.3mf", inherited ? "Custom profile" : old_name,
        project, {key, "inherits"}, PresetCollection::LoadAndSelect::Always);
    const auto &loaded = collection.get_edited_preset().config;
    const auto &values = loaded.option<ConfigOptionFloats>(key)->values;
    REQUIRE(collection.get_selected_preset_name() ==
            (inherited && type == Preset::TYPE_PRINTER ? "Custom profile" : new_name));
    REQUIRE(values.size() == rows);
    for (size_t i = 0; i < rows; ++i) {
        const double expected = i % 4 != 0 ? 40. : type == Preset::TYPE_PRINTER ? 41. + i / 4 : 41.;
        REQUIRE(values[i] == Approx(expected));
    }
    if (inherited)
        REQUIRE(loaded.opt_string("inherits") == new_name);

    // An actual user preset owning the old name has precedence over an alias.
    collection.load_preset("", old_name, source, false);
    REQUIRE(collection.canonical_preset_name(old_name) == old_name);
    REQUIRE(collection.canonical_preset_name("Unrelated printer") == "Unrelated printer");
}

TEST_CASE("Temporary project bundles restore the same inherited filament as transactional loading", "[Config][EmbeddedPresets]")
{
    PresetBundle temporary;
    auto parent = temporary.filaments.default_preset().config;
    parent.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = {19.};
    temporary.filaments.load_preset("", "System PLA", parent, false).is_system = true;

    Preset custom(Preset::TYPE_FILAMENT, "Project PLA");
    custom.is_project_embedded = true;
    custom.config.opt_string("inherits", true) = "System PLA";
    custom.config.option<ConfigOptionFloats>("filament_diameter", true)->values = {1.8};

    PresetBundle reference(temporary);
    Preset original(custom);
    const auto rule = ForwardCompatibilitySubstitutionRule::Enable;
    reference.load_project_embedded_presets({&original}, rule);
    temporary.load_project_embedded_presets_in_place({&custom}, rule);

    const Preset *expected = reference.filaments.find_preset("Project PLA", false);
    const Preset *actual = temporary.filaments.find_preset("Project PLA", false);
    REQUIRE(expected != nullptr);
    REQUIRE(actual != nullptr);
    CHECK(actual->is_project_embedded);
    CHECK(actual->inherits() == "System PLA");
    CHECK(actual->config == expected->config);
    CHECK(actual->config.option<ConfigOptionFloats>("filament_diameter")->values == std::vector<double>{1.8});
    CHECK(actual->config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values == std::vector<double>{19.});
    CHECK(temporary.project_config == reference.project_config);
}

TEST_CASE("Embedded legacy K3 filament preserves its custom name and overrides", "[Config][18126]")
{
    PresetBundle bundle;
    RenameTestCollection collection(Preset::TYPE_FILAMENT, bundle.filaments.default_preset().config.keys(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()));
    auto source = bundle.filaments.default_preset().config;
    source.option<ConfigOptionStrings>("filament_extruder_variant", true)->values.assign(4, "Direct Drive Standard");
    source.option<ConfigOptionInts>("filament_nozzle_variant", true)->values = {0, 1, 2, 3};
    source.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = {40., 20., 60., 80.};
    auto &system = collection.load_preset("", "Hyper PLA @Creality K3", source, false);
    system.is_system = true;
    VendorProfile vendor;
    vendor.id = "Creality";
    system.vendor = &vendor;
    collection.update_map_system_profile_renamed();
    Preset custom(Preset::TYPE_FILAMENT, "My tuned PLA");
    custom.is_project_embedded = true;
    custom.config.opt_string("inherits", true) = system.renamed_from.front();
    custom.config.option<ConfigOptionFloats>("filament_max_volumetric_speed", true)->values = {41.};
    std::vector<Preset *> embedded = {&custom};
    PresetsConfigSubstitutions substitutions;
    collection.load_project_embedded_presets(embedded, PRESET_FILAMENT_NAME, substitutions,
                                            ForwardCompatibilitySubstitutionRule::Enable);
    const Preset *loaded = collection.find_preset("My tuned PLA", false, true);
    REQUIRE(loaded != nullptr);
    REQUIRE(loaded->inherits() == "Hyper PLA @Creality K3");
    REQUIRE(loaded->config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values ==
            std::vector<double>{41., 20., 60., 80.});
}

TEST_CASE("Custom printer identity survives equal parameters and project reopening", "[Config][18126]")
{
    PresetBundle bundle;
    auto source = bundle.printers.default_preset().config;
    auto &system = bundle.printers.load_preset("", "Creality K3", source, false);
    system.is_system = true;
    auto project = source;
    project.opt_string("inherits", true) = "Creality K3";
    project.opt_string("printer_settings_id", true) = "My F039 printer";
    const bool local_exists = GENERATE(false, true);
    if (local_exists)
        bundle.printers.load_preset("", "My F039 printer", project, false);
    bundle.printers.load_external_preset("222.3mf", "222.3mf", "My F039 printer", project,
        {"inherits", "printer_settings_id"}, PresetCollection::LoadAndSelect::Always);
    REQUIRE(bundle.printers.get_selected_preset_name() == "My F039 printer");
    REQUIRE(bundle.printers.get_edited_preset().inherits() == "Creality K3");
    auto embedded = bundle.printers.get_project_embedded_presets();
    REQUIRE(embedded.size() == 1);
    REQUIRE(embedded.front()->name == "My F039 printer");
    REQUIRE(embedded.front()->config.opt_string("printer_settings_id") == "My F039 printer");
    REQUIRE(embedded.front()->inherits() == "Creality K3");

    PresetBundle reopened;
    auto &parent = reopened.printers.load_preset("", "Creality K3", source, false);
    parent.is_system = true;
    PresetsConfigSubstitutions substitutions;
    reopened.printers.load_project_embedded_presets(embedded, PRESET_PRINTER_NAME, substitutions,
                                                   ForwardCompatibilitySubstitutionRule::Enable);
    reopened.printers.load_external_preset("saved.3mf", "saved.3mf", "My F039 printer", project,
        {"inherits", "printer_settings_id"}, PresetCollection::LoadAndSelect::Always);
    REQUIRE(reopened.printers.get_selected_preset_name() == "My F039 printer");
    REQUIRE(reopened.printers.get_edited_preset().inherits() == "Creality K3");
    for (Preset *preset : embedded)
        delete preset;
}

TEST_CASE("Same-name local printer is not overwritten by imported project parameters", "[Config][18126]")
{
    PresetBundle bundle;
    auto source = bundle.printers.default_preset().config;
    auto &system = bundle.printers.load_preset("", "Creality K3", source, false);
    system.is_system = true;
    source.opt_string("inherits", true) = "Creality K3";
    source.opt_string("printer_settings_id", true) = "My printer";
    source.option<ConfigOptionFloat>("extruder_clearance_radius")->value = 30.;
    bundle.printers.load_preset("", "My printer", source, false);
    auto project = source;
    project.option<ConfigOptionFloat>("extruder_clearance_radius")->value = 35.;
    bundle.printers.load_external_preset("222.3mf", "222.3mf", "My printer", project,
        {"inherits", "printer_settings_id", "extruder_clearance_radius"}, PresetCollection::LoadAndSelect::Always);
    REQUIRE(bundle.printers.get_selected_preset_name() == "My printer");
    REQUIRE(bundle.printers.get_edited_preset().is_dirty);
    REQUIRE(bundle.printers.find_preset("My printer (222.3mf)", false, true) == nullptr);
    REQUIRE(bundle.printers.get_edited_preset().config.opt_float("extruder_clearance_radius") == Approx(35.));
    REQUIRE(bundle.printers.find_preset("My printer", false, true)->config.opt_float("extruder_clearance_radius") == Approx(30.));
}

TEST_CASE("Project printers reuse local connections without importing the project host", "[Config][661]")
{
    PresetBundle bundle;
    auto local = bundle.printers.default_preset().config;
    local.opt_string("printer_settings_id", true) = "Local printer";
    local.opt_string("print_host", true) = "local.example";
    local.option<ConfigOptionFloat>("extruder_clearance_radius")->value = 30.;
    bundle.printers.load_preset("", "Local printer", local, false);
    auto project = local;
    project.opt_string("print_host", true) = "project.example";
    const double radius = GENERATE(30., 35.);
    project.option<ConfigOptionFloat>("extruder_clearance_radius")->value = radius;
    for (int pass = 0; pass < 2; ++pass) {
        bundle.printers.load_external_preset("test.3mf", "test.3mf", "Local printer", project,
            {"printer_settings_id", "extruder_clearance_radius"}, PresetCollection::LoadAndSelect::Always);
        const auto &edited = bundle.printers.get_edited_preset();
        REQUIRE(edited.name == "Local printer");
        REQUIRE(edited.is_dirty == (radius != 30.));
        REQUIRE(edited.config.opt_string("print_host") == "local.example");
        REQUIRE(edited.config.opt_float("extruder_clearance_radius") == Approx(radius));
        REQUIRE(bundle.printers.get_selected_preset().config.opt_float("extruder_clearance_radius") == Approx(30.));
    }
}

TEST_CASE("K3 runtime aliases are scoped and idempotent without profile metadata", "[Config][18126]")
{
    PresetBundle bundle;
    RenameTestCollection collection(Preset::TYPE_PRINTER, bundle.printers.default_preset().config.keys(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()));
    auto config = bundle.printers.default_preset().config;
    auto &preset = collection.load_preset("", "Creality K3", config, false);
    VendorProfile vendor;
    vendor.id = "Creality";
    preset.vendor = &vendor;
    preset.is_system = true;
    bool should_alias = true;
    SECTION("Creality system preset") {}
    SECTION("User preset must not acquire system aliases") {
        preset.is_system = false;
        should_alias = false;
    }
    SECTION("Other vendors must not acquire Creality aliases") {
        vendor.id = "Other vendor";
        should_alias = false;
    }
    SECTION("Unknown vendor must not acquire Creality aliases") {
        preset.vendor = nullptr;
        should_alias = false;
    }
    collection.update_map_system_profile_renamed();
    collection.update_map_system_profile_renamed();
    REQUIRE(preset.renamed_from.size() == (should_alias ? 3 : 0));
    for (const std::string name : {"Creality F039 0.4 nozzle", "Creality F039", "Creality K3 0.4 nozzle"})
        REQUIRE(collection.canonical_preset_name(name) == (should_alias ? "Creality K3" : name));
}

TEST_CASE("Legacy K3 import replaces stale nozzle choices without hiding real overrides", "[Config][18126]")
{
    PresetBundle bundle;
    auto source = bundle.printers.default_preset().config;
    source.opt_string("printer_model", true) = "Creality K3";
    source.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(4, 0.4);
    source.option<ConfigOptionStrings>("nozzle_variant_ids", true)->values =
        {"E1-N04", "E1-N02", "E2-N04", "E2-N02", "E3-N04", "E3-N06", "E4-N04", "E4-N08"};
    source.option<ConfigOptionFloats>("nozzle_variant_diameters", true)->values =
        {0.4, 0.2, 0.4, 0.2, 0.4, 0.6, 0.4, 0.8};
    source.option<ConfigOptionInts>("nozzle_variant_extruder_ids", true)->values = {1, 1, 2, 2, 3, 3, 4, 4};
    source.option<ConfigOptionInts>("nozzle_variant_indices", true)->values = {0, 1, 0, 1, 0, 2, 0, 3};
    source.option<ConfigOptionEnumsGeneric>("nozzle_variant_volume_types", true)->values.assign(8, int(nvtStandard));
    auto &system = bundle.printers.load_preset("", "Creality K3", source, true);
    VendorProfile vendor;
    vendor.id = "Creality";
    system.vendor = &vendor;
    system.is_system = true;
    bundle.project_config.option<ConfigOptionStrings>("variant_id", true)->values = {"E1-N02", "E2-N04", "E3-N04", "E4-N04"};
    bundle.project_config.option<ConfigOptionInts>("variant_index", true)->values = {1, 0, 0, 0};

    auto project = DynamicPrintConfig::full_print_config();
    project.apply(source);
    project.opt_string("printer_settings_id", true) = "Creality K3";
    project.option<ConfigOptionStrings>("filament_colour", true)->values = {"#FFFFFF"};
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values = {"", "", "nozzle_diameter;extruder_clearance_radius"};
    project.option<ConfigOptionFloats>("nozzle_diameter", true)->values = {0.4, 0.2, 0.6, 0.8};
    project.option<ConfigOptionFloat>("extruder_clearance_radius")->value = 37.;
    project.erase("variant_id");
    project.erase("variant_index");
    bool supported = true;
    bool modern = false;
    SECTION("All legacy physical nozzles map to system variants") {}
    SECTION("Unknown diameter keeps the imported override") {
        project.option<ConfigOptionFloats>("nozzle_diameter")->values[2] = 0.5;
        supported = false;
    }
    SECTION("Modern project selectors have precedence") {
        project.option<ConfigOptionStrings>("variant_id", true)->values = {"E1-N04", "E2-N04", "E3-N04", "E4-N04"};
        modern = true;
    }
    bundle.load_config_model("mixed.3mf", project);
    const auto &loaded = bundle.printers.get_edited_preset().config;
    REQUIRE(loaded.opt_float("extruder_clearance_radius") == Approx(37.));
    REQUIRE(loaded.option<ConfigOptionFloats>("nozzle_diameter")->values ==
        (supported && !modern ? std::vector<double>{0.4, 0.4, 0.4, 0.4} :
                                project.option<ConfigOptionFloats>("nozzle_diameter")->values));
    if (supported && !modern) {
        REQUIRE(bundle.project_config.option<ConfigOptionInts>("variant_index")->values == std::vector<int>{0, 1, 2, 3});
        for (size_t i = 0; i < 4; ++i)
            REQUIRE(bundle.get_selected_nozzle_variant(i).nozzle_diameter ==
                    Approx(project.option<ConfigOptionFloats>("nozzle_diameter")->values[i]));
    } else {
        REQUIRE(bundle.project_config.option<ConfigOptionInts>("variant_index")->values.empty());
        REQUIRE(bundle.project_config.option<ConfigOptionStrings>("variant_id")->values ==
            (modern ? std::vector<std::string>{"E1-N04", "E2-N04", "E3-N04", "E4-N04"} : std::vector<std::string>{}));
    }
}


TEST_CASE("User K3 presets migrate cloud and local references without losing overrides", "[Config][UserPresetMigration]")
{
    const auto type = GENERATE(Preset::TYPE_PRINT, Preset::TYPE_PRINTER, Preset::TYPE_FILAMENT);
    const std::string legacy = GENERATE("Creality F039 0.4 nozzle", "Creality K3 0.4 nozzle");
    const bool cloud = GENERATE(false, true);
    PresetBundle bundle;
    const PresetCollection &defaults = type == Preset::TYPE_PRINT ? bundle.prints :
        type == Preset::TYPE_PRINTER ? static_cast<const PresetCollection &>(bundle.printers) : bundle.filaments;
    RenameTestCollection collection(type, defaults.default_preset().config.keys(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()));
    const bool filament = type == Preset::TYPE_FILAMENT;
    const std::string scope = filament ? "filament" : type == Preset::TYPE_PRINT ? "print" : "printer";
    const std::string prefix = filament ? "HP-TPU @" : type == Preset::TYPE_PRINT ? "0.20mm Standard @" : "";
    const std::string key = filament ? "filament_max_volumetric_speed" :
        type == Preset::TYPE_PRINT ? "initial_layer_speed" : "retraction_length";
    const size_t rows = filament ? 4 : 16;
    DynamicPrintConfig base(defaults.default_preset().config);
    base.option<ConfigOptionStrings>(scope + "_extruder_variant", true)->values.assign(rows, "Direct Drive Standard");
    auto &nozzles = base.option<ConfigOptionInts>(scope + "_nozzle_variant", true)->values;
    for (size_t i = 0; i < rows; ++i) {
        if (i == 0) nozzles.clear();
        nozzles.push_back(int(i % 4));
    }
    if (!filament) {
        auto &extruders = base.option<ConfigOptionInts>(scope + "_extruder_id", true)->values;
        extruders.clear();
        for (size_t i = 0; i < rows; ++i) extruders.push_back(int(i / 4 + 1));
    }
    if (type == Preset::TYPE_PRINTER)
        base.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(4, 0.4);
    base.option<ConfigOptionFloats>(key)->values.assign(rows, 40.);
    VendorProfile vendor;
    vendor.id = "Creality";
    auto &system = collection.load_preset("", prefix + "Creality K3", base, false);
    system.is_system = true;
    system.vendor = &vendor;
    collection.update_map_system_profile_renamed();
    DynamicPrintConfig user;
    user.opt_string("inherits", true) = prefix + legacy;
    user.option<ConfigOptionFloats>(key, true)->values = type == Preset::TYPE_PRINTER ?
        std::vector<double>{41., 42., 43., 44.} : std::vector<double>{41.};
    if (cloud) {
        std::map<std::string, std::string> values{{"version", "2.0.0"}, {"setting_id", "cloud-id"},
            {"user_id", "test-user"}, {"base_id", "base-id"}, {"updated_time", "123"}};
        for (const auto &k : user.keys()) values[k] = user.option(k)->serialize();
        PresetsConfigSubstitutions substitutions;
        REQUIRE(collection.load_user_preset("My tuned preset", values, substitutions, ForwardCompatibilitySubstitutionRule::Enable));
        const auto *loaded = collection.find_preset("My tuned preset", false);
        REQUIRE(loaded != nullptr);
        REQUIRE(loaded->setting_id == "cloud-id");
        REQUIRE(loaded->updated_time == 123);
        user = loaded->config;
    } else {
        struct TempPresets {
            boost::filesystem::path path = boost::filesystem::temp_directory_path() /
                boost::filesystem::unique_path("k3-user-presets-%%%%-%%%%");
            TempPresets() { boost::filesystem::create_directories(path / "presets"); }
            ~TempPresets() { boost::system::error_code ec; boost::filesystem::remove_all(path, ec); }
        } temp;
        user.save_to_json((temp.path / "presets" / "My tuned preset.json").string(),
                          "My tuned preset", "user", "2.0.0");
        PresetsConfigSubstitutions substitutions;
        collection.load_presets(temp.path.string(), "presets", substitutions, ForwardCompatibilitySubstitutionRule::Enable);
        const auto *loaded = collection.find_preset("My tuned preset", false);
        REQUIRE(loaded != nullptr);
        user = loaded->config;
    }
    REQUIRE(user.opt_string("inherits") == prefix + "Creality K3");
    const auto &values = user.option<ConfigOptionFloats>(key)->values;
    REQUIRE(values.size() == rows);
    for (size_t i = 0; i < rows; ++i)
        REQUIRE(values[i] == Approx(i % 4 != 0 ? 40. : type == Preset::TYPE_PRINTER ? 41. + i / 4 : 41.));
    const DynamicPrintConfig migrated(user);
    collection.migrate_user_preset_config(user);
    REQUIRE(user.diff(migrated).empty());
    DynamicPrintConfig unknown;
    unknown.opt_string("inherits", true) = "Unknown @Creality F039 0.4 nozzle";
    collection.migrate_user_preset_config(unknown);
    REQUIRE(unknown.opt_string("inherits") == "Unknown @Creality F039 0.4 nozzle");
}


TEST_CASE("User preset references follow installed K3 aliases and preserve custom names", "[Config][UserPresetMigration]")
{
    PresetBundle bundle;
    VendorProfile vendor;
    vendor.id = "Creality";
    auto install = [&](PresetCollection &collection, const std::string &name) {
        auto &system = collection.load_preset("", name, collection.default_preset().config, false);
        system.is_system = true;
        system.vendor = &vendor;
        RenameTestCollection::rebuild_renames(collection);
    };
    install(bundle.printers, "Creality K3");
    install(bundle.prints, "0.20mm Standard @Creality K3");
    install(bundle.filaments, "HP-TPU @Creality K3");
    const std::string old_name = GENERATE("Creality F039 0.4 nozzle", "Creality K3 0.4 nozzle");
    DynamicPrintConfig config;
    config.opt_string("inherits", true) = "HP-TPU @" + old_name;
    config.opt_string("printer_model", true) = "Creality F039";
    config.opt_string("default_print_profile", true) = "0.20mm Standard @" + old_name;
    config.option<ConfigOptionStrings>("default_filament_profile", true)->values = {"HP-TPU @" + old_name};
    config.option<ConfigOptionStrings>("compatible_printers", true)->values = {old_name, "My custom F039", "Creality F038 0.4 nozzle"};
    config.option<ConfigOptionStrings>("print_compatible_printers", true)->values = {old_name};
    bundle.filaments.migrate_user_preset_config(config);
    REQUIRE(config.opt_string("inherits") == "HP-TPU @Creality K3");
    REQUIRE(config.opt_string("printer_model") == "Creality K3");
    REQUIRE(config.opt_string("default_print_profile") == "0.20mm Standard @Creality K3");
    REQUIRE(config.option<ConfigOptionStrings>("default_filament_profile")->values == std::vector<std::string>{"HP-TPU @Creality K3"});
    REQUIRE(config.option<ConfigOptionStrings>("compatible_printers")->values ==
            std::vector<std::string>{"Creality K3", "My custom F039", "Creality F038 0.4 nozzle"});
    REQUIRE(config.option<ConfigOptionStrings>("print_compatible_printers")->values == std::vector<std::string>{"Creality K3"});
    bundle.printers.load_preset("", old_name, bundle.printers.default_preset().config, false);
    config.option<ConfigOptionStrings>("compatible_printers")->values = {old_name};
    bundle.migrate_preset_references(config);
    REQUIRE(config.option<ConfigOptionStrings>("compatible_printers")->values == std::vector<std::string>{old_name});
}

TEST_CASE("An explicitly related legacy user filament is usable on K3 without rewriting its source", "[Config][19290]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    const std::string k1 = "Creality K1 Max 0.4 nozzle";
    const std::string k3 = "Creality K3 0.4 nozzle";
    const std::string name = "AAA Test 19290 @" + k1;
    const auto *base = bundle.filaments.find_preset_baseline("Hyper PLA @" + k1);
    REQUIRE(base != nullptr);
    DynamicPrintConfig user(base->config);
    user.opt_string("inherits", true) = base->name;
    user.option<ConfigOptionStrings>("filament_settings_id", true)->values = {name};
    user.option<ConfigOptionStrings>("compatible_printers", true)->values = {k1, k3};
    user.option<ConfigOptionInts>("nozzle_temperature", true)->values = {223};
    REQUIRE_FALSE(has_nozzle_type_parameters(user));

    bundle.printers.select_preset_by_name(k3, true);
    bundle.prints.select_preset_by_name("0.20mm Standard @" + k3, true);
    bundle.filaments.select_preset_by_name("Hyper PLA @" + k3, true);
    bundle.filament_presets = {"Hyper PLA @" + k3};
    bundle.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = false;
    REQUIRE(bundle.printers.get_selected_preset_name() == k3);
    auto &preset = bundle.filaments.load_preset("", name, std::move(user), false);
    const auto &printer = bundle.printers.get_edited_preset();
    auto compatible = [&] { return bundle.evaluate_preset_compatibility(preset, printer).is_compatible(); };

    SECTION("The selected slot and project retain the user's temperature and name") {
        bundle.update_compatible(PresetSelectCompatibleType::Never);
        REQUIRE(preset.is_compatible);
        REQUIRE(bundle.is_filament_compatible_with_single_diameter(preset));
        REQUIRE(bundle.find_nozzle_type_filament_recipe(preset, "0.4").name == name);
        bundle.set_filament_preset(0, name);
        REQUIRE(bundle.filament_presets.front() == name);
        for (auto purpose : {PresetBundle::ConfigPurpose::Runtime, PresetBundle::ConfigPurpose::Project}) {
            const auto config = bundle.full_config(purpose);
            REQUIRE(config.option<ConfigOptionStrings>("filament_nozzle_types")->values.front() == "Direct Drive Standard");
            CHECK(config.option<ConfigOptionInts>("nozzle_temperature")->values.front() == 223);
        }
        const auto *saved = bundle.filaments.find_preset_baseline(name);
        REQUIRE(saved != nullptr);
        CHECK_FALSE(has_nozzle_type_parameters(saved->config));
        CHECK(saved->inherits() == "Hyper PLA @" + k1);
        CHECK(saved->config.option<ConfigOptionInts>("filament_nozzle_variant")->values == std::vector<int>{0});
        const auto *original = bundle.printers.find_preset_baseline(k1);
        REQUIRE(original != nullptr);
        CHECK(bundle.evaluate_preset_compatibility(*saved, *original).is_compatible());
    }
    SECTION("Removing the association hides the preset again") {
        REQUIRE(compatible());
        preset.config.option<ConfigOptionStrings>("compatible_printers")->values = {k1};
        CHECK_FALSE(compatible());
        preset.config.option<ConfigOptionStrings>("compatible_printers")->values.clear();
        CHECK_FALSE(compatible());
    }
    SECTION("A link cannot override physical nozzle restrictions") {
        preset.config.option<ConfigOptionStrings>("filament_allowed_nozzle_variants", true)->values = {"0.6:Standard"};
        REQUIRE(compatible());
        CHECK_FALSE(bundle.is_filament_compatible_with_single_diameter(preset));
    }
    SECTION("A nonzero diameter index is not an ordinary single-row recipe") {
        preset.config.option<ConfigOptionInts>("filament_nozzle_variant", true)->values = {1};
        CHECK_FALSE(compatible());
    }
    SECTION("Multiple legacy rows are never collapsed") {
        preset.config.option<ConfigOptionStrings>("filament_extruder_variant", true)->values =
            {"Direct Drive Standard", "Direct Drive High Flow"};
        preset.config.option<ConfigOptionInts>("filament_nozzle_variant", true)->values = {0, 1};
        CHECK_FALSE(compatible());
    }
}

TEST_CASE("A process linked to K3 can be selected without changing the source process", "[Config][19290]")
{
    struct TempDirectory {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("k3-process-%%%%-%%%%");
        TempDirectory() { boost::filesystem::create_directories(path / "process"); }
        ~TempDirectory() { boost::system::error_code ec; boost::filesystem::remove_all(path, ec); }
    } temp;
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    const std::string source = "Creality Ender-3 V3 KE 0.4 nozzle";
    const std::string k3 = "Creality K3 0.4 nozzle";
    const std::string name = "AAA Process 19290";
    const std::string linked = name + "(1)";
    auto &prints = bundle.prints;
    prints.update_user_presets_directory(temp.path.string(), "process");
    const auto *base = prints.find_preset_baseline("0.20mm Standard @" + source);
    REQUIRE(base);
    DynamicPrintConfig user(base->config);
    user.opt_string("inherits", true) = base->name;
    user.opt_string("print_settings_id", true) = name;
    user.opt_int("wall_loops") = 5;
    user.option<ConfigOptionFloats>("outer_wall_speed")->values = {123.};
    user.option<ConfigOptionStrings>("compatible_printers", true)->values = {source};
    Preset copy = prints.load_preset("", name, std::move(user), false);
    copy.config.option<ConfigOptionStrings>("compatible_printers")->values = {k3};

    bundle.printers.select_preset_by_name(k3, true);
    prints.select_preset_by_name("0.20mm Standard @" + k3, true);
    bundle.filaments.select_preset_by_name("Hyper PLA @" + k3, true);
    bundle.filament_presets = {"Hyper PLA @" + k3};
    bundle.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = false;

    enum class Scenario { NewCopy, OldCopy, CloudCopy, InvalidIndex };
    const auto scenario = GENERATE(Scenario::NewCopy, Scenario::OldCopy, Scenario::CloudCopy, Scenario::InvalidIndex);
    CAPTURE(int(scenario));
    if (scenario == Scenario::InvalidIndex) {
        copy.config.option<ConfigOptionInts>("print_nozzle_variant", true)->values = {1};
        prints.save_current_preset(linked, false, false, &copy);
        const auto *saved = prints.find_preset_baseline(linked);
        REQUIRE(saved);
        CHECK_FALSE(has_nozzle_type_parameters(saved->config));
        CHECK_FALSE(bundle.evaluate_preset_compatibility(*saved, bundle.printers.get_edited_preset()).is_compatible());
        return;
    }
    if (scenario == Scenario::NewCopy) {
        prints.save_current_preset(linked, false, false, &copy);
    } else if (scenario == Scenario::CloudCopy) {
        const std::map<std::string, std::string> values{
            {"version", "1.0.0.0"}, {"setting_id", "cloud-id"}, {"user_id", "test-user"}, {"base_id", "old-id"},
            {"inherits", copy.inherits()}, {"print_settings_id", linked}, {"compatible_printers", k3},
            {"wall_loops", "5"}, {"outer_wall_speed", "123"}};
        PresetsConfigSubstitutions substitutions;
        REQUIRE(prints.load_user_preset(linked, values, substitutions, ForwardCompatibilitySubstitutionRule::Enable));
    } else {
        copy.name = linked;
        copy.file = (temp.path / "process" / (linked + ".json")).string();
        copy.config.opt_string("print_settings_id") = linked;
        copy.save(nullptr);
        PresetsConfigSubstitutions substitutions;
        prints.load_presets(temp.path.string(), "process", substitutions, ForwardCompatibilitySubstitutionRule::Enable);
    }
    prints.select_preset_by_name("0.20mm Standard @" + k3, true);
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    const auto *saved = prints.find_preset_baseline(linked);
    REQUIRE(saved);
    REQUIRE(saved->is_compatible);
    CHECK(bundle.is_print_preset_compatible_with_nozzle_variants(*saved, true));
    Preset too_high = *saved;
    too_high.config.opt_float("layer_height") = 0.6;
    CHECK_FALSE(bundle.is_print_preset_compatible_with_nozzle_variants(too_high, true));
    REQUIRE(saved->inherits() == "0.20mm Standard @" + k3);
    const auto *parent = prints.find_preset_baseline(saved->inherits());
    REQUIRE(parent);
    CHECK(saved->base_id == parent->setting_id);
    const auto &speeds = saved->config.option<ConfigOptionFloats>("outer_wall_speed")->values;
    REQUIRE(speeds.size() == 2);
    CHECK(speeds.front() == 123.);
    CHECK(speeds.back() == parent->config.option<ConfigOptionFloats>("outer_wall_speed")->values.back());
    const auto *original = prints.find_preset_baseline(name);
    REQUIRE(original);
    CHECK_FALSE(has_nozzle_type_parameters(original->config));
    CHECK(original->inherits() == "0.20mm Standard @" + source);
    CHECK_FALSE(original->is_compatible);

    prints.select_preset_by_name(linked, true);
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(prints.get_selected_preset_name() == linked);
    for (auto purpose : {PresetBundle::ConfigPurpose::Runtime, PresetBundle::ConfigPurpose::Project}) {
        const auto config = bundle.full_config(purpose);
        CHECK(config.opt_int("wall_loops") == 5);
        CHECK(config.option<ConfigOptionFloats>("outer_wall_speed")->values.front() == 123.);
    }
}

TEST_CASE("K3 single-diameter filament menu uses all installed nozzles of that diameter", "[Config][19035]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    bundle.printers.select_preset_by_name("Creality K3 0.6 nozzle", true);
    REQUIRE(bundle.printers.get_selected_preset_name() == "Creality K3 0.6 nozzle");
    auto &printer = bundle.printers.get_edited_preset().config;
    auto &diameters = printer.option<ConfigOptionFloats>("nozzle_diameter")->values;
    diameters = {0.2, 0.4, 0.6, 0.6};
    printer.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values =
        {nvtStandard, nvtStandard, nvtTPUHighFlow, nvtStandard};
    auto &multi = bundle.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value;
    multi = false;
    auto available = [&](const std::string &name, const std::string &diameter = "0.6") {
        const auto *preset = bundle.filaments.find_preset(name + " @Creality K3 " + diameter + " nozzle", false);
        REQUIRE(preset != nullptr);
        return bundle.is_filament_compatible_with_single_diameter(*preset);
    };

    CHECK(available("CR-PLA"));
    CHECK(available("HP-TPU"));
    CHECK_FALSE(available("Generic TPU 85A"));
    CHECK(available("Generic TPU 90A")); // A warning still allows selection.

    diameters[3] = 0.8;
    CHECK_FALSE(available("CR-PLA"));
    CHECK_FALSE(available("CR-PETG"));
    CHECK(available("HP-TPU"));
    CHECK(available("Generic TPU 90A"));
    multi = true;
    CHECK(available("CR-PLA"));
    multi = false;
    printer.option<ConfigOptionString>("printer_variant")->value = "0.4";
    CHECK(available("CR-PLA", "0.4"));
    CHECK_FALSE(available("Generic TPU 90A", "0.4"));
}

TEST_CASE("Switching FFF models resolves each project slot against visible target filaments", "[Config][19200]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    const std::string source = " @Creality K3 0.4 nozzle";
    const std::string target = " @Creality K2 Plus 0.4 nozzle";
    auto select = [](PresetCollection &collection, const std::string &name) {
        auto *preset = collection.find_preset(name, false, true);
        REQUIRE(preset != nullptr);
        preset->is_visible = true;
        collection.select_preset_by_name(name, true);
        REQUIRE(collection.get_selected_preset_name() == name);
    };
    select(bundle.printers, "Creality K2 Plus 0.4 nozzle");
    select(bundle.prints, "0.20mm Standard" + target);
    select(bundle.filaments, "Hyper PLA" + target);
    for (auto &preset : bundle.filaments)
        preset.is_visible = preset.name == "CR-PLA" + target || preset.name == "Generic PETG" + target ||
                            preset.name == "Hyper PLA" + target;
    const auto always = PresetSelectCompatibleType::Always;
    SECTION("Same alias, same polymer and printer default retain their positions") {
        bundle.filament_presets = {"CR-PLA" + source, "CR-PETG" + source, "missing", "CR-PLA" + source};
        const std::vector<std::string> colors = {"#101010", "#202020", "#303030", "#404040"};
        bundle.project_config.option<ConfigOptionStrings>("filament_colour", true)->values = colors;
        bundle.update_compatible(always, always, true);
        const std::vector<std::string> expected = {"CR-PLA" + target, "Generic PETG" + target,
                                                   "Hyper PLA" + target, "CR-PLA" + target};
        CHECK(bundle.filament_presets == expected);
        CHECK(bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values == colors);
    }
    SECTION("A single slot takes precedence over the previously selected editor") {
        bundle.filament_presets = {"CR-PETG" + source};
        bundle.update_compatible(always, always, true);
        REQUIRE(bundle.filament_presets.size() == 1);
        CHECK(bundle.filament_presets.front() == "Generic PETG" + target);
        CHECK(bundle.filaments.get_selected_preset_name() == bundle.filament_presets.front());
    }
}

TEST_CASE("Changing the active K3 nozzle diameter restores its local process or its default", "[Config][K3NozzleProcess]")
{
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    auto select = [](PresetCollection &collection, const std::string &name) {
        auto *preset = collection.find_preset(name, false, true);
        REQUIRE(preset != nullptr);
        preset->is_visible = true;
        collection.select_preset_by_name(name, true);
        REQUIRE(collection.get_selected_preset_name() == name);
    };
    select(bundle.printers, "Creality K3 0.4 nozzle");
    select(bundle.prints, "0.20mm Standard @Creality K3 0.4 nozzle");
    select(bundle.filaments, "Generic PLA @Creality K3 0.4 nozzle");
    bundle.filament_presets = {bundle.filaments.get_selected_preset_name()};
    std::vector<NozzleVariantInfo> hardware;
    for (double diameter : {0.2, 0.4, 0.6, 0.8}) {
        auto nozzle = bundle.get_selected_nozzle_variant(hardware.size());
        nozzle.nozzle_diameter = diameter;
        hardware.push_back(nozzle);
    }
    AppConfig local;
    auto change = [&](const char *diameter, AppConfig &preferences) {
        REQUIRE(bundle.set_nozzle_diameter_mode(false, diameter, {}, &hardware, &preferences));
        bundle.export_selections(preferences);
    };

    SECTION("Single-diameter hardware changes refresh automatic flushing in the project and runtime") {
        REQUIRE(bundle.set_num_filaments(2, "#ABCDEF"));
        const std::vector<double> stale{0., 1., 2., 0.};
        bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = stale;
        bundle.project_config.option<ConfigOptionBool>("flush_volumes_changed")->value = false;
        DynamicPrintConfig runtime;
        REQUIRE(bundle.set_nozzle_diameter_mode(false, "0.4", {}, &hardware, &local, &runtime));
        const auto expected = calculate_shared_flush_volumes(runtime, &bundle).matrix;
        REQUIRE(expected.size() == 4);
        REQUIRE(expected != stale);
        CHECK(runtime.option<ConfigOptionFloats>("flush_volumes_matrix")->values == expected);
        CHECK(bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values == expected);
    }
    SECTION("A manual flush table survives round trips between multi and every single diameter") {
        REQUIRE(bundle.set_num_filaments(2, "#ABCDEF"));
        const std::vector<double> manual{0., 545., 258., 0.};
        bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = manual;
        bundle.project_config.option<ConfigOptionBool>("flush_volumes_changed")->value = true;
        bundle.project_config.option<ConfigOptionFloat>("flush_multiplier")->value = 1.3;
        for (const char *diameter : {"0.2", "0.4", "0.6", "0.8"}) {
            for (bool multi : {true, false}) {
                CAPTURE(diameter, multi);
                DynamicPrintConfig runtime;
                REQUIRE(bundle.set_nozzle_diameter_mode(multi, diameter, {}, &hardware, &local, &runtime));
                REQUIRE(uses_shared_flush_matrix(bundle));
                CHECK(uses_shared_flush_matrix(runtime));
                CHECK(is_multi_diameter_execution_candidate(runtime) == multi);
                if (!multi)
                    CHECK(runtime.opt_string("printer_variant") == diameter);
                CHECK(runtime.option<ConfigOptionFloats>("nozzle_diameter")->size() == 4);
                CHECK(runtime.option<ConfigOptionFloats>("flush_volumes_matrix")->values == manual);
                CHECK(bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values == manual);
                CHECK(runtime.opt_float("flush_multiplier") == Approx(1.3));
            }
        }
    }
    SECTION("Each K3 diameter offers exactly its Standard layer heights") {
        const std::map<std::string, std::vector<std::string>> heights = {
            {"0.2", {"0.06", "0.08", "0.10", "0.12", "0.14"}},
            {"0.4", {"0.08", "0.12", "0.16", "0.20", "0.24", "0.28"}},
            {"0.6", {"0.18", "0.24", "0.30", "0.36", "0.42"}},
            {"0.8", {"0.24", "0.32", "0.40", "0.48", "0.56"}}
        };
        for (const auto &[diameter, layers] : heights) {
            const std::string machine = "Creality K3 " + diameter + " nozzle";
            std::set<std::string> expected, actual;
            for (const std::string &layer : layers) {
                const std::string name = layer + "mm Standard @" + machine;
                expected.insert(name);
                const auto *preset = bundle.prints.find_preset_baseline(name);
                REQUIRE(preset != nullptr);
                CHECK(preset->config.opt_float("layer_height") == Approx(std::stod(layer)));
            }
            for (const auto &preset : bundle.prints.get_presets()) {
                const auto *compatible = preset.config.option<ConfigOptionStrings>("compatible_printers");
                if (compatible && std::find(compatible->values.begin(), compatible->values.end(), machine) != compatible->values.end())
                    actual.insert(preset.name);
            }
            CHECK(actual == expected);
        }
    }
    SECTION("New diameters select their own defaults even if the previous recipe exists") {
        for (const auto *diameter : {"0.6", "0.8", "0.2", "0.4"}) {
            change(diameter, local);
            CHECK(bundle.prints.get_selected_preset_name() == bundle.printers.get_edited_preset().config.opt_string("default_print_profile"));
        }
        select(bundle.prints, "0.12mm Standard @Creality K3 0.4 nozzle");
        bundle.set_nozzle_diameter_mode(false, "0.4", {}, nullptr, &local);
        CHECK(bundle.prints.get_selected_preset_name() == "0.12mm Standard @Creality K3 0.4 nozzle");
    }
    SECTION("Switching installed diameters only reports manually edited height limits") {
        hardware[0].nozzle_diameter = 0.6;
        hardware[2].nozzle_diameter = 0.8;
        for (const char *diameter : {"0.6", "0.8", "0.4"}) {
            CAPTURE(diameter);
            change(diameter, local);
            CHECK_FALSE(bundle.printers.current_is_dirty());
            CHECK(bundle.printers.current_dirty_options(true) == std::vector<std::string>{});
        }
        auto &config = bundle.printers.get_edited_preset().config;
        auto &limits = config.option<ConfigOptionFloats>("max_layer_height")->values;
        const auto preset_limit = [&](const char *diameter, size_t position) {
            const auto *preset = bundle.printers.find_preset_baseline(std::string("Creality K3 ") + diameter + " nozzle");
            REQUIRE(preset != nullptr);
            const auto *heights = preset->config.option<ConfigOptionFloats>("max_layer_height");
            REQUIRE(heights != nullptr);
            REQUIRE_FALSE(heights->empty());
            return heights->get_at(position);
        };
        const double original_limit = preset_limit("0.6", 0);
        const std::vector<double> expected{original_limit, preset_limit("0.4", 1),
                                           preset_limit("0.8", 2), preset_limit("0.8", 3)};
        REQUIRE(limits == expected);
        // A value equal to the 0.4 preset default can still be an edit on a 0.6 nozzle.
        limits[0] = preset_limit("0.4", 0);
        REQUIRE(limits[0] != original_limit);
        change("0.6", local);
        change("0.4", local);
        CHECK(bundle.printers.current_is_dirty());
        CHECK(bundle.printers.current_dirty_options() == std::vector<std::string>{"max_layer_height"});
        CHECK(bundle.printers.current_dirty_options(true) == std::vector<std::string>{"max_layer_height#0"});
        bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("max_layer_height")->values[0] = original_limit;
        CHECK_FALSE(bundle.printers.current_is_dirty());
    }
    SECTION("Each diameter remembers its own choice across a settings file round trip") {
        const std::string fine04 = "0.12mm Standard @Creality K3 0.4 nozzle";
        const std::string fine06 = "0.18mm Standard @Creality K3 0.6 nozzle";
        hardware[0].nozzle_diameter = 0.6;
        hardware[2].nozzle_diameter = 0.8;
        select(bundle.prints, fine04);
        bundle.remember_single_nozzle_process(local);
        change("0.6", local);
        bundle.remember_nozzle_selection(local, true);
        select(bundle.prints, fine06);
        bundle.remember_single_nozzle_process(local);
        change("0.8", local);
        bundle.remember_nozzle_selection(local, false);

        const auto dir = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("k3-process-%%%%-%%%%");
        const std::string previous_dir = data_dir();
        const std::string previous_resources = resources_dir();
        boost::filesystem::create_directory(dir);
        ScopeGuard cleanup([&] {
            set_data_dir(previous_dir, true);
            set_resources_dir(previous_resources);
            boost::system::error_code ec;
            boost::filesystem::remove_all(dir, ec);
        });
        set_data_dir(dir.string(), true);
        set_resources_dir(profiles.parent_path().string());
        save_main_thread_id();
        local.save();
        AppConfig reopened;
        REQUIRE(reopened.load().empty());
        PresetBundle catalog;
        catalog.set_is_validation_mode(true);
        catalog.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
        catalog.printers.select_preset(0);
        PresetBundle cold(catalog);
        cold.load_selections(reopened);
        REQUIRE(cold.printers.get_selected_preset_name() == "Creality K3 0.8 nozzle");
        const std::vector<double> installed{0.6, 0.4, 0.8, 0.8};
        CHECK(cold.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values == installed);
        CHECK_FALSE(cold.printers.current_is_dirty());
        CHECK(cold.prints.get_selected_preset_name() == "0.40mm Standard @Creality K3 0.8 nozzle");

        // A project or background selection export must not replace the manual installation.
        auto other_hardware = hardware;
        other_hardware[0].nozzle_diameter = 0.4;
        REQUIRE(cold.set_physical_nozzle_variants(other_hardware));
        cold.export_selections(reopened);
        PresetBundle next(catalog);
        next.load_selections(reopened);
        CHECK(next.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values == installed);

        REQUIRE(next.set_nozzle_diameter_mode(true));
        next.remember_nozzle_selection(reopened, false);
        next.export_selections(reopened);
        PresetBundle multi(catalog);
        multi.load_selections(reopened);
        CHECK(multi_nozzle_diameter_mode_enabled(multi.project_config));
        CHECK(multi.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values == installed);

        const std::string section = "nozzle_installation/Creality K3";
        const std::string partial = "[\"" + next.get_selected_nozzle_variant(0).variant_id + R"(","obsolete",null,""])";
        reopened.set(section, "slots", partial);
        PresetBundle stale(catalog);
        stale.load_selections(reopened);
        CHECK(stale.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values ==
              stale.printers.get_selected_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->values);

        change("0.4", reopened);
        CHECK(bundle.prints.get_selected_preset_name() == fine04);

        REQUIRE(bundle.set_nozzle_diameter_mode(true));
        select(bundle.prints, "0.20mm Standard @Creality K3 0.4 nozzle");
        bundle.remember_single_nozzle_process(reopened);
        bundle.export_selections(reopened);
        change("0.6", reopened);
        CHECK(bundle.prints.get_selected_preset_name() == fine06);
        change("0.4", reopened);
        CHECK(bundle.prints.get_selected_preset_name() == fine04);
    }
    SECTION("A live package update rebases a previously visited nozzle preset") {
        PresetBundle updated(bundle);
        const std::string machine = "Creality K3 0.6 nozzle";
        const std::string removed_process = "Retired process @" + machine;
        const std::string new_default = "0.30mm Standard @" + machine;
        // Simulate an old default that the new catalog no longer provides.
        auto *printer = bundle.printers.find_preset_baseline(machine);
        REQUIRE(printer != nullptr);
        printer->config.opt_string("default_print_profile") = removed_process;
        const auto *recipe = bundle.prints.find_preset_baseline("0.24mm Standard @" + machine);
        REQUIRE(recipe != nullptr);
        const DynamicPrintConfig old_config = recipe->config;
        bundle.prints.load_preset("", removed_process, old_config, false).is_system = true;

        change("0.6", local);
        REQUIRE(bundle.prints.get_selected_preset_name() == removed_process);
        bundle.printers.get_edited_preset().config.opt_string("printer_notes") = "Keep this edit";
        change("0.4", local);
        std::string reason;
        const bool applied = bundle.apply_profile_update(updated, reason);
        INFO(reason);
        REQUIRE(applied);
        change("0.6", local);
        CHECK(bundle.prints.get_selected_preset_name() == new_default);
        CHECK(bundle.printers.get_edited_preset().config.opt_string("printer_notes") == "Keep this edit");
    }
    SECTION("Legacy printer records are used only when the process exists and matches the diameter") {
        const std::string fine06 = "0.18mm Standard @Creality K3 0.6 nozzle";
        bundle.load_installed_printers(local);
        local.set_printer_setting("Creality K3 0.6 nozzle", PRESET_PRINT_NAME, "0.18mm Balanced Quality @Creality K3 0.6 nozzle");
        local.set_printer_setting("Creality K3 0.2 nozzle", PRESET_PRINT_NAME, fine06);
        local.set_printer_setting("Creality K3 0.8 nozzle", PRESET_PRINT_NAME, "Removed process");
        change("0.6", local);
        CHECK(bundle.prints.get_selected_preset_name() == fine06);
        change("0.2", local);
        CHECK(bundle.prints.get_selected_preset_name() == "0.08mm Standard @Creality K3 0.2 nozzle");
        change("0.8", local);
        CHECK(bundle.prints.get_selected_preset_name() == "0.40mm Standard @Creality K3 0.8 nozzle");
    }
}

TEST_CASE("Standalone K3 v7 filament exports follow the available nozzle recipes", "[Config][K3Import][19292]")
{
    const bool pla = GENERATE(false, true);
    const std::string parent = pla ? "Generic PLA" : "Generic TPU 95A";
    const std::string user = pla ? "Bambu PLA Basic" : "Sunlu TPU 95A";
    const std::vector<double> speeds = pla ? std::vector<double>{21, 16, 14, 14} : std::vector<double>{15, 4, 4, 4};
    const std::vector<double> advance = pla ? std::vector<double>{0.025, 0.05, 0.036, 0.028} :
                                              std::vector<double>{0.36, 0.44, 0.44, 0.44};
    const std::vector<std::string> diameters{"0.4", "0.2", "0.6", "0.8"};
    struct TempDirectory {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("k3-import-%%%%-%%%%");
        TempDirectory() { boost::filesystem::create_directories(path); }
        ~TempDirectory() { boost::system::error_code ec; boost::filesystem::remove_all(path, ec); }
    } temp;
    PresetBundle bundle;
    const auto profiles = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" / "profiles";
    bundle.set_is_validation_mode(true);
    bundle.load_vendor_configs_from_json(profiles.string(), "Creality", PresetBundle::LoadSystem,
                                         ForwardCompatibilitySubstitutionRule::EnableSystemSilent);
    auto &filaments = bundle.filaments;
    filaments.update_user_presets_directory(temp.path.string(), "filament");
    std::string file = (boost::filesystem::path(TEST_DATA_DIR) / "bug-19292" / (pla ? "pla.json" : "tpu.json")).string();
    PresetsConfigSubstitutions substitutions;
    std::vector<std::string> result;
    int overwrite = 0;
    REQUIRE(bundle.import_json_presets(substitutions, file, [](const std::string &) { return 2; },
                                       ForwardCompatibilitySubstitutionRule::Enable, overwrite, result));
    REQUIRE(result.size() == 1);
    REQUIRE_FALSE(filaments.find_preset(user + " @Creality K3"));
    for (size_t i = 0; i < diameters.size(); ++i) {
        const std::string machine = "Creality K3 " + diameters[i] + " nozzle";
        const std::string name = user + " @" + machine;
        const auto *preset = filaments.find_preset_baseline(name);
        INFO(name);
        if (!pla && diameters[i] == "0.2") {
            REQUIRE_FALSE(preset);
            continue;
        }
        REQUIRE(preset);
        REQUIRE(boost::filesystem::exists(preset->file));
        const auto &config = preset->config;
        REQUIRE(config.opt_string("inherits") == parent + " @" + machine);
        REQUIRE(config.option<ConfigOptionStrings>("compatible_printers")->values == std::vector<std::string>{machine});
        REQUIRE(config.option<ConfigOptionStrings>("filament_settings_id")->values == std::vector<std::string>{name});
        REQUIRE(config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values == std::vector<double>{speeds[i]});
        REQUIRE(config.option<ConfigOptionFloats>("pressure_advance")->values == std::vector<double>{advance[i]});
    }
    PresetBundle::STGetJsonFileInfo info{};
    REQUIRE(bundle.getJsonFileInfo(file, info) == 1);
    REQUIRE(info.hasSamePreset);
}
