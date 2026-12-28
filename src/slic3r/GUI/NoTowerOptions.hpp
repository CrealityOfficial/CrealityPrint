#ifndef slic3r_GUI_NoTowerOptions_hpp_
#define slic3r_GUI_NoTowerOptions_hpp_

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"

namespace Slic3r::GUI {

struct FlushOptionAvailability
{
    bool infill = false;
    bool support = false;
    bool skeleton = false;
    bool objects = false;
};

inline bool no_tower_exclusion_applies(const DynamicPrintConfig& config, bool in_plate, size_t filament_count)
{
    return filament_count > 1 && config.has("enable_prime_tower") &&
        no_tower_flush_capability(config.opt_bool("enable_prime_tower"), in_plate);
}

inline bool no_tower_exclusion_conflict(const DynamicPrintConfig& config, bool in_plate, size_t filament_count)
{
    if (!no_tower_exclusion_applies(config, in_plate, filament_count))
        return false;
    const auto selected = [&config](const char* key) { return config.has(key) && config.opt_bool(key); };
    return selected("flush_into_support") || selected("flush_into_skeleton") ||
        (config.has("timelapse_type") && config.opt_enum<TimelapseType>("timelapse_type") == tlSmooth &&
         selected("flush_into_objects"));
}

inline bool no_tower_flush_suspended(const DynamicPrintConfig& config, bool in_plate, size_t filament_count)
{
    return no_tower_exclusion_applies(config, in_plate, filament_count) &&
        config.has("exclude_object") && config.opt_bool("exclude_object");
}

inline FlushOptionAvailability flush_option_availability(const DynamicPrintConfig& config, bool in_plate,
                                                         size_t filament_count = 1)
{
    // An excluded object can be skipped by firmware. Retain its choices for a later re-enable.
    if (no_tower_flush_suspended(config, in_plate, filament_count))
        return {};

    const bool tower = !config.has("enable_prime_tower") || config.opt_bool("enable_prime_tower");
    const bool no_tower = no_tower_flush_capability(tower, in_plate);
    const bool infill = tower && config.has("flush_into_infill") && config.opt_bool("flush_into_infill");
    const bool skeleton_capable = with_tower_skeleton_capability(tower, in_plate) || no_tower;
    const bool skeleton = skeleton_capable && config.has("flush_into_skeleton") && config.opt_bool("flush_into_skeleton");
    const bool camera_tower = config.has("timelapse_type") &&
        config.opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    const bool objects = (tower || (no_tower && camera_tower)) &&
        config.has("flush_into_objects") && config.opt_bool("flush_into_objects");
    // Only with-tower choices are mutually exclusive. A saved tower-mode
    // conflict stays editable so either check can be cleared.
    return {tower && (!skeleton || infill),
            tower || no_tower,
            skeleton_capable && ((!infill && !objects) || skeleton),
            (tower || (no_tower && camera_tower)) && (!skeleton || objects)};
}

// Also used for detached object/plate UI configs: dormant inherited values
// must never display an enabled ordinary-infill receiver with the tower off.
inline void clear_no_tower_infill(DynamicPrintConfig& config)
{
    if (config.has("enable_prime_tower") && !config.opt_bool("enable_prime_tower") &&
        config.has("flush_into_infill") && config.opt_bool("flush_into_infill"))
        config.set_key_value("flush_into_infill", new ConfigOptionBool(false));
}

inline bool use_no_tower_model_defaults(const DynamicPrintConfig& config, bool in_plate)
{
    const bool tower = !config.has("enable_prime_tower") || config.opt_bool("enable_prime_tower");
    const bool camera_tower = config.has("timelapse_type") && config.opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    return no_tower_flush_capability(tower, in_plate) && !camera_tower;
}

inline bool no_tower_model_structure_required(const DynamicPrintConfig& config, bool in_plate)
{
    const bool tower = !config.has("enable_prime_tower") || config.opt_bool("enable_prime_tower");
    return no_tower_flush_capability(tower, in_plate) &&
        config.has("flush_into_skeleton") && config.opt_bool("flush_into_skeleton");
}

inline bool show_machine_linked_no_tower_options(bool prime_tower_enabled, bool link_no_tower_options)
{
    return no_tower_flush_capability(prime_tower_enabled, link_no_tower_options);
}

} // namespace Slic3r::GUI

#endif
