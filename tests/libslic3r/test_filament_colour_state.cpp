#include <catch2/catch.hpp>

#include "libslic3r/PresetBundle.hpp"

using namespace Slic3r;

TEST_CASE("Filament appearance follows physical slots and preserves nozzle mapping", "[FilamentColourState]")
{
    PresetBundle bundle;
    bundle.set_num_filaments(3, "#FF0000FF");
    auto& config = bundle.project_config;
    REQUIRE(config.option<ConfigOptionStrings>("filament_multi_colour") != nullptr);
    REQUIRE(config.option<ConfigOptionStrings>("filament_colour_type") != nullptr);
    const std::vector<std::string> appearances{
        "#FF0000FF #00FF00FF", "#FF0000FF", "#FF0000FF #0000FF80"};
    config.option<ConfigOptionStrings>("filament_multi_colour")->values = appearances;
    config.option<ConfigOptionStrings>("filament_colour_type")->values = {"0", "1", "1"};
    config.option<ConfigOptionInts>("filament_map")->values = {2, 1, 2};
    config.option<ConfigOptionInts>("filament_volume_map")->values = {0, 1, 0};

    SECTION("Deleting the middle slot retains the two distinct appearances with the same first colour") {
        bundle.update_num_filaments(1);
        REQUIRE(bundle.filament_presets.size() == 2);
        REQUIRE(config.option<ConfigOptionStrings>("filament_multi_colour")->values ==
                std::vector<std::string>{appearances[0], appearances[2]});
        REQUIRE(config.option<ConfigOptionStrings>("filament_colour_type")->values ==
                std::vector<std::string>{"0", "1"});
        REQUIRE(config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{2, 2});
        REQUIRE(config.option<ConfigOptionInts>("filament_volume_map")->values == std::vector<int>{0, 0});
    }

    SECTION("Appending a solid slot leaves existing gradient and nozzle assignments intact") {
        bundle.set_num_filaments(4, "#ABCDEF80");
        REQUIRE(config.option<ConfigOptionStrings>("filament_multi_colour")->values ==
                std::vector<std::string>{appearances[0], appearances[1], appearances[2], "#ABCDEF80"});
        REQUIRE(config.option<ConfigOptionStrings>("filament_colour_type")->values ==
                std::vector<std::string>{"0", "1", "1", "1"});
        REQUIRE(config.option<ConfigOptionInts>("filament_map")->values == std::vector<int>{2, 1, 2, 1});
        REQUIRE(config.option<ConfigOptionInts>("filament_volume_map")->values == std::vector<int>{0, 1, 0, 0});
    }

    SECTION("Configuration serialization preserves every RGBA stop and the gradient flag") {
        DynamicPrintConfig restored;
        for (const char* key : {"filament_colour", "filament_multi_colour", "filament_colour_type"}) {
            restored.set_deserialize_strict(key, config.option(key)->serialize());
            REQUIRE(*restored.option(key) == *config.option(key));
        }
    }
}

namespace {

TextureMappingZone palette_transaction_zone(const std::vector<unsigned int> &ids, uint64_t stable_id)
{
    TextureMappingZone zone;
    zone.stable_id = stable_id;
    zone.component_ids = ids;
    for (unsigned int id : ids) {
        zone.sidewall_options.component_surface_offsets_mm.push_back(float(id) * .05f);
        zone.sidewall_options.component_angles_deg.push_back(float(id) * 10.f);
        zone.sidewall_options.component_strength_pct.push_back(90.f + float(id));
        zone.sidewall_options.component_minimum_offset_pct.push_back(float(id));
        zone.sidewall_options.component_transmission_distances_mm.push_back(1.f + float(id) * .1f);
    }
    return zone;
}

std::vector<std::vector<float>> transaction_component_options(const TextureMappingZone &zone)
{
    const auto &options = zone.sidewall_options;
    // Canonical JSON omits all-zero TD arrays; empty means the same default.
    const auto td = options.component_transmission_distances_mm.empty() ?
        std::vector<float>(zone.component_ids.size(), 0.f) : options.component_transmission_distances_mm;
    return {options.component_surface_offsets_mm, options.component_angles_deg,
            options.component_strength_pct, options.component_minimum_offset_pct, td};
}

struct TexturePaletteTransactionFixture {
    PresetBundle bundle;
    TextureMappingZone original;
    TextureMappingZone second;

    explicit TexturePaletteTransactionFixture(const std::vector<unsigned int> &ids = {4, 2, 1, 3})
        : original(palette_transaction_zone(ids, 851)),
          second(palette_transaction_zone({1, 4}, 852))
    {
        REQUIRE(bundle.set_num_filaments(4));
        const std::vector<std::string> colors {"#00FFFF", "#FF00FF", "#FFFF00", "#FFFFFF"};
        bundle.project_config.option<ConfigOptionStrings>("filament_colour", true)->values = colors;
        bundle.mixed_filaments.add_custom_filament(1, 2, 50, colors);
        REQUIRE(bundle.mixed_filaments.virtual_count() == 1);
        REQUIRE(bundle.texture_mapping.try_replace_zones({original, second}, {4, 1}));
        const auto store = [&](const char *key, const std::string &value) {
            bundle.project_config.option<ConfigOptionString>(key, true)->value = value;
            bundle.prints.get_edited_preset().config.option<ConfigOptionString>(key, true)->value = value;
        };
        store("mixed_filament_definitions", bundle.mixed_filaments.serialize_custom_entries());
        store("texture_mapping_definitions", bundle.texture_mapping.serialize_definitions());
        bundle.consume_last_filament_id_remap();
    }
};

void require_transaction_texture_state(const TexturePaletteTransactionFixture &fixture,
                                       size_t physical_count,
                                       const std::vector<unsigned int> &components,
                                       const std::vector<unsigned int> &second_components,
                                       const std::vector<size_t> &retained,
                                       bool fallback = false)
{
    const PresetBundle &bundle = fixture.bundle;
    REQUIRE(bundle.filament_presets.size() == physical_count);
    REQUIRE(bundle.mixed_filaments.virtual_count() == 1);
    REQUIRE(bundle.texture_mapping.has_layout_for({physical_count, 1}));
    REQUIRE(bundle.texture_mapping.zone_count() == 2);
    const auto *zone = bundle.texture_mapping.zone_from_stable_id(fixture.original.stable_id);
    const auto *second = bundle.texture_mapping.zone_from_stable_id(fixture.second.stable_id);
    REQUIRE(zone != nullptr);
    REQUIRE(second != nullptr);
    REQUIRE(zone->ready_for_assignment());
    REQUIRE(second->ready_for_assignment());
    CHECK(zone->component_ids == components);
    CHECK(second->component_ids == second_components);
    CHECK(bundle.texture_mapping.zones()[0].stable_id == fixture.original.stable_id);
    CHECK(bundle.texture_mapping.zones()[1].stable_id == fixture.second.stable_id);
    REQUIRE(zone->zone_id_1based.has_value());
    REQUIRE(second->zone_id_1based.has_value());
    CHECK(*zone->zone_id_1based == physical_count + 2);
    CHECK(*second->zone_id_1based == physical_count + 3);
    for (int layer : {0, 1, 2, 7})
        CHECK(bundle.texture_mapping.resolve_zone_component(*zone->zone_id_1based, layer) ==
              components[size_t(layer) % components.size()]);

    const auto actual = transaction_component_options(*zone);
    if (fallback) {
        CHECK(actual == std::vector<std::vector<float>>{
            {zone->sidewall_options.maximum_inset_mm}, {0.f}, {100.f}, {0.f}, {0.f}});
    } else {
        const auto before = transaction_component_options(fixture.original);
        for (size_t group = 0; group < before.size(); ++group) {
            std::vector<float> expected;
            for (size_t index : retained) {
                REQUIRE(index < before[group].size());
                expected.push_back(before[group][index]);
            }
            CHECK(actual[group] == expected);
        }
    }
    const std::string definitions = bundle.texture_mapping.serialize_definitions();
    REQUIRE(bundle.project_config.opt_string("texture_mapping_definitions") == definitions);
    REQUIRE(bundle.prints.get_edited_preset().config.opt_string("texture_mapping_definitions") == definitions);
    TextureMappingManager reopened;
    REQUIRE(reopened.load_definitions(definitions, {physical_count, 1}).supported());
    REQUIRE(reopened.zone_from_stable_id(fixture.original.stable_id) != nullptr);
    CHECK(reopened.zone_from_stable_id(fixture.original.stable_id)->component_ids == components);
    CHECK(reopened.runtime_id_for_stable_id(fixture.original.stable_id) == zone->zone_id_1based);
    CHECK(reopened.serialize_definitions() == definitions);
}

std::vector<unsigned int> require_texture_suffix_remap(PresetBundle &bundle,
                                                      size_t old_physical_count,
                                                      size_t physical_count)
{
    const auto remap = bundle.consume_last_filament_id_remap();
    // One allocated mixed slot and both Texture slots remain addressable.
    REQUIRE(remap.size() == old_physical_count + 3);
    CHECK(remap[old_physical_count] == physical_count + 1);
    CHECK(remap[old_physical_count + 1] == physical_count + 2);
    CHECK(remap[old_physical_count + 2] == physical_count + 3);
    CHECK(bundle.consume_last_filament_id_remap().empty());
    return remap;
}

} // namespace

TEST_CASE("Indexed physical deletions publish one-component Texture definitions and complete suffix remaps",
          "[FilamentColourState][texture_mapping][physical-component-removal]")
{
    TexturePaletteTransactionFixture fixture;
    for (size_t count : {size_t(3), size_t(2), size_t(1)}) {
        CAPTURE(count);
        REQUIRE(fixture.bundle.update_num_filaments(unsigned(count)));
        const std::vector<unsigned int> ids = count == 3 ? std::vector<unsigned int>{2, 1, 3} :
            count == 2 ? std::vector<unsigned int>{2, 1} : std::vector<unsigned int>{1};
        const std::vector<size_t> retained = count == 3 ? std::vector<size_t>{1, 2, 3} :
            count == 2 ? std::vector<size_t>{1, 2} : std::vector<size_t>{2};
        require_transaction_texture_state(fixture, count, ids, {1}, retained);
        require_texture_suffix_remap(fixture.bundle, count + 1, count);
    }
}

TEST_CASE("A count-only physical shrink from four slots to one persists the repaired Texture palette",
          "[FilamentColourState][texture_mapping][physical-component-removal]")
{
    const bool only_removed_component = GENERATE(false, true);
    TexturePaletteTransactionFixture fixture(only_removed_component ?
        std::vector<unsigned int>{4} : std::vector<unsigned int>{4, 2, 1, 3});
    REQUIRE(fixture.bundle.set_num_filaments(1));
    require_transaction_texture_state(fixture, 1, {1}, {1}, {2}, only_removed_component);
    const auto remap = require_texture_suffix_remap(fixture.bundle, 4, 1);
    // GUI object/volume/paint assignments to either old Texture suffix use this
    // authoritative remap, preserving the stable zone rather than physical F1.
    CHECK(remap[5] == *fixture.bundle.texture_mapping.runtime_id_for_stable_id(851));
    CHECK(remap[6] == *fixture.bundle.texture_mapping.runtime_id_for_stable_id(852));
}

TEST_CASE("A middle physical deletion preserves survivor Texture values with or without a physical merge target",
          "[FilamentColourState][texture_mapping][physical-component-removal]")
{
    const bool replacement = GENERATE(false, true);
    TexturePaletteTransactionFixture fixture({2, 4, 1, 3});
    REQUIRE(fixture.bundle.update_num_filaments(1, replacement ? 3 : -1));
    require_transaction_texture_state(fixture, 3, {3, 1, 2}, {1, 3}, {1, 2, 3});
    const auto remap = require_texture_suffix_remap(fixture.bundle, 4, 3);
    CHECK(remap[2] == 2);
    CHECK(remap[3] == 3);
    if (replacement)
        CHECK(remap[1] == 3);
}

TEST_CASE("Deleting a Zone's sole selected physical slot falls back without disabling its stable Texture slot",
          "[FilamentColourState][texture_mapping][physical-component-removal]")
{
    TexturePaletteTransactionFixture fixture({2});
    REQUIRE(fixture.bundle.update_num_filaments(1));
    require_transaction_texture_state(fixture, 3, {1}, {1, 3}, {}, true);
    require_texture_suffix_remap(fixture.bundle, 4, 3);
}

TEST_CASE("A Texture palette can shrink to one physical and later explicitly resume multiple components",
          "[FilamentColourState][texture_mapping][physical-component-removal]")
{
    TexturePaletteTransactionFixture fixture;
    REQUIRE(fixture.bundle.set_num_filaments(1));
    require_transaction_texture_state(fixture, 1, {1}, {1}, {2});
    require_texture_suffix_remap(fixture.bundle, 4, 1);
    const unsigned int previous_binding =
        *fixture.bundle.texture_mapping.runtime_id_for_stable_id(fixture.original.stable_id);

    REQUIRE(fixture.bundle.set_num_filaments(4));
    // Adding physical slots offers choices; it does not silently reselect them.
    require_transaction_texture_state(fixture, 4, {1}, {1}, {2});
    const auto remap = require_texture_suffix_remap(fixture.bundle, 1, 4);
    const auto expanded_binding =
        fixture.bundle.texture_mapping.runtime_id_for_stable_id(fixture.original.stable_id);
    REQUIRE(expanded_binding.has_value());
    REQUIRE(previous_binding <= remap.size());
    CHECK(remap[previous_binding - 1] == *expanded_binding);

    auto zones = fixture.bundle.texture_mapping.zones();
    zones.front().component_ids = {1, 2};
    auto &options = zones.front().sidewall_options;
    options.component_surface_offsets_mm.resize(2, options.maximum_inset_mm);
    options.component_angles_deg.resize(2, 0.f);
    options.component_strength_pct.resize(2, 100.f);
    options.component_minimum_offset_pct.resize(2, 0.f);
    options.component_transmission_distances_mm.resize(2, 0.f);
    REQUIRE(fixture.bundle.texture_mapping.try_replace_zones(std::move(zones), {4, 1}));
    const auto *zone = fixture.bundle.texture_mapping.zone_from_stable_id(fixture.original.stable_id);
    REQUIRE(zone != nullptr);
    REQUIRE(zone->ready_for_assignment());
    CHECK(zone->component_ids == std::vector<unsigned int>{1, 2});
    CHECK(zone->zone_id_1based == expanded_binding);
    for (int layer = 0; layer < 8; ++layer)
        CHECK(fixture.bundle.texture_mapping.resolve_zone_component(*expanded_binding, layer) ==
              unsigned(1 + layer % 2));
    CHECK(zone->sidewall_options.component_transmission_distances_mm ==
          std::vector<float>{fixture.original.sidewall_options.component_transmission_distances_mm[2], 0.f});
    TextureMappingManager reopened;
    REQUIRE(reopened.load_definitions(fixture.bundle.texture_mapping.serialize_definitions(), {4, 1}).supported());
    REQUIRE(reopened.zone_from_stable_id(fixture.original.stable_id) != nullptr);
    CHECK(reopened.zone_from_stable_id(fixture.original.stable_id)->ready_for_assignment());
    CHECK(reopened.zone_from_stable_id(fixture.original.stable_id)->component_ids ==
          std::vector<unsigned int>{1, 2});
    CHECK(reopened.runtime_id_for_stable_id(fixture.original.stable_id) == expanded_binding);
}

TEST_CASE("Filament count transactions keep the active printer's flush matrices", "[FilamentColourState][19155]")
{
    PresetBundle bundle;
    bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter", true)->values = {0.4, 0.6};
    REQUIRE(bundle.set_num_filaments(2, "#123456"));
    auto& matrix = bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values;
    matrix = {0., 11., 12., 0., 0., 21., 22., 0.};
    REQUIRE(bundle.set_num_filaments(3, "#654321"));
    REQUIRE(matrix.size() == 18);
    CHECK(matrix[1] == 11.);
    CHECK(matrix[10] == 21.);
    REQUIRE(bundle.update_num_filaments(2));
    CHECK(matrix == std::vector<double>{0., 11., 12., 0., 0., 21., 22., 0.});
}

TEST_CASE("Both K3 diameter modes preserve old differences and resize a single shared table", "[FilamentColourState][19187]")
{
    const bool multi = GENERATE(false, true);
    CAPTURE(multi);
    PresetBundle bundle;
    auto& printer = bundle.printers.get_edited_preset().config;
    printer.set_key_value("printer_model", new ConfigOptionString("Creality K3"));
    printer.set_key_value("printer_variant", new ConfigOptionString(multi ? "0.4" : "0.2"));
    printer.set_key_value("printer_nozzle_types", new ConfigOptionStrings{"Direct Drive Standard"});
    printer.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    printer.set_key_value("support_filament_nozzle_mapping", new ConfigOptionBool(true));
    printer.option<ConfigOptionFloats>("nozzle_diameter", true)->values =
        multi ? std::vector<double>{0.2, 0.4, 0.4, 0.6} : std::vector<double>(4, 0.2);
    bundle.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = multi;
    REQUIRE(bundle.set_num_filaments(2, "#123456"));
    auto& matrix = bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values;
    REQUIRE(matrix.size() == 4);
    const std::vector<double> original{0., 545., 258., 0.};
    matrix = original;
    for (int p = 1; p < 4; ++p)
        matrix.insert(matrix.end(), original.begin(), original.end());
    matrix[5] = 999.;
    bundle.update_multi_material_filament_presets();
    REQUIRE(matrix.size() == 16);
    CHECK(matrix[5] == 999.);
    matrix[5] = original[1];
    bundle.update_multi_material_filament_presets();
    REQUIRE(matrix == original);

    REQUIRE(bundle.set_num_filaments(3, "#654321"));
    REQUIRE(matrix.size() == 9);
    CHECK(matrix[1] == 545.);
    CHECK(matrix[3] == 258.);
    matrix[2] = 321.;
    matrix[6] = 123.;
    REQUIRE(bundle.update_num_filaments(1));
    CHECK(matrix == std::vector<double>{0., 321., 123., 0.});
}

TEST_CASE("Nozzle comparisons reuse validated rows during filament changes", "[FilamentColourState][19155]")
{
    DynamicPrintConfig reference, edited;
    const std::string normal = "Direct Drive Standard";
    const std::string high = "Direct Drive High Flow";
    reference.option<ConfigOptionStrings>("print_nozzle_types", true)->values = {normal, high};
    edited.option<ConfigOptionStrings>("print_nozzle_types", true)->values = {high, normal};
    reference.option<ConfigOptionFloats>("outer_wall_speed", true)->values = {60., 90.};
    edited.option<ConfigOptionFloats>("outer_wall_speed", true)->values = {90., 60.};
    reference.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {20.};
    edited.option<ConfigOptionFloats>("initial_layer_speed", true)->values = {25., 20.};
    const auto table = NozzleParameterTable::Process;
    std::vector<PresetVariantOptionDiff> diff;

    SECTION("Reordered rows and shared defaults retain their identity") {
        const NozzleParameterComparison pass(reference, reference, edited, edited, table);
        REQUIRE(pass.valid());
        REQUIRE(pass.compare("initial_layer_speed", diff));
        REQUIRE(diff.size() == 1);
        CHECK(diff.front().extruder_variant == high);
        CHECK(diff.front().reference_index == 0);
        CHECK(diff.front().edited_index == 0);
        REQUIRE(pass.compare("outer_wall_speed", diff));
        CHECK(diff.empty());
    }
    SECTION("An incompatible identity never falls back to row position") {
        edited.option<ConfigOptionStrings>("print_nozzle_types")->values[0] = "Direct Drive Hybrid";
        CHECK_FALSE(compare_nozzle_parameter_option_by_identity(reference, reference, edited, edited,
                                                               table, "outer_wall_speed", diff));
        CHECK(diff.empty());
    }
    SECTION("An invalid unrelated column still invalidates the whole comparison") {
        edited.option<ConfigOptionFloats>("initial_layer_speed")->values.push_back(10.);
        const NozzleParameterComparison pass(reference, reference, edited, edited, table);
        CHECK_FALSE(pass.valid());
        CHECK_FALSE(pass.compare("outer_wall_speed", diff));
    }
}
