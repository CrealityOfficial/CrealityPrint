#ifndef slic3r_GUI_PrimeTowerOptions_hpp_
#define slic3r_GUI_PrimeTowerOptions_hpp_

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "NoTowerOptions.hpp"

namespace Slic3r::GUI {

struct FlushOptionContext
{
    bool in_plate_toolchange;
    bool initialize_no_tower_defaults;
};

template<class Config>
inline void apply_flush_into_skeleton_linked_options(Config& config, bool enabled)
{
    if (enabled) {
        config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLockedZag));
        config.set_key_value("infill_lock_depth", new ConfigOptionFloat(0.));
    } else {
        // Match the original with-tower skeleton toggle's built-in defaults.
        // Automatic no-tower edits restore the full system process group below.
        for (const char* key : {"sparse_infill_pattern", "infill_lock_depth"})
            if (const auto* def = print_config_def.get(key); def != nullptr && def->default_value)
                config.set_key_value(key, def->default_value->clone());
    }
}

inline void apply_no_wipe_tower_no_purge_linked_options(DynamicPrintConfig& config)
{
    if (config.has("sparse_infill_density"))
        config.set_key_value("sparse_infill_density", new ConfigOptionPercent(10));
    if (config.has("ai_infill"))
        config.set_key_value("ai_infill", new ConfigOptionBool(false));
    if (config.has("sparse_infill_pattern"))
        config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLockedZag));
    if (config.has("skin_infill_line_width"))
        config.set_key_value("skin_infill_line_width", new ConfigOptionFloatsOrPercentsNullable{{100, true}});
    if (config.has("flush_into_solid_skeleton"))
        config.set_key_value("flush_into_solid_skeleton", new ConfigOptionBool(false));
    // Ordinary infill flushing is disabled whenever the prime tower is off.
    if (config.has("flush_into_infill"))
        config.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    // Smooth timelapse retains the existing camera-tower object/support path.
    const bool smooth_timelapse = config.has("timelapse_type") &&
        config.opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    if (!smooth_timelapse) {
        if (config.has("flush_into_objects"))
            config.set_key_value("flush_into_objects", new ConfigOptionBool(false));
    }
    if (config.has("flush_into_skeleton"))
        config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
}

inline void apply_no_wipe_tower_no_purge_default_options(DynamicPrintConfig& config)
{
    if (config.has("top_bottom_infill_wall_overlap"))
        config.set_key_value("top_bottom_infill_wall_overlap", new ConfigOptionPercent(25));
    if (config.has("infill_anchor"))
        config.set_key_value("infill_anchor", new ConfigOptionFloatOrPercent(400, true));
    if (config.has("infill_anchor_max"))
        config.set_key_value("infill_anchor_max", new ConfigOptionFloatOrPercent(20, false));
    if (config.has("infill_wall_overlap"))
        config.set_key_value("infill_wall_overlap", new ConfigOptionPercent(15));
    if (config.has("external_infill_margin"))
        config.set_key_value("external_infill_margin", new ConfigOptionFloatOrPercent(0, false));
    if (config.has("internal_solid_infill_pattern"))
        config.set_key_value("internal_solid_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipMonotonic));
    if (config.has("gap_fill_target"))
        config.set_key_value("gap_fill_target", new ConfigOptionEnum<GapFillTarget>(gftEverywhere));
    if (config.has("infill_lock_depth"))
        config.set_key_value("infill_lock_depth", new ConfigOptionFloat(0.0));
    if (config.has("locked_skin_infill_pattern"))
        config.set_key_value("locked_skin_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipConcentric));
    if (config.has("locked_skeleton_infill_pattern"))
        config.set_key_value("locked_skeleton_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipGrid));
    if (config.has("skin_infill_density"))
        config.set_key_value("skin_infill_density", new ConfigOptionPercent(100));
    if (config.has("minimum_skeleton_infill_density"))
        config.set_key_value("minimum_skeleton_infill_density", new ConfigOptionPercent(15));
    if (config.has("skin_infill_depth"))
        config.set_key_value("skin_infill_depth", new ConfigOptionFloat(0.8));
}

// Model geometry is shared by the tower-off and model-receiver transactions.
// Source choices and printer/support settings have their own lifetime.
inline const std::vector<const char*>& no_tower_model_linked_process_keys()
{
    static const std::vector<const char*> keys = {
        "sparse_infill_density", "ai_infill", "sparse_infill_pattern", "skin_infill_line_width",
        "top_bottom_infill_wall_overlap", "infill_anchor", "infill_anchor_max", "infill_wall_overlap",
        "external_infill_margin", "internal_solid_infill_pattern", "gap_fill_target", "infill_lock_depth",
        "locked_skin_infill_pattern", "locked_skeleton_infill_pattern", "skin_infill_density",
        "minimum_skeleton_infill_density", "skin_infill_depth"
    };
    return keys;
}

template<class Config>
inline void apply_no_tower_model_linked_options(Config& config, bool enabled, const DynamicPrintConfig& system_process)
{
    DynamicPrintConfig linked;
    for (const auto* key : no_tower_model_linked_process_keys()) {
        const auto* value = system_process.option(key);
        if (value == nullptr)
            if (const auto* def = print_config_def.get(key))
                value = def->default_value.get();
        if (value != nullptr)
            linked.set_key_value(key, value->clone());
    }
    if (enabled) {
        apply_no_wipe_tower_no_purge_linked_options(linked);
        apply_no_wipe_tower_no_purge_default_options(linked);
    }
    // Write only model keys, including local overrides for inherited geometry.
    for (const auto* key : no_tower_model_linked_process_keys())
        if (const auto* value = linked.option(key))
            config.set_key_value(key, value->clone());
}

// Skeleton owns the complete automatic no-tower model linkage. A stale
// edit/reset of the disabled infill option only clears that option.
template<class Config>
inline void apply_no_tower_model_user_change(Config& target, DynamicPrintConfig effective,
                                            const std::string& key, bool enabled,
                                            const DynamicPrintConfig& system_process,
                                            bool preserve_infill_override = false)
{
    effective.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    // A shared object's raw infill choice may still be used on a tower plate.
    // No-tower K edits have no I/K mutex; direct edits of disabled I still clear it.
    if (!preserve_infill_override || key != "flush_into_skeleton")
        target.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    if (key != "flush_into_skeleton")
        return;
    effective.set_key_value(key, new ConfigOptionBool(enabled));
    target.set_key_value(key, new ConfigOptionBool(enabled));
    if (enabled) {
        effective.set_key_value("flush_into_objects", new ConfigOptionBool(false));
        target.set_key_value("flush_into_objects", new ConfigOptionBool(false));
    }
    apply_no_tower_model_linked_options(target, no_tower_model_structure_required(effective, true), system_process);
}

// The sidebar has already committed an edit, or erased the source on reset.
inline void apply_no_tower_model_object_change(ModelConfig& target, const DynamicPrintConfig& parent,
                                              const std::string& key, bool enabled,
                                              const DynamicPrintConfig& system_process)
{
    auto effective = parent;
    effective.apply(target.get());
    if (!use_no_tower_model_defaults(effective, true))
        return;
    const bool inherited = !target.has(key);
    std::vector<const char*> inherited_sources;
    if (inherited)
        for (const char* field : {"flush_into_infill", "flush_into_skeleton", "flush_into_objects"})
            if (!target.has(field))
                inherited_sources.push_back(field);
    apply_no_tower_model_user_change(target, std::move(effective), key,
                                    inherited ? parent.opt_bool(key) : enabled, system_process, true);
    if (inherited) {
        // Resetting the disabled option must not inherit a stale true value.
        if (key != "flush_into_infill" || !parent.opt_bool(key))
            target.erase(key);
        // Parent-equal links must follow future parent edits after a source reset.
        for (const auto* field : no_tower_model_linked_process_keys()) {
            const auto* value = target.option(field);
            const auto* parent_value = parent.option(field);
            if (value && parent_value && *value == *parent_value)
                target.erase(field);
        }
        // A reset must not remove explicit choices for the other sources.
        for (const auto* field : inherited_sources) {
            const auto* value = target.option(field);
            const auto* parent_value = parent.option(field);
            if (value && parent_value && *value == *parent_value)
                target.erase(field);
        }
    }
}

inline bool normalize_flush_options(DynamicPrintConfig& process, const FlushOptionContext& context)
{
    const DynamicPrintConfig before = process;
    const bool tower = !process.has("enable_prime_tower") || process.opt_bool("enable_prime_tower");
    const bool no_tower = no_tower_flush_capability(tower, context.in_plate_toolchange);
    const bool tower_skeleton = with_tower_skeleton_capability(tower, context.in_plate_toolchange);
    const bool smooth_timelapse = process.has("timelapse_type") &&
        process.opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    if (no_tower && context.initialize_no_tower_defaults && !smooth_timelapse) {
        apply_no_wipe_tower_no_purge_linked_options(process);
        apply_no_wipe_tower_no_purge_default_options(process);
        // Initialize on mode entry only; later refreshes preserve the user's choice.
        if (auto* independent = process.option<ConfigOptionBool>("independent_support_layer_height"))
            independent->value = false;
        process.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    }
    if (tower && !tower_skeleton && process.has("flush_into_skeleton"))
        process.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));

    clear_no_tower_infill(process);
    const bool skeleton = process.has("flush_into_skeleton") && process.opt_bool("flush_into_skeleton");
    const bool infill = process.has("flush_into_infill") && process.opt_bool("flush_into_infill");
    const bool objects = (tower || (no_tower && smooth_timelapse)) &&
        process.has("flush_into_objects") && process.opt_bool("flush_into_objects");
    // Imported with-tower conflicts still require an explicit user choice.
    // Without a tower only skeleton authorizes model receiver geometry.
    if ((no_tower && skeleton && !objects) ||
        (tower_skeleton && skeleton && !infill && !objects))
        apply_flush_into_skeleton_linked_options(process, true);
    return process != before;
}

inline bool adapt_flush_options_to_printer(DynamicPrintConfig& process, bool source_in_plate,
                                          FlushOptionContext target, const DynamicPrintConfig& system_process)
{
    const DynamicPrintConfig before = process;
    target.initialize_no_tower_defaults = !source_in_plate && target.in_plate_toolchange &&
        process.has("enable_prime_tower") && !process.opt_bool("enable_prime_tower");
    if (target.initialize_no_tower_defaults)
        if (const auto* support = system_process.option("flush_into_support"))
            process.set_key_value("flush_into_support", support->clone());
    normalize_flush_options(process, target);
    if (target.initialize_no_tower_defaults && use_no_tower_model_defaults(process, target.in_plate_toolchange))
        apply_no_tower_model_linked_options(process,
            no_tower_model_structure_required(process, target.in_plate_toolchange), system_process);
    return process != before;
}

// Apply a final effective result to an override without copying inherited fields.
inline bool adapt_flush_option_overrides(DynamicPrintConfig& overrides, const DynamicPrintConfig& parent,
                                         bool source_in_plate, FlushOptionContext target,
                                         const DynamicPrintConfig& system_process)
{
    const bool removed_capability = overrides.has("prime_tower_toolchange_at_start");
    overrides.erase("prime_tower_toolchange_at_start");
    DynamicPrintConfig effective = parent;
    effective.apply(overrides);
    const auto before = effective;
    adapt_flush_options_to_printer(effective, source_in_plate, target, system_process);
    const auto changed = before.diff(effective);
    for (const auto& key : changed)
        overrides.set_key_value(key, effective.option(key)->clone());
    return removed_capability || !changed.empty();
}

inline bool adapt_flush_object_overrides(DynamicPrintConfig& overrides,
                                        const std::vector<DynamicPrintConfig>& parents,
                                        bool source_in_plate, FlushOptionContext target,
                                        const DynamicPrintConfig& system_process)
{
    if (parents.empty()) return false;
    const auto before = overrides;
    overrides.erase("prime_tower_toolchange_at_start");
    const bool newly_available = !source_in_plate && target.in_plate_toolchange &&
        std::any_of(parents.begin(), parents.end(), [](const DynamicPrintConfig& parent) {
            return parent.has("enable_prime_tower") && !parent.opt_bool("enable_prime_tower");
        });
    // A ModelObject is shared by its instances on every plate. Reset dormant
    // choices once, then inherit the already-adapted defaults of each plate.
    if (newly_available)
        for (const char* key : {"flush_into_infill", "flush_into_skeleton", "flush_into_support", "flush_into_objects"})
            overrides.erase(key);

    std::vector<DynamicPrintConfig> normalized;
    std::vector<std::string> common_changes;
    target.initialize_no_tower_defaults = false;
    for (const auto& parent : parents) {
        auto effective = parent;
        effective.apply(overrides);
        const auto original = effective;
        normalize_flush_options(effective, target);
        if (normalized.empty()) common_changes = original.diff(effective);
        normalized.emplace_back(std::move(effective));
    }
    // Persist only links valid for every parent. Mode-specific values stay at
    // plate scope and the backend resolves each instance's effective mode.
    for (const auto& key : common_changes) {
        const auto* value = normalized.front().option(key);
        if (value != nullptr && std::all_of(normalized.begin(), normalized.end(), [&](const DynamicPrintConfig& config) {
                const auto* other = config.option(key);
                return other != nullptr && *value == *other;
            }))
            overrides.set_key_value(key, value->clone());
    }
    return overrides != before;
}

// Only these process options participate in no-tower mode switching.
// Flush into support is independent and keeps its current value in both modes.
inline const std::vector<const char*>& no_wipe_tower_linked_process_keys()
{
    static const std::vector<const char*> keys = [] {
        auto result = no_tower_model_linked_process_keys();
        result.insert(result.end(), {"flush_into_solid_skeleton", "flush_into_infill",
                                     "flush_into_objects", "flush_into_skeleton", "exclude_object",
                                     "independent_support_layer_height"});
        return result;
    }();
    return keys;
}

// Read installed presets directly: find_preset() may return the edited project
// config for the selected name, even when that name belongs to a system preset.
inline const DynamicPrintConfig& prime_tower_system_config(const PresetCollection& presets)
{
    const Preset* current = &presets.get_edited_preset();
    std::vector<std::string> visited;
    while (current) {
        if (std::find(visited.begin(), visited.end(), current->name) != visited.end())
            break;
        visited.push_back(current->name);
        const Preset* installed = nullptr;
        for (const auto& preset : presets.get_presets())
            if (preset.is_system && !preset.is_project_embedded && !preset.is_external &&
                (preset.name == current->name ||
                 std::find(preset.renamed_from.begin(), preset.renamed_from.end(), current->name) != preset.renamed_from.end())) {
                installed = &preset;
                break;
            }
        if (installed)
            return installed->config;

        const std::string parent = current->inherits();
        current = nullptr;
        if (parent.empty())
            break;
        for (const auto& preset : presets.get_presets())
            if (preset.name == parent ||
                std::find(preset.renamed_from.begin(), preset.renamed_from.end(), parent) != preset.renamed_from.end()) {
                current = &preset;
                break;
            }
    }
    // A foreign project may have no installed system ancestor. Use built-in
    // defaults in that case, never the imported project or a user preset.
    return presets.default_preset().config;
}

// Only call for an explicit field edit, before writing the requested value.
// Editing a preset must work before models/material assignments exist.
// Enabling restores only linked options from the installed system process.
inline bool apply_prime_tower_user_change(DynamicPrintConfig& config, bool enabled, bool link_no_tower_options,
                                         const DynamicPrintConfig* system_process = nullptr, size_t filament_count = 1)
{
    const auto* current = config.option<ConfigOptionBool>("enable_prime_tower");
    if (!current || current->value == enabled)
        return false;

    const bool smooth_timelapse = config.has("timelapse_type") &&
        config.opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    if (enabled && !smooth_timelapse && link_no_tower_options && system_process)
        for (const auto* key : no_wipe_tower_linked_process_keys())
            if (const auto* value = system_process->option(key))
                if (config.has(key))
                    config.set_key_value(key, value->clone());
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(enabled));
    clear_no_tower_infill(config);
    // Default to internal flushing only on an explicit switch to towerless multicolor.
    // Refreshes, filament edits and project restores must preserve the user's choice.
    if (!enabled && link_no_tower_options && filament_count > 1)
        if (auto* exclusion = config.option<ConfigOptionBool>("exclude_object"))
            exclusion->value = false;
    if (!enabled && !smooth_timelapse && link_no_tower_options) {
        apply_no_wipe_tower_no_purge_linked_options(config);
        apply_no_wipe_tower_no_purge_default_options(config);
    }
    return true;
}

// Restore only values still owned by a mode toggle, preserving later user edits.
class LinkedOptionBackup
{
public:
    void capture(const DynamicPrintConfig& before, const DynamicPrintConfig& after)
    {
        clear();
        for (const auto& key : before.diff(after)) {
            const ConfigOption* old_value = before.option(key);
            const ConfigOption* new_value = after.option(key);
            if (old_value && new_value) {
                m_before.set_key_value(key, old_value->clone());
                m_after.set_key_value(key, new_value->clone());
            }
        }
    }

    void restore(DynamicPrintConfig& config)
    {
        for (const auto& key : m_before.keys()) {
            const ConfigOption* current = config.option(key);
            if (current && *current == *m_after.option(key))
                config.set_key_value(key, m_before.option(key)->clone());
        }
        clear();
    }

    void clear()
    {
        m_before.clear();
        m_after.clear();
    }

private:
    DynamicPrintConfig m_before;
    DynamicPrintConfig m_after;
};

} // namespace Slic3r::GUI

#endif
