#include <catch2/catch.hpp>

#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/PrimeTowerOptions.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

TEST_CASE("Printer adaptation runs after the selected process has been merged", "[FlushOptionMigration]")
{
    auto process = DynamicPrintConfig::full_print_config();
    auto target = process;
    target.set_deserialize_strict("flush_into_support", "1");
    process.set_deserialize_strict("enable_prime_tower", "0");
    process.set_deserialize_strict("flush_into_support", "0");
    process.set_deserialize_strict("flush_into_infill", "1");
    process.set_deserialize_strict("flush_into_skeleton", "0");
    process.set_deserialize_strict("sparse_infill_pattern", "gyroid");
    REQUIRE(adapt_flush_options_to_printer(process, false, {true, false}, target));
    CHECK_FALSE(process.opt_bool("enable_prime_tower"));
    CHECK(process.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(process.opt_bool("flush_into_infill"));
    CHECK(process.opt_bool("flush_into_support"));
    CHECK(process.opt_enum<InfillPattern>("sparse_infill_pattern") == ipLockedZag);
    CHECK(process.opt_float("infill_lock_depth") == 0.);

    SECTION("Repeating the callback preserves a later explicit all-off choice") {
        process.set_deserialize_strict("flush_into_skeleton", "0");
        process.set_deserialize_strict("flush_into_support", "0");
        const auto saved = process;
        adapt_flush_options_to_printer(process, true, {true, false}, target);
        CHECK(process.diff(saved).empty());
    }
    SECTION("An unavailable target preserves latent selections without applying geometry defaults") {
        const auto saved = process;
        adapt_flush_options_to_printer(process, true, {false, false}, target);
        CHECK(process.diff(saved).empty());
        const auto availability = flush_option_availability(process, false);
        CHECK_FALSE(availability.infill);
        CHECK_FALSE(availability.support);
        CHECK_FALSE(availability.skeleton);
    }
}

TEST_CASE("Project restoration preserves support-only and all-off choices", "[FlushOptionMigration][FlushOptionRestore][FlushOptionPersistence]")
{
    const bool support = GENERATE(false, true);
    auto saved = DynamicPrintConfig::full_print_config();
    saved.set_deserialize_strict("enable_prime_tower", "0");
    saved.set_deserialize_strict("flush_into_infill", "0");
    saved.set_deserialize_strict("flush_into_skeleton", "0");
    saved.set_key_value("flush_into_support", new ConfigOptionBool(support));
    auto restored = saved;
    normalize_flush_options(restored, {true, false});
    CHECK(restored.diff(saved).empty());
}

TEST_CASE("Target printer identity resolves an inherited i8 profile", "[FlushOptionMigration]")
{
    PresetBundle bundle;
    auto config = bundle.printers.default_preset().config;
    config.set_deserialize_strict("printer_model", "SPARKX i8");
    bundle.printers.load_preset("", "i8 system", config);
    bundle.printers.get_selected_preset().is_system = true;
    config.set_deserialize_strict("inherits", "i8 system");
    config.set_deserialize_strict("printer_model", "");
    bundle.printers.load_preset("", "renamed user profile", config);
    const auto identity = bundle.printer_model_identity(bundle.printers.get_edited_preset());
    const auto separator = identity.find('\n');
    REQUIRE(separator != std::string::npos);
    CHECK(identity.substr(separator + 1) == "SPARKX i8");
}

TEST_CASE("Plate and object migration normalizes only effective differences", "[FlushOptionMigration][FlushOptionOverrides]")
{
    auto process = DynamicPrintConfig::full_print_config();
    process.set_deserialize_strict("enable_prime_tower", "1");
    process.set_deserialize_strict("flush_into_skeleton", "0");
    auto system = process;
    DynamicPrintConfig plate;
    plate.set_deserialize_strict("enable_prime_tower", "0");
    REQUIRE(adapt_flush_option_overrides(plate, process, false, {true, false}, system));
    CHECK_FALSE(plate.opt_bool("enable_prime_tower"));
    CHECK(plate.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(process.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(plate.has("layer_height"));
    auto parent = process;
    parent.apply(plate);
    DynamicPrintConfig object;
    object.set_deserialize_strict("flush_into_infill", "1");
    adapt_flush_option_overrides(object, parent, false, {true, false}, system);
    CHECK_FALSE(object.opt_bool("flush_into_infill"));
    CHECK_FALSE(object.has("layer_height"));
    const auto saved = object;
    adapt_flush_option_overrides(object, parent, true, {true, false}, system);
    CHECK(object.diff(saved).empty());
}

TEST_CASE("Target printer owns in-plate capability after loading project settings", "[FlushOptionMigration]")
{
    const bool in_plate = GENERATE(false, true);
    PresetBundle bundle;
    bundle.filament_presets = {bundle.filaments.get_selected_preset_name()};
    bundle.printers.get_edited_preset().config.set_key_value("prime_tower_toolchange_at_start", new ConfigOptionBool(in_plate));
    bundle.project_config.set_key_value("prime_tower_toolchange_at_start", new ConfigOptionBool(!in_plate));
    CHECK(bundle.full_config().opt_bool("prime_tower_toolchange_at_start") == in_plate);
}

TEST_CASE("Embedded project presets reopen explicit receiver choices", "[FlushOptionMigration][FlushOptionRestore][FlushOptionPersistence]")
{
    const bool support = GENERATE(false, true);
    PresetBundle original;
    auto saved = original.prints.default_preset().config;
    saved.set_deserialize_strict("enable_prime_tower", "0");
    saved.set_deserialize_strict("flush_into_skeleton", "0");
    saved.set_deserialize_strict("flush_into_infill", "0");
    saved.set_key_value("flush_into_support", new ConfigOptionBool(support));
    original.prints.load_external_preset("saved.3mf", "saved.3mf", "receiver choices", saved,
        {"enable_prime_tower", "flush_into_infill", "flush_into_skeleton", "flush_into_support"},
        PresetCollection::LoadAndSelect::Always);
    auto embedded = original.prints.get_project_embedded_presets();
    REQUIRE_FALSE(embedded.empty());
    PresetBundle reopened;
    PresetsConfigSubstitutions substitutions;
    reopened.prints.load_project_embedded_presets(embedded, PRESET_PRINT_NAME, substitutions,
                                                ForwardCompatibilitySubstitutionRule::Enable);
    reopened.prints.load_external_preset("saved.3mf", "saved.3mf", "receiver choices", saved,
        {"enable_prime_tower", "flush_into_infill", "flush_into_skeleton", "flush_into_support"},
        PresetCollection::LoadAndSelect::Always);
    auto& restored = reopened.prints.get_edited_preset().config;
    normalize_flush_options(restored, {true, false});
    CHECK_FALSE(restored.opt_bool("enable_prime_tower"));
    CHECK_FALSE(restored.opt_bool("flush_into_skeleton"));
    CHECK_FALSE(restored.opt_bool("flush_into_infill"));
    CHECK(restored.opt_bool("flush_into_support") == support);
    for (auto* preset : embedded) delete preset;
}

TEST_CASE("Skeleton routing follows tower and in-plate settings across printer models", "[FlushOptionMigration][FlushOptionUI]")
{
    const bool tower = GENERATE(false, true);
    const bool in_plate = GENERATE(false, true);
    auto process = DynamicPrintConfig::full_print_config();
    process.set_key_value("enable_prime_tower", new ConfigOptionBool(tower));
    process.set_deserialize_strict("flush_into_infill", "0");
    process.set_deserialize_strict("flush_into_objects", "0");
    process.set_deserialize_strict("flush_into_skeleton", "0");
    CHECK(flush_option_availability(process, in_plate).skeleton == (tower != in_plate));

    PrintConfig config;
    config.enable_prime_tower.value = tower;
    config.prime_tower_toolchange_at_start.value = in_plate;
    for (const char* model : {"Creality K2 Plus", "SPARKX i8", "SPARKX i7"}) {
        CAPTURE(model, tower, in_plate);
        config.printer_model.value = model;
        CHECK(with_tower_skeleton_capability(config) == (tower && !in_plate));
    }
}

TEST_CASE("Shared object defaults inherit each plate without depending on plate order", "[FlushOptionMigration][SharedPlateMigration]")
{
    const bool reverse = GENERATE(false, true);
    auto no_tower = DynamicPrintConfig::full_print_config();
    no_tower.set_deserialize_strict("enable_prime_tower", "0");
    no_tower.set_deserialize_strict("flush_into_infill", "0");
    no_tower.set_deserialize_strict("flush_into_skeleton", "1");
    auto tower = no_tower;
    tower.set_deserialize_strict("enable_prime_tower", "1");
    tower.set_deserialize_strict("flush_into_skeleton", "0");
    DynamicPrintConfig object;
    object.set_deserialize_strict("flush_into_skeleton", "0");
    object.set_deserialize_strict("flush_into_support", "0");
    const std::vector<DynamicPrintConfig> parents = reverse ?
        std::vector<DynamicPrintConfig>{tower, no_tower} : std::vector<DynamicPrintConfig>{no_tower, tower};
    REQUIRE(adapt_flush_object_overrides(object, parents, false, {true, false}, no_tower));
    auto on_plate = tower;
    on_plate.apply(object);
    auto off_plate = no_tower;
    off_plate.apply(object);
    CHECK_FALSE(on_plate.opt_bool("flush_into_skeleton"));
    CHECK(off_plate.opt_bool("flush_into_skeleton"));
    CHECK(on_plate.opt_bool("flush_into_support"));
    CHECK(off_plate.opt_bool("flush_into_support"));
}
