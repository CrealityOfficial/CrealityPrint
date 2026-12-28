#include <catch2/catch.hpp>

#include <algorithm>

#include "libslic3r/FilamentManagerInitialization.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/VirtualFilamentResolver.hpp"

using namespace Slic3r;

namespace {

const std::vector<std::string> startup_colors {
    "#00FFFF", "#FF00FF", "#FFFF00", "#FFFFFF"
};

DynamicPrintConfig startup_config(const std::string &mixed_definitions = {},
                                 const std::string &texture_definitions = {})
{
    DynamicPrintConfig config;
    config.set_key_value("filament_colour", new ConfigOptionStrings(startup_colors));
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed_definitions));
    config.set_key_value("texture_mapping_definitions", new ConfigOptionString(texture_definitions));
    return config;
}

MixedFilamentManager persisted_mixed()
{
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, startup_colors);
    return mixed;
}

MixedFilamentManager double_wall_chart_mixed()
{
    MixedFilamentManager mixed;
    // F5..F60 are public double-wall recipes; F61/F62 remain public
    // reference mixtures. Private inner-wall helpers occupy F63..F116.
    for (size_t i = 0; i < 56; ++i)
        mixed.add_custom_filament(1, 1, 0, startup_colors);
    mixed.add_custom_filament(1, 2, 50, startup_colors);
    mixed.add_custom_filament(3, 4, 50, startup_colors);
    mixed.mixed_filaments()[54].inner_wall_filaments = {61};
    mixed.mixed_filaments()[55].inner_wall_filaments = {62};
    for (size_t i = 0; i < 54; ++i) {
        mixed.add_custom_filament(2, 3, 50, startup_colors);
        auto &rows = mixed.mixed_filaments();
        rows.back().internal = true;
        rows.back().inner_wall_owner_stable_id = rows[i].stable_id;
        rows[i].inner_wall_filaments = {unsigned(63 + i)};
    }
    return mixed;
}

TextureMappingZone startup_zone(uint64_t stable_id = 101)
{
    TextureMappingZone zone;
    zone.stable_id = stable_id;
    zone.component_ids = {1, 2, 3, 4};
    return zone;
}

} // namespace

TEST_CASE("Startup restores mixed and Texture managers before the first Texture edit",
          "[texture_mapping][filament-initialization]")
{
    MixedFilamentManager persisted = persisted_mixed();
    const DynamicPrintConfig config = startup_config(persisted.serialize_custom_entries());
    MixedFilamentManager mixed;
    TextureMappingManager texture;
    // Preset initialization precedes the Sidebar's persisted mixed definitions.
    // No physical filament add/delete transaction occurs in this regression.
    texture.reset({4, 0});
    const auto loaded = initialize_runtime_filament_managers(config, 4, mixed, texture);
    REQUIRE(loaded.state == TextureMappingDocumentState::Empty);
    REQUIRE(mixed.virtual_count() == 1);
    const TextureMappingIdContext context = texture_mapping_id_context(4, mixed);
    REQUIRE(texture.has_layout_for(context));
    REQUIRE(texture.zone_count() == 0);

    TextureMappingManager candidate = texture;
    const TextureMappingZone zone = startup_zone();
    REQUIRE(candidate.try_replace_zones({zone}, context));
    REQUIRE(candidate.runtime_id_for_stable_id(zone.stable_id).has_value());
    CHECK(*candidate.runtime_id_for_stable_id(zone.stable_id) == 6);
    const auto remap = build_texture_mapping_runtime_id_remap(context, texture, candidate);
    REQUIRE(remap.has_value());
    CHECK((*remap == std::vector<unsigned int>{1, 2, 3, 4, 5}));
    VirtualFilamentResolver resolver(4, mixed, candidate);
    REQUIRE(resolver.ready());
    CHECK(resolver.resolve(5).kind == VirtualFilamentKind::FullSpectrum);
    CHECK(resolver.resolve(6).kind == VirtualFilamentKind::TextureMappingZone);
    CHECK(resolver.resolve(6).status == VirtualFilamentStatus::Ready);
}

TEST_CASE("Empty startup definitions replace both managers without retaining earlier rows",
          "[texture_mapping][filament-initialization]")
{
    MixedFilamentManager mixed = persisted_mixed();
    // clear_custom_entries intentionally retains complete auto rows. Startup
    // initialization must instead replace its destination with a fresh snapshot.
    mixed.mixed_filaments().front().custom = false;
    TextureMappingManager texture;
    REQUIRE(texture.try_replace_zones({startup_zone()}, {4, 1}));
    DynamicPrintConfig config = startup_config();
    size_t num_physical = 4;

    SECTION("physical-only project") {}
    SECTION("empty physical palette") {
        num_physical = 0;
        config.set_key_value("filament_colour", new ConfigOptionStrings(std::vector<std::string>{}));
    }

    const auto loaded = initialize_runtime_filament_managers(config, num_physical, mixed, texture);
    CHECK(loaded.state == TextureMappingDocumentState::Empty);
    CHECK(mixed.mixed_filaments().empty());
    CHECK(mixed.virtual_count() == 0);
    CHECK(texture.zone_count() == 0);
    CHECK(texture.has_layout_for({num_physical, 0}));
    CHECK(texture.serialize_definitions().empty());
}

TEST_CASE("Startup retains persisted Texture identity and does not rewrite filament assignments",
          "[texture_mapping][filament-initialization]")
{
    MixedFilamentManager persisted = persisted_mixed();
    TextureMappingManager persisted_texture;
    const TextureMappingZone zone = startup_zone(705);
    REQUIRE(persisted_texture.try_replace_zones({zone}, {4, 1}));
    const std::string texture_definitions = persisted_texture.serialize_definitions();
    DynamicPrintConfig config = startup_config(persisted.serialize_custom_entries(), texture_definitions);
    config.set_key_value("wall_filament", new ConfigOptionInt(6));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
    config.set_key_value("support_filament", new ConfigOptionInt(5));
    const DynamicPrintConfig before = config;
    MixedFilamentManager mixed;
    TextureMappingManager texture;

    const auto loaded = initialize_runtime_filament_managers(config, 4, mixed, texture);
    REQUIRE(loaded.state == TextureMappingDocumentState::Ready);
    REQUIRE(texture.has_layout_for({4, 1}));
    REQUIRE(texture.zone_from_stable_id(zone.stable_id) != nullptr);
    CHECK(texture.runtime_id_for_stable_id(zone.stable_id) ==
          persisted_texture.runtime_id_for_stable_id(zone.stable_id));
    CHECK(texture.serialize_definitions() == texture_definitions);
    CHECK(config.diff(before).empty());
    CHECK(config.opt_int("wall_filament") == 6);
    CHECK(config.opt_int("sparse_infill_filament") == 2);
    CHECK(config.opt_int("support_filament") == 5);
}

TEST_CASE("Incomplete disabled mixed rows retain their startup namespace slots",
          "[texture_mapping][filament-initialization]")
{
    MixedFilamentManager persisted = persisted_mixed();
    persisted.add_custom_filament(3, 4, 50, startup_colors);
    MixedFilament &missing = persisted.mixed_filaments().back();
    missing.component_b = 0;
    missing.enabled = false;
    REQUIRE(persisted.virtual_count() == 2);
    TextureMappingManager persisted_texture;
    const TextureMappingZone zone = startup_zone(706);
    REQUIRE(persisted_texture.try_replace_zones({zone}, {4, 2}));
    const DynamicPrintConfig config = startup_config(
        persisted.serialize_custom_entries(), persisted_texture.serialize_definitions());
    MixedFilamentManager mixed;
    TextureMappingManager texture;

    REQUIRE(initialize_runtime_filament_managers(config, 4, mixed, texture).supported());
    REQUIRE(mixed.virtual_count() == 2);
    REQUIRE(texture.has_layout_for({4, 2}));
    REQUIRE(texture.runtime_id_for_stable_id(zone.stable_id).has_value());
    CHECK(*texture.runtime_id_for_stable_id(zone.stable_id) == 7);
    const MixedFilament *restored = mixed.mixed_filament_from_id(6, 4);
    REQUIRE(restored != nullptr);
    CHECK(restored->component_b == 0);
    CHECK_FALSE(restored->enabled);
    CHECK_FALSE(restored->is_available(4));
    VirtualFilamentResolver resolver(4, mixed, texture);
    CHECK(resolver.resolve(6).kind == VirtualFilamentKind::FullSpectrum);
    CHECK(resolver.resolve(6).status == VirtualFilamentStatus::BrokenDefinition);
    CHECK(resolver.resolve(7).kind == VirtualFilamentKind::TextureMappingZone);
}

TEST_CASE("Startup preserves protected Texture documents while restoring the mixed prefix",
          "[texture_mapping][filament-initialization]")
{
    MixedFilamentManager persisted = persisted_mixed();
    const std::string protected_definitions = " {\"schema\":99, \"zones\":[]} ";
    const DynamicPrintConfig config = startup_config(
        persisted.serialize_custom_entries(), protected_definitions);
    MixedFilamentManager mixed;
    TextureMappingManager texture;

    const auto loaded = initialize_runtime_filament_managers(config, 4, mixed, texture);
    CHECK(loaded.state == TextureMappingDocumentState::ReadOnlyUnsupportedSchema);
    CHECK(mixed.virtual_count() == 1);
    CHECK(texture.read_only_protected());
    CHECK(texture.serialize_definitions() == protected_definitions);
    CHECK(config.opt_string("texture_mapping_definitions") == protected_definitions);
    CHECK(texture.layout().id_context == texture_mapping_id_context(4, mixed));
    CHECK(texture.layout().state == TextureMappingLayoutState::DocumentProtected);
}

TEST_CASE("Strict Texture remapping still rejects an uninitialized or shifted old namespace",
          "[texture_mapping][filament-initialization]")
{
    const TextureMappingIdContext current_context {4, 1};
    TextureMappingManager old_texture;
    old_texture.reset({4, 0});
    const TextureMappingZone zone = startup_zone(707);

    SECTION("stale empty manager") {}
    SECTION("existing Texture ID would collide with restored mixed ID") {
        REQUIRE(old_texture.try_replace_zones({zone}, {4, 0}));
        REQUIRE(old_texture.runtime_id_for_stable_id(zone.stable_id).has_value());
        CHECK(*old_texture.runtime_id_for_stable_id(zone.stable_id) == 5);
    }

    const std::string old_definitions = old_texture.serialize_definitions();
    TextureMappingManager candidate = old_texture;
    REQUIRE(candidate.try_replace_zones({zone}, current_context));
    REQUIRE(candidate.runtime_id_for_stable_id(zone.stable_id).has_value());
    CHECK(*candidate.runtime_id_for_stable_id(zone.stable_id) == 6);
    CHECK_FALSE(build_texture_mapping_runtime_id_remap(current_context, old_texture, candidate));
    CHECK(old_texture.has_layout_for({4, 0}));
    CHECK(old_texture.serialize_definitions() == old_definitions);
}

TEST_CASE("Startup accepts a double-wall chart with 58 public mixtures and 54 private helpers",
          "[texture_mapping][filament-initialization][hidden-mixed-capacity]")
{
    MixedFilamentManager persisted = double_wall_chart_mixed();
    REQUIRE(persisted.virtual_count() == 112);
    REQUIRE(persisted.public_virtual_span() == 58);
    const auto context = texture_mapping_id_context(4, persisted);
    REQUIRE(context.mixed_public_span.has_value());
    CHECK(context.effective_public_mixed_span() == 58);
    TextureMappingManager persisted_texture;
    persisted_texture.reset(context);
    bool with_texture = false;
    SECTION("no Texture zones") {}
    SECTION("Texture suffix starts after every private helper") {
        with_texture = true;
        REQUIRE(persisted_texture.try_replace_zones({startup_zone(708)}, context));
        CHECK(persisted_texture.runtime_id_for_stable_id(708) == 117);
    }
    DynamicPrintConfig config = startup_config(
        persisted.serialize_custom_entries(), persisted_texture.serialize_definitions());
    config.set_key_value("wall_filament", new ConfigOptionInt(61));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(62));
    const DynamicPrintConfig before = config;
    MixedFilamentManager mixed;
    TextureMappingManager texture;
    REQUIRE(initialize_runtime_filament_managers(config, 4, mixed, texture).supported());
    CHECK(config.diff(before).empty());
    REQUIRE(texture.has_layout_for(context));
    REQUIRE(texture.layout().executable());
    CHECK(texture.layout().total_runtime_channels == (with_texture ? 117 : 116));
    REQUIRE(mixed.virtual_count() == 112);
    CHECK(mixed.public_virtual_span() == 58);
    VirtualFilamentResolver resolver(4, mixed, texture);
    REQUIRE(resolver.ready());
    for (unsigned int id = 5; id <= 116; ++id) {
        CAPTURE(id);
        const auto *row = mixed.mixed_filament_from_id(id, 4);
        REQUIRE(row != nullptr);
        CHECK(row->stable_id == persisted.mixed_filament_from_id(id, 4)->stable_id);
        CHECK(row->internal == (id >= 63));
        CHECK(mixed.is_available(id, 4));
        CHECK(resolver.resolve(id).kind == VirtualFilamentKind::FullSpectrum);
        CHECK(resolver.resolve(id).status == VirtualFilamentStatus::Ready);
        if (id <= 58) {
            const unsigned int helper_id = id + 58;
            CHECK(mixed.resolve_inner_wall_filament(id, 4, 0) == helper_id);
            CHECK(mixed.owned_inner_wall_filament_id(row->stable_id, 4) == helper_id);
        }
    }
    CHECK(mixed.resolve_inner_wall_filament(59, 4, 0) == 61);
    CHECK(mixed.resolve_inner_wall_filament(60, 4, 0) == 62);
    CHECK(resolver.resolve_with_physical_candidates(61).potential_physical_ids_1based ==
          std::vector<unsigned int>{1, 2});
    CHECK(resolver.resolve_with_physical_candidates(62).potential_physical_ids_1based ==
          std::vector<unsigned int>{3, 4});
    CHECK(resolver.resolve_with_physical_candidates(116).potential_physical_ids_1based ==
          std::vector<unsigned int>{2, 3});
    if (with_texture) {
        CHECK(resolver.resolve(117).kind == VirtualFilamentKind::TextureMappingZone);
        CHECK(resolver.resolve(117).status == VirtualFilamentStatus::Ready);
    }

    // All 112 slots fit even when the legacy context treats helpers as public.
    const TextureMappingIdContext legacy_context {4, 112};
    CHECK_FALSE(legacy_context.mixed_public_span.has_value());
    CHECK(legacy_context.effective_public_mixed_span() == 112);
    CHECK(legacy_context != context);
    CHECK(checked_texture_mapping_layout(legacy_context, 0).executable());
}

TEST_CASE("Private mixed slots retain the complete 255-channel runtime bound",
          "[texture_mapping][filament-initialization][hidden-mixed-capacity]")
{
    const MixedFilamentManager mixed = double_wall_chart_mixed();
    const auto context = texture_mapping_id_context(4, mixed);
    const auto at_limit = checked_texture_mapping_layout(context, 139);
    REQUIRE(at_limit.executable());
    CHECK(at_limit.total_runtime_channels == 255);
    CHECK(at_limit.zone_id_for_index(138) == 255);
    const auto over_limit = checked_texture_mapping_layout(context, 140);
    CHECK(over_limit.state == TextureMappingLayoutState::ChannelLimitExceeded);
    CHECK_FALSE(over_limit.zone_id_for_index(139).has_value());

    std::vector<TextureMappingZone> zones;
    for (uint64_t i = 0; i < 139; ++i)
        zones.push_back(startup_zone(1000 + i));
    TextureMappingManager texture;
    REQUIRE(texture.try_replace_zones(zones, context));
    VirtualFilamentResolver resolver(4, mixed, texture);
    REQUIRE(resolver.ready());
    CHECK(resolver.resolve(116).status == VirtualFilamentStatus::Ready);
    CHECK(resolver.resolve(255).kind == VirtualFilamentKind::TextureMappingZone);
    CHECK(resolver.resolve(255).status == VirtualFilamentStatus::Ready);
    CHECK(resolver.resolve(256).kind == VirtualFilamentKind::Invalid);
    const std::string before = texture.serialize_definitions();
    zones.push_back(startup_zone(1139));
    CHECK_FALSE(texture.try_replace_zones(zones, context));
    CHECK(texture.serialize_definitions() == before);

    // The same runtime bound applies when the entire suffix consists of helpers.
    CHECK(checked_texture_mapping_layout({4, 251, 58}, 0).executable());
    CHECK(checked_texture_mapping_layout({4, 252, 58}, 0).state ==
          TextureMappingLayoutState::ChannelLimitExceeded);
}

TEST_CASE("Mixed recipes do not consume physical slots (#19294, #19278)",
          "[texture_mapping][filament-initialization][hidden-mixed-capacity]")
{
    CHECK(checked_texture_mapping_layout({64, 1}, 0).executable());
    CHECK(checked_texture_mapping_layout({64, 63}, 128).executable());
    CHECK(checked_texture_mapping_layout({64, 64}, 0).state == TextureMappingLayoutState::ChannelLimitExceeded);
    CHECK(checked_texture_mapping_layout({65, 0}, 0).state == TextureMappingLayoutState::ChannelLimitExceeded);

    MixedFilamentManager mixed;
    for (size_t i = 0; i < 92; ++i)
        mixed.add_custom_filament(1, 2, 50, startup_colors);
    TextureMappingManager texture;
    texture.reset(texture_mapping_id_context(4, mixed));
    REQUIRE(VirtualFilamentResolver(4, mixed, texture).ready());
    const auto last = mixed.mixed_filament_from_id(96, 4);
    REQUIRE(last != nullptr);
    const auto stable_id = last->stable_id;
    mixed.mixed_filaments().front().deleted = true;
    mixed.mixed_filaments().front().enabled = false;
    REQUIRE(texture.rebuild_layout(texture_mapping_id_context(4, mixed)));
    VirtualFilamentResolver resolver(4, mixed, texture);
    REQUIRE(resolver.ready());
    CHECK(resolver.resolve(95).stable_id == stable_id);
    CHECK(resolver.resolve(96).kind == VirtualFilamentKind::Invalid);
}

TEST_CASE("Public mixed capacity follows occupied IDs before and after helper normalization",
          "[texture_mapping][filament-initialization][hidden-mixed-capacity]")
{
    MixedFilamentManager mixed;
    for (size_t i = 0; i < 31; ++i) {
        mixed.add_custom_filament(1, 1, 0, startup_colors);
        mixed.add_custom_filament(2, 3, 50, startup_colors);
        auto &rows = mixed.mixed_filaments();
        auto &owner = rows[rows.size() - 2];
        rows.back().internal = true;
        rows.back().inner_wall_owner_stable_id = owner.stable_id;
        owner.inner_wall_filaments = {unsigned(mixed.total_filaments(4))};
    }
    REQUIRE(mixed.virtual_count() == 62);
    // The last public ID is F65 before normalization. Both layouts are valid.
    REQUIRE(mixed.public_virtual_span() == 61);
    REQUIRE(checked_texture_mapping_layout(texture_mapping_id_context(4, mixed), 0).executable());
    const uint64_t last_owner = mixed.mixed_filament_from_id(65, 4)->stable_id;
    const uint64_t last_helper = mixed.mixed_filament_from_id(66, 4)->stable_id;
    const auto remap = mixed.normalize_visible_filament_order(4);
    REQUIRE(remap.size() == 66);
    CHECK(remap[64] == 35);
    CHECK(remap[65] == 66);
    CHECK(mixed.public_virtual_span() == 31);
    const auto context = texture_mapping_id_context(4, mixed);
    TextureMappingManager texture;
    texture.reset(context);
    REQUIRE(texture.layout().executable());
    VirtualFilamentResolver resolver(4, mixed, texture);
    REQUIRE(resolver.ready());
    CHECK(resolver.resolve(35).stable_id == last_owner);
    CHECK(resolver.resolve(66).stable_id == last_helper);
    CHECK(resolver.resolve(66).status == VirtualFilamentStatus::Ready);
    CHECK(mixed.resolve_inner_wall_filament(35, 4, 0) == 66);
    CHECK(mixed.owned_inner_wall_filament_id(last_owner, 4) == 66);

    // A smaller interleaved layout is executable on both sides of the reorder.
    // Even though N/M and the Texture runtime ID stay fixed, the public span
    // changes and the old Texture snapshot must be rebuilt before resolution.
    MixedFilamentManager small;
    small.add_custom_filament(1, 1, 0, startup_colors);  // owner F5
    small.add_custom_filament(2, 3, 50, startup_colors); // helper F6
    small.add_custom_filament(3, 4, 50, startup_colors); // public F7
    small.mixed_filaments()[0].inner_wall_filaments = {6};
    small.mixed_filaments()[1].internal = true;
    small.mixed_filaments()[1].inner_wall_owner_stable_id = small.mixed_filaments()[0].stable_id;
    const auto old_context = texture_mapping_id_context(4, small);
    REQUIRE(old_context.effective_public_mixed_span() == 3);
    TextureMappingManager small_texture;
    REQUIRE(small_texture.try_replace_zones({startup_zone(709)}, old_context));
    REQUIRE(small_texture.has_layout_for(old_context));
    const auto zone_id = small_texture.runtime_id_for_stable_id(709);
    REQUIRE(zone_id == 8);
    REQUIRE(VirtualFilamentResolver(4, small, small_texture).ready());

    REQUIRE_FALSE(small.normalize_visible_filament_order(4).empty());
    const auto new_context = texture_mapping_id_context(4, small);
    CHECK(new_context.num_physical == old_context.num_physical);
    CHECK(new_context.mixed_virtual_count == old_context.mixed_virtual_count);
    REQUIRE(new_context.effective_public_mixed_span() == 2);
    CHECK_FALSE(small_texture.has_layout_for(new_context));
    CHECK_FALSE(VirtualFilamentResolver(4, small, small_texture).ready());
    REQUIRE(small_texture.rebuild_layout(new_context));
    CHECK(small_texture.has_layout_for(new_context));
    CHECK(small_texture.runtime_id_for_stable_id(709) == zone_id);
    VirtualFilamentResolver rebuilt_resolver(4, small, small_texture);
    REQUIRE(rebuilt_resolver.ready());
    CHECK(rebuilt_resolver.resolve(*zone_id).status == VirtualFilamentStatus::Ready);
    CHECK(small.resolve_inner_wall_filament(5, 4, 0) == 7);
}

namespace {

TextureMappingZone deletion_zone(const std::vector<unsigned int> &ids = {4, 2, 1, 3},
                                 uint64_t stable_id = 801)
{
    TextureMappingZone zone;
    zone.stable_id = stable_id;
    zone.component_ids = ids;
    zone.sidewall_options.tone_gamma = 1.4f;
    zone.sidewall_options.filament_overhang_contrast_pct = 145.f;
    for (unsigned int id : ids) {
        zone.sidewall_options.component_surface_offsets_mm.push_back(float(id) * .05f);
        zone.sidewall_options.component_angles_deg.push_back(float(id) * 10.f);
        zone.sidewall_options.component_strength_pct.push_back(90.f + float(id));
        zone.sidewall_options.component_minimum_offset_pct.push_back(float(id));
        zone.sidewall_options.component_transmission_distances_mm.push_back(1.f + float(id) * .1f);
    }
    return zone;
}

std::vector<std::vector<float>> component_options(const TextureMappingZone &zone)
{
    const auto &options = zone.sidewall_options;
    // Canonical JSON omits all-zero TD arrays; empty means the same default.
    const auto td = options.component_transmission_distances_mm.empty() ?
        std::vector<float>(zone.component_ids.size(), 0.f) : options.component_transmission_distances_mm;
    return {options.component_surface_offsets_mm, options.component_angles_deg,
            options.component_strength_pct, options.component_minimum_offset_pct, td};
}

void require_retained_options(const TextureMappingZone &zone, const TextureMappingZone &original,
                              const std::vector<size_t> &retained)
{
    const auto before = component_options(original);
    const auto after = component_options(zone);
    REQUIRE(after.size() == before.size());
    for (size_t group = 0; group < before.size(); ++group) {
        std::vector<float> expected;
        for (size_t index : retained) {
            REQUIRE(index < before[group].size());
            expected.push_back(before[group][index]);
        }
        CHECK(after[group] == expected);
    }
    CHECK(zone.sidewall_options.tone_gamma == original.sidewall_options.tone_gamma);
    CHECK(zone.sidewall_options.filament_overhang_contrast_pct ==
          original.sidewall_options.filament_overhang_contrast_pct);
}

void require_fallback_options(const TextureMappingZone &zone)
{
    REQUIRE(zone.component_ids == std::vector<unsigned int>{1});
    const auto &options = zone.sidewall_options;
    CHECK(options.component_surface_offsets_mm == std::vector<float>{options.maximum_inset_mm});
    CHECK(options.component_angles_deg == std::vector<float>{0.f});
    CHECK(options.component_strength_pct == std::vector<float>{100.f});
    CHECK(options.component_minimum_offset_pct == std::vector<float>{0.f});
    CHECK((options.component_transmission_distances_mm.empty() ||
           options.component_transmission_distances_mm == std::vector<float>{0.f}));
}

void require_ready_after_palette_change(const TextureMappingManager &manager, uint64_t stable_id,
                                       const TextureMappingIdContext &context,
                                       const std::vector<unsigned int> &expected)
{
    REQUIRE(manager.has_layout_for(context));
    REQUIRE(manager.zone_count() == 1);
    const TextureMappingZone *zone = manager.zone_from_stable_id(stable_id);
    REQUIRE(zone != nullptr);
    REQUIRE(zone->ready_for_assignment());
    CHECK(zone->component_ids == expected);
    const auto runtime_id = manager.runtime_id_for_stable_id(stable_id);
    REQUIRE(runtime_id.has_value());
    CHECK(*runtime_id == context.num_physical + context.mixed_virtual_count + 1);
    CHECK(manager.zone_from_runtime_id(*runtime_id) == zone);
    for (int layer : {-2, -1, 0, 1, 4, 11}) {
        const int count = int(expected.size());
        CHECK(manager.resolve_zone_component(*runtime_id, layer) ==
              expected[size_t((layer % count + count) % count)]);
    }
    for (const std::string &diagnostic : zone->definition_diagnostics)
        CHECK(diagnostic.find("error:") == std::string::npos);
    const std::string serialized = manager.serialize_definitions();
    TextureMappingManager reopened;
    REQUIRE(reopened.load_definitions(serialized, context).supported());
    const auto *restored = reopened.zone_from_stable_id(stable_id);
    REQUIRE(restored != nullptr);
    REQUIRE(restored->ready_for_assignment());
    CHECK(restored->component_ids == expected);
    CHECK(component_options(*restored) == component_options(*zone));
    CHECK(reopened.runtime_id_for_stable_id(stable_id) == runtime_id);
    CHECK(reopened.serialize_definitions() == serialized);
}

} // namespace

TEST_CASE("Deleting physical tail slots reduces Texture components from four to one",
          "[texture_mapping][physical-component-removal]")
{
    const TextureMappingZone original = deletion_zone();
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({original}, {4, 1}));
    for (size_t count : {size_t(3), size_t(2), size_t(1)}) {
        CAPTURE(count);
        REQUIRE(manager.remap_deleted_physical_filament(unsigned(count + 1), -1, {count, 1}));
        const std::vector<unsigned int> ids = count == 3 ? std::vector<unsigned int>{2, 1, 3} :
            count == 2 ? std::vector<unsigned int>{2, 1} : std::vector<unsigned int>{1};
        const std::vector<size_t> retained = count == 3 ? std::vector<size_t>{1, 2, 3} :
            count == 2 ? std::vector<size_t>{1, 2} : std::vector<size_t>{2};
        require_ready_after_palette_change(manager, original.stable_id, {count, 1}, ids);
        require_retained_options(*manager.zone_from_stable_id(original.stable_id), original, retained);
    }
}

TEST_CASE("Deleting a middle physical slot removes its Texture component and retains survivor calibration",
          "[texture_mapping][physical-component-removal]")
{
    const TextureMappingZone original = deletion_zone();
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({original}, {4, 1}));
    REQUIRE(manager.remap_deleted_physical_filament(2, -1, {3, 1}));
    require_ready_after_palette_change(manager, original.stable_id, {3, 1}, {3, 1, 2});
    require_retained_options(*manager.zone_from_stable_id(original.stable_id), original, {0, 2, 3});
}

TEST_CASE("Physical replacement deduplicates Texture components using the surviving material calibration",
          "[texture_mapping][physical-component-removal]")
{
    const bool deleted_first = GENERATE(false, true);
    const TextureMappingZone original = deletion_zone(deleted_first ?
        std::vector<unsigned int>{2, 4, 1, 3} : std::vector<unsigned int>{4, 2, 1, 3});
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({original}, {4, 1}));
    // The replacement is the old zero-based physical F4 slot.
    REQUIRE(manager.remap_deleted_physical_filament(2, 3, {3, 1}));
    require_ready_after_palette_change(manager, original.stable_id, {3, 1}, {3, 1, 2});
    require_retained_options(*manager.zone_from_stable_id(original.stable_id), original,
                            deleted_first ? std::vector<size_t>{1, 2, 3} : std::vector<size_t>{0, 2, 3});
}

TEST_CASE("Deleting the only selected Texture component chooses remaining F1 with safe calibration defaults",
          "[texture_mapping][physical-component-removal]")
{
    const TextureMappingZone original = deletion_zone({3});
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({original}, {4, 1}));
    REQUIRE(manager.remap_deleted_physical_filament(3, -1, {3, 1}));
    require_ready_after_palette_change(manager, original.stable_id, {3, 1}, {1});
    require_fallback_options(*manager.zone_from_stable_id(original.stable_id));
}

TEST_CASE("Loading Texture definitions against a smaller palette retains valid ordered components and parameters",
          "[texture_mapping][physical-component-removal]")
{
    const size_t count = GENERATE(size_t(1), size_t(2), size_t(3));
    const TextureMappingZone original = deletion_zone();
    TextureMappingManager persisted;
    REQUIRE(persisted.try_replace_zones({original}, {4, 1}));
    const std::string serialized = persisted.serialize_definitions();
    TextureMappingManager loaded;
    REQUIRE(loaded.load_definitions(serialized, {count, 1}).supported());
    const std::vector<unsigned int> ids = count == 1 ? std::vector<unsigned int>{1} :
        count == 2 ? std::vector<unsigned int>{2, 1} : std::vector<unsigned int>{2, 1, 3};
    const std::vector<size_t> retained = count == 1 ? std::vector<size_t>{2} :
        count == 2 ? std::vector<size_t>{1, 2} : std::vector<size_t>{1, 2, 3};
    require_ready_after_palette_change(loaded, original.stable_id, {count, 1}, ids);
    require_retained_options(*loaded.zone_from_stable_id(original.stable_id), original, retained);
    CHECK(persisted.serialize_definitions() == serialized);
}

TEST_CASE("Loading Texture definitions whose selected physical slots are all gone chooses F1 safely",
          "[texture_mapping][physical-component-removal]")
{
    const TextureMappingZone original = deletion_zone({3, 4});
    TextureMappingManager persisted;
    REQUIRE(persisted.try_replace_zones({original}, {4, 1}));
    TextureMappingManager loaded;
    REQUIRE(loaded.load_definitions(persisted.serialize_definitions(), {1, 1}).supported());
    require_ready_after_palette_change(loaded, original.stable_id, {1, 1}, {1});
    require_fallback_options(*loaded.zone_from_stable_id(original.stable_id));
}

TEST_CASE("Palette recovery does not hide zero IDs or invalid Texture component syntax",
          "[texture_mapping][physical-component-removal]")
{
    std::string components;
    SECTION("zero is an invalid component, not a removed physical slot") { components = "[1,0,4]"; }
    SECTION("an empty component list is invalid") { components = "[]"; }
    SECTION("more than four input components is invalid") { components = "[1,2,3,4,5]"; }
    SECTION("a noninteger component remains a syntax error") { components = "[1,\"4\"]"; }
    const std::string serialized = "{\"schema\":1,\"zones\":[{\"uid\":809,\"enabled\":true,"
        "\"components\":{\"component_ids\":" + components + "}}]}";
    TextureMappingManager loaded;
    REQUIRE(loaded.load_definitions(serialized, {1, 0}).supported());
    const auto *zone = loaded.zone_from_stable_id(809);
    REQUIRE(zone != nullptr);
    CHECK_FALSE(zone->definition_executable());
    CHECK_FALSE(zone->enabled);
    REQUIRE_FALSE(zone->definition_diagnostics.empty());
}

TEST_CASE("Strict Texture edits still reject physical IDs outside the current palette",
          "[texture_mapping][physical-component-removal]")
{
    const unsigned int invalid_id = GENERATE(0u, 4u);
    TextureMappingZone zone = deletion_zone({1, invalid_id});
    CHECK_FALSE(validate_texture_mapping_zone(zone, 1).executable);
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({deletion_zone({1})}, {1, 0}));
    const std::string before = manager.serialize_definitions();
    CHECK_FALSE(manager.try_replace_zones({deletion_zone({1, invalid_id})}, {1, 0}));
    CHECK(manager.serialize_definitions() == before);
}

TEST_CASE("Palette recovery retains a TD shape error even when its old length matches the new palette",
          "[texture_mapping][physical-component-removal]")
{
    const size_t count = GENERATE(size_t(1), size_t(2));
    const std::string td = count == 1 ? "[1.4]" : "[1.4,1.2]";
    const std::string serialized =
        "{\"schema\":1,\"zones\":[{\"uid\":810,\"enabled\":true,"
        "\"components\":{\"component_ids\":[4,2,1,3]},"
        "\"sidewall_options\":{\"component_transmission_distances_mm\":" + td + "}}]}";
    TextureMappingManager loaded;
    REQUIRE(loaded.load_definitions(serialized, {count, 0}).supported());
    const auto *zone = loaded.zone_from_stable_id(810);
    REQUIRE(zone != nullptr);
    CHECK_FALSE(zone->definition_executable());
    CHECK_FALSE(zone->enabled);
    CHECK(zone->sidewall_options.component_transmission_distances_mm ==
          (count == 1 ? std::vector<float>{1.4f} : std::vector<float>{1.4f, 1.2f}));
    CHECK(std::any_of(zone->definition_diagnostics.begin(), zone->definition_diagnostics.end(),
        [](const std::string &diagnostic) {
            return diagnostic.find("component_transmission_distances_mm") != std::string::npos;
        }));
    REQUIRE(zone->zone_id_1based.has_value());
    CHECK_FALSE(loaded.resolve_zone_component(*zone->zone_id_1based, 0));
}

TEST_CASE("Palette recovery normalizes optional calibration arrays in the old component order before pruning",
          "[texture_mapping][physical-component-removal]")
{
    const size_t count = GENERATE(size_t(1), size_t(2));
    // The only stored item belongs to old F4, which will be removed. F2/F1
    // must inherit their missing-position defaults, never F4's first item.
    const std::string serialized = R"({"schema":1,"zones":[{"uid":811,"enabled":true,
        "components":{"component_ids":[4,2,1,3]},
        "sidewall_options":{"maximum_inset_mm":0.3,
            "component_surface_offsets_mm":[0.1],"component_angles_deg":[40],
            "component_strength_pct":[94],"component_minimum_offset_pct":[4],
            "component_transmission_distances_mm":[1.4,1.2,1.1,1.3]}}]})";
    TextureMappingManager loaded;
    REQUIRE(loaded.load_definitions(serialized, {count, 0}).supported());
    const std::vector<unsigned int> expected = count == 1 ?
        std::vector<unsigned int>{1} : std::vector<unsigned int>{2, 1};
    require_ready_after_palette_change(loaded, 811, {count, 0}, expected);
    const auto &options = loaded.zone_from_stable_id(811)->sidewall_options;
    CHECK(options.maximum_inset_mm == .3f);
    CHECK(options.component_surface_offsets_mm == std::vector<float>(count, .3f));
    CHECK(options.component_angles_deg == std::vector<float>(count, 0.f));
    CHECK(options.component_strength_pct == std::vector<float>(count, 100.f));
    CHECK(options.component_minimum_offset_pct == std::vector<float>(count, 0.f));
    CHECK(options.component_transmission_distances_mm ==
          (count == 1 ? std::vector<float>{1.1f} : std::vector<float>{1.2f, 1.1f}));
}

TEST_CASE("A one-component Texture zone resolves to its only physical tool through runtime candidate APIs",
          "[texture_mapping][physical-component-removal]")
{
    const TextureMappingZone zone = deletion_zone({1}, 812);
    TextureMappingManager texture;
    REQUIRE(texture.try_replace_zones({zone}, {1, 0}));
    const auto runtime_id = texture.runtime_id_for_stable_id(zone.stable_id);
    REQUIRE(runtime_id.has_value());
    REQUIRE(*runtime_id == 2);
    MixedFilamentManager mixed;
    REQUIRE(mixed.virtual_count() == 0);
    VirtualFilamentResolver resolver(1, mixed, texture);
    REQUIRE(resolver.ready());
    for (const auto &resolved : {resolver.resolve(*runtime_id),
                                resolver.resolve_with_physical_candidates(*runtime_id)}) {
        CHECK(resolved.kind == VirtualFilamentKind::TextureMappingZone);
        CHECK(resolved.status == VirtualFilamentStatus::Ready);
        CHECK(resolved.runtime_id_1based == *runtime_id);
        CHECK(resolved.stable_id == zone.stable_id);
        CHECK(resolved.potential_physical_ids_1based == std::vector<unsigned int>{1});
    }
    const auto candidates = resolve_runtime_filament_candidates({*runtime_id, 1, *runtime_id}, 1, mixed, texture);
    CHECK(candidates.complete());
    CHECK(candidates.unresolved_runtime_ids_1based.empty());
    CHECK(candidates.physical_ids_1based == std::vector<unsigned int>{1});

    DynamicPrintConfig config;
    config.set_key_value("filament_diameter", new ConfigOptionFloats(std::vector<double>{1.75}));
    config.set_key_value("filament_colour", new ConfigOptionStrings(std::vector<std::string>{"#00FFFF"}));
    config.set_key_value("texture_mapping_definitions", new ConfigOptionString(texture.serialize_definitions()));
    const auto from_config = resolve_runtime_filament_candidates({*runtime_id}, config);
    CHECK(from_config.complete());
    CHECK(from_config.unresolved_runtime_ids_1based.empty());
    CHECK(from_config.physical_ids_1based == std::vector<unsigned int>{1});
}
