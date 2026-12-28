#include "VirtualFilamentResolver.hpp"

#include "MixedFilament.hpp"
#include "Model.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"
#include "TextureMappingTargetColor.hpp"
#include "PrintConfig.hpp"

#include <algorithm>
#include <limits>
#include <string_view>
#include <unordered_set>

namespace Slic3r {
namespace {

bool checked_add_size_t(size_t lhs, size_t rhs, size_t &result) noexcept
{
    if (rhs > std::numeric_limits<size_t>::max() - lhs)
        return false;
    result = lhs + rhs;
    return true;
}

std::vector<unsigned int> ordered_unique_physical_ids(
    const std::vector<unsigned int> &ids,
    size_t                           num_physical)
{
    std::vector<unsigned int> result;
    result.reserve(ids.size());
    std::unordered_set<unsigned int> seen;
    seen.reserve(ids.size());
    for (unsigned int physical_id_1based : ids) {
        if (physical_id_1based == 0 || size_t(physical_id_1based) > num_physical)
            continue;
        if (seen.insert(physical_id_1based).second)
            result.emplace_back(physical_id_1based);
    }
    return result;
}

} // namespace

TextureMappingIdContext texture_mapping_id_context(
    size_t                      num_physical,
    const MixedFilamentManager &mixed_filament_manager) noexcept
{
    return { num_physical, mixed_filament_manager.virtual_count(),
             mixed_filament_manager.public_virtual_span() };
}

std::vector<unsigned int> collect_object_body_runtime_filaments(
    const ModelObject           &object,
    const DynamicPrintConfig    &global_config,
    const TextureMappingManager &texture_mapping_manager)
{
    if (const TextureMappingZone *bound =
            active_texture_mapping_object_zone(object, texture_mapping_manager)) {
        if (bound->zone_id_1based)
            return {*bound->zone_id_1based};
        return {};
    }

    const int inactive_legacy_wall =
        inactive_legacy_texture_mapping_wall(object, texture_mapping_manager);
    const ConfigBase *object_config = &object.config.get();

    std::vector<unsigned int> runtime_ids;
    const auto append_roles = [&](std::initializer_list<const ConfigBase *> configs,
                                  const ConfigBase *model_part_config = nullptr) {
        const auto option = [&](const char *key) -> const ConfigOption * {
            for (auto it = configs.end(); it != configs.begin();) {
                --it;
                if (*it != nullptr)
                    if (const ConfigOption *value = (*it)->option(key)) {
                        // Ignore only the old binding and its model-part mirror.
                        // Material, modifier and range overrides remain effective.
                        if (inactive_legacy_wall > 0 && std::string_view(key) == "wall_filament" &&
                            (*it == object_config || *it == model_part_config) &&
                            value->getInt() == inactive_legacy_wall)
                            continue;
                        return value;
                    }
            }
            return nullptr;
        };
        const auto integer = [&option](const char *key, int fallback = 0) {
            const ConfigOption *value = option(key);
            return value != nullptr ? value->getInt() : fallback;
        };
        const auto append_role = [&runtime_ids, &integer](const char *key) {
            if (const int id = integer(key); id > 0)
                runtime_ids.push_back(static_cast<unsigned int>(id));
        };
        const bool has_brim = integer("brim_type", int(btNoBrim)) != int(btNoBrim);
        if (integer("wall_loops") > 0 || has_brim)
            append_role("wall_filament");
        if (const ConfigOption *density = option("sparse_infill_density");
            density != nullptr && density->getFloat() > 0.0)
            append_role("sparse_infill_filament");
        if (integer("top_shell_layers") > 0 || integer("bottom_shell_layers") > 0)
            append_role("solid_infill_filament");
    };

    append_roles({&global_config, object_config});
    for (const ModelVolume *volume : object.volumes) {
        if (volume == nullptr || (!volume->is_model_part() && !volume->is_modifier()))
            continue;
        if (const int id = volume->extruder_id(); id > 0)
            runtime_ids.push_back(static_cast<unsigned int>(id));
        const std::vector<int> painted = volume->get_mmu_segmentation_extruders();
        runtime_ids.insert(runtime_ids.end(), painted.begin(), painted.end());
        const ConfigBase *volume_config = &volume->config.get();
        const ModelMaterial *material =
            volume->material_id().empty() ? nullptr : volume->material();
        if (material != nullptr)
            if (const ConfigOption *id = material->config.option("extruder");
                id != nullptr && id->getInt() > 0)
                runtime_ids.push_back(static_cast<unsigned int>(id->getInt()));
        append_roles({&global_config, object_config, volume_config,
                      material != nullptr ? &material->config.get() : nullptr},
                     volume->is_model_part() ? volume_config : nullptr);
    }
    for (const auto &range : object.layer_config_ranges) {
        if (const ConfigOption *id = range.second.option("extruder");
            id != nullptr && id->getInt() > 0)
            runtime_ids.push_back(static_cast<unsigned int>(id->getInt()));
        append_roles({&global_config, object_config, &range.second.get()});
    }
    std::sort(runtime_ids.begin(), runtime_ids.end());
    runtime_ids.erase(std::unique(runtime_ids.begin(), runtime_ids.end()), runtime_ids.end());
    return runtime_ids;
}

unsigned int max_used_physical_filament_id(
    const std::vector<unsigned int> &runtime_ids_1based,
    size_t                           num_physical,
    const MixedFilamentManager     &mixed_filament_manager,
    const TextureMappingManager    &texture_mapping_manager)
{
    unsigned int max_physical_id = 0;
    const auto consider_physical = [num_physical, &max_physical_id](unsigned int physical_id_1based) {
        if (physical_id_1based >= 1 && size_t(physical_id_1based) <= num_physical)
            max_physical_id = std::max(max_physical_id, physical_id_1based);
    };

    for (unsigned int runtime_id_1based : runtime_ids_1based) {
        if (runtime_id_1based >= 1 && size_t(runtime_id_1based) <= num_physical) {
            consider_physical(runtime_id_1based);
            continue;
        }

        if (mixed_filament_manager.is_mixed(runtime_id_1based, num_physical)) {
            for (unsigned int physical_id_1based :
                 mixed_filament_manager.potential_physical_filaments(runtime_id_1based, num_physical))
                consider_physical(physical_id_1based);
            continue;
        }

        const TextureMappingZone *zone =
            texture_mapping_manager.zone_from_runtime_id(runtime_id_1based);
        if (zone == nullptr || !zone->ready_for_assignment())
            continue;
        for (unsigned int physical_id_1based : zone->component_ids)
            consider_physical(physical_id_1based);
    }

    return max_physical_id;
}

std::optional<std::vector<unsigned int>> build_texture_mapping_runtime_id_remap(
    const TextureMappingIdContext &id_context,
    const TextureMappingManager   &old_manager,
    const TextureMappingManager   &new_manager)
{
    if (old_manager.read_only_protected() || new_manager.read_only_protected() ||
        !old_manager.has_layout_for(id_context) || !new_manager.has_layout_for(id_context))
        return std::nullopt;

    const TextureMappingLayout old_layout =
        checked_texture_mapping_layout(id_context, old_manager.zone_count());
    const TextureMappingLayout new_layout =
        checked_texture_mapping_layout(id_context, new_manager.zone_count());
    if (!old_layout.executable() || !new_layout.executable() ||
        !old_layout.total_runtime_channels || !new_layout.total_runtime_channels)
        return std::nullopt;

    size_t virtual_prefix = 0;
    if (!checked_add_size_t(id_context.num_physical,
                            id_context.mixed_virtual_count,
                            virtual_prefix) ||
        virtual_prefix > *old_layout.total_runtime_channels ||
        virtual_prefix > *new_layout.total_runtime_channels)
        return std::nullopt;

    std::unordered_set<uint64_t> old_stable_ids;
    old_stable_ids.reserve(old_manager.zone_count());
    for (const TextureMappingZone &zone : old_manager.zones())
        if (zone.stable_id == 0 || !old_stable_ids.insert(zone.stable_id).second)
            return std::nullopt;

    std::unordered_set<uint64_t> new_stable_ids;
    new_stable_ids.reserve(new_manager.zone_count());
    for (const TextureMappingZone &zone : new_manager.zones())
        if (zone.stable_id == 0 || !new_stable_ids.insert(zone.stable_id).second)
            return std::nullopt;

    std::vector<unsigned int> remap(*old_layout.total_runtime_channels, 0);
    for (size_t index = 0; index < virtual_prefix; ++index)
        remap[index] = static_cast<unsigned int>(index + 1);

    for (size_t old_index = 0; old_index < old_manager.zone_count(); ++old_index) {
        const uint64_t stable_id = old_manager.zones()[old_index].stable_id;
        const auto found = std::find_if(new_manager.zones().begin(), new_manager.zones().end(),
            [stable_id](const TextureMappingZone &zone) {
                return zone.stable_id == stable_id;
            });
        if (found == new_manager.zones().end())
            continue;

        const size_t new_index = static_cast<size_t>(
            std::distance(new_manager.zones().begin(), found));
        const std::optional<unsigned int> new_runtime_id =
            new_layout.zone_id_for_index(new_index);
        if (!new_runtime_id)
            return std::nullopt;
        remap[virtual_prefix + old_index] = *new_runtime_id;
    }

    return remap;
}

VirtualFilamentResolver::VirtualFilamentResolver(
    size_t                       num_physical,
    const MixedFilamentManager  &mixed_filament_manager,
    const TextureMappingManager &texture_mapping_manager)
    : m_mixed_filament_manager(mixed_filament_manager)
    , m_texture_mapping_manager(texture_mapping_manager)
    , m_id_context(texture_mapping_id_context(num_physical, mixed_filament_manager))
    , m_layout(checked_texture_mapping_layout(m_id_context, texture_mapping_manager.zone_count()))
{
    if (!m_layout.executable()) {
        m_diagnostic = m_layout.diagnostic;
        return;
    }
    if (texture_mapping_manager.read_only_protected()) {
        m_diagnostic = "texture mapping definitions are read-only protected";
        return;
    }
    if (texture_mapping_manager.zone_count() > 0 &&
        !texture_mapping_manager.has_layout_for(m_id_context)) {
        m_diagnostic = "texture mapping manager has no executable layout for the current N/M snapshot";
        return;
    }
    m_ready = true;
}

ResolvedVirtualFilament VirtualFilamentResolver::resolve(
    unsigned int runtime_id_1based) const
{
    ResolvedVirtualFilament result;
    result.runtime_id_1based = runtime_id_1based;

    if (runtime_id_1based == 0) {
        result.kind = VirtualFilamentKind::NoAssignment;
        result.status = VirtualFilamentStatus::NotApplicable;
        return result;
    }

    // Physical and FullSpectrum IDs are independent of the Texture Mapping
    // suffix. A protected or temporarily invalid Texture layout must not make
    // those earlier ID families unresolvable.
    const size_t runtime_id = size_t(runtime_id_1based);
    if (runtime_id <= m_id_context.num_physical) {
        result.kind = VirtualFilamentKind::Physical;
        result.status = VirtualFilamentStatus::Ready;
        result.potential_physical_ids_1based.emplace_back(runtime_id_1based);
        return result;
    }

    size_t mixed_range_end = 0;
    if (!checked_add_size_t(m_id_context.num_physical,
                            m_id_context.mixed_virtual_count,
                            mixed_range_end))
        return result;
    if (runtime_id <= mixed_range_end) {
        result.kind = VirtualFilamentKind::FullSpectrum;
        const MixedFilament *mixed =
            m_mixed_filament_manager.mixed_filament_from_id(runtime_id_1based,
                                                            m_id_context.num_physical);
        if (mixed != nullptr && mixed->stable_id != 0)
            result.stable_id = mixed->stable_id;
        result.status = mixed != nullptr && mixed->is_available(m_id_context.num_physical) ?
            VirtualFilamentStatus::Ready : VirtualFilamentStatus::BrokenDefinition;
        // FullSpectrum is deliberately a black-box delegation. Its potential
        // components and layer evaluation remain owned by the existing
        // MixedFilamentManager / Print / ToolOrdering chain.
        return result;
    }

    if (!m_ready)
        return result;

    const TextureMappingZone *zone =
        m_texture_mapping_manager.zone_from_runtime_id(runtime_id_1based);
    if (zone == nullptr)
        return result;

    result.kind = VirtualFilamentKind::TextureMappingZone;
    if (zone->stable_id != 0)
        result.stable_id = zone->stable_id;

    // Definition validity has priority over the loader's safety disable.
    if (!zone->definition_executable()) {
        result.status = VirtualFilamentStatus::BrokenDefinition;
        return result;
    }
    if (!zone->enabled) {
        result.status = VirtualFilamentStatus::Disabled;
        return result;
    }

    result.status = VirtualFilamentStatus::Ready;
    result.potential_physical_ids_1based =
        ordered_unique_physical_ids(zone->component_ids, m_id_context.num_physical);
    if (result.potential_physical_ids_1based.empty() ||
        result.potential_physical_ids_1based.size() > 4) {
        result.status = VirtualFilamentStatus::BrokenDefinition;
        result.potential_physical_ids_1based.clear();
    }
    return result;
}

ResolvedVirtualFilament VirtualFilamentResolver::resolve_with_physical_candidates(
    unsigned int runtime_id_1based) const
{
    ResolvedVirtualFilament result = resolve(runtime_id_1based);
    if (result.status != VirtualFilamentStatus::Ready)
        return result;

    if (result.kind == VirtualFilamentKind::FullSpectrum) {
        result.potential_physical_ids_1based = ordered_unique_physical_ids(
            m_mixed_filament_manager.potential_physical_filaments(
                runtime_id_1based, m_id_context.num_physical),
            m_id_context.num_physical);
    }

    if ((result.kind == VirtualFilamentKind::Physical ||
         result.kind == VirtualFilamentKind::FullSpectrum ||
         result.kind == VirtualFilamentKind::TextureMappingZone) &&
        result.potential_physical_ids_1based.empty())
        result.status = VirtualFilamentStatus::BrokenDefinition;

    return result;
}

PhysicalFilamentCandidateResolution resolve_runtime_filament_candidates(
    const std::vector<unsigned int> &runtime_ids_1based,
    size_t                           num_physical,
    const MixedFilamentManager     &mixed_filament_manager,
    const TextureMappingManager    &texture_mapping_manager)
{
    PhysicalFilamentCandidateResolution result;
    const VirtualFilamentResolver resolver(num_physical,
                                           mixed_filament_manager,
                                           texture_mapping_manager);
    std::unordered_set<unsigned int> seen_physical;
    std::unordered_set<unsigned int> seen_unresolved;
    seen_physical.reserve(runtime_ids_1based.size());
    seen_unresolved.reserve(runtime_ids_1based.size());

    for (const unsigned int runtime_id_1based : runtime_ids_1based) {
        if (runtime_id_1based == 0)
            continue;

        const ResolvedVirtualFilament resolved =
            resolver.resolve_with_physical_candidates(runtime_id_1based);
        if (resolved.status != VirtualFilamentStatus::Ready) {
            if (seen_unresolved.insert(runtime_id_1based).second)
                result.unresolved_runtime_ids_1based.emplace_back(runtime_id_1based);
            continue;
        }

        for (const unsigned int physical_id_1based :
             resolved.potential_physical_ids_1based) {
            if (seen_physical.insert(physical_id_1based).second)
                result.physical_ids_1based.emplace_back(physical_id_1based);
        }
    }

    return result;
}

PhysicalFilamentCandidateResolution resolve_runtime_filament_candidates(
    const std::vector<unsigned int> &runtime_ids_1based,
    const DynamicPrintConfig        &config)
{
    size_t num_physical = 0;
    if (const auto *opt = config.option<ConfigOptionFloats>("filament_diameter");
        opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();
    else if (const auto *opt = config.option<ConfigOptionStrings>("filament_colour");
             opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();
    else if (const auto *opt = config.option<ConfigOptionStrings>("filament_settings_id");
             opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();
    else if (const auto *opt = config.option<ConfigOptionStrings>("filament_ids");
             opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();
    else if (const auto *opt = config.option<ConfigOptionStrings>("default_filament_colour");
             opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();
    else if (const auto *opt = config.option<ConfigOptionFloats>("nozzle_diameter");
             opt != nullptr && !opt->values.empty())
        num_physical = opt->values.size();

    std::vector<std::string> physical_colors;
    if (const auto *opt = config.option<ConfigOptionStrings>("filament_colour");
        opt != nullptr)
        physical_colors = opt->values;
    else if (const auto *opt = config.option<ConfigOptionStrings>("default_filament_colour");
             opt != nullptr)
        physical_colors = opt->values;
    physical_colors.resize(num_physical, "#26A69A");

    MixedFilamentManager mixed_filament_manager;
    if (const auto *opt = config.option<ConfigOptionString>("mixed_filament_definitions");
        opt != nullptr && !opt->value.empty())
        mixed_filament_manager.load_custom_entries(opt->value, physical_colors);

    TextureMappingManager texture_mapping_manager;
    const auto *texture_definitions =
        config.option<ConfigOptionString>("texture_mapping_definitions");
    texture_mapping_manager.load_definitions(
        texture_definitions == nullptr ? std::string() : texture_definitions->value,
        texture_mapping_id_context(num_physical, mixed_filament_manager));

    return resolve_runtime_filament_candidates(runtime_ids_1based,
                                               num_physical,
                                               mixed_filament_manager,
                                               texture_mapping_manager);
}

} // namespace Slic3r
