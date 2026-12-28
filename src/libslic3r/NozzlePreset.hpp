#pragma once

#include <string>

namespace Slic3r {

class ConfigOptionResolver;

// Printer preset selection only. Physical nozzle count, material constraints and
// support for multi-diameter slicing are separate machine capabilities.
struct NozzlePresetCapabilities {
    std::string base_variant;
    std::string mode;
    bool is_base = false;

    bool supports_multi_diameter() const { return !base_variant.empty(); }
    bool shares_base_between_modes() const { return is_base && mode.empty(); }
    bool allows_mode(bool multi) const { return multi ? is_base && mode != "single" : mode != "multi"; }
    bool restore_multi(bool remembered) const { return allows_mode(true) && (mode == "multi" || remembered); }
};

NozzlePresetCapabilities nozzle_preset_capabilities(const ConfigOptionResolver &printer);

} // namespace Slic3r
