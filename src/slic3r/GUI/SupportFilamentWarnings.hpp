#pragma once

#include "libslic3r/Print.hpp"

namespace Slic3r::GUI {

// Support selectors use one-based filament IDs. Zero means automatic selection.
inline bool is_regular_petg(const DynamicPrintConfig &config, int filament_id)
{
    const auto *types = config.option<ConfigOptionStrings>("filament_type");
    if (!types || filament_id <= 0 || size_t(filament_id) > types->values.size())
        return false;
    const size_t index = size_t(filament_id - 1);
    const auto *support = config.option<ConfigOptionBools>("filament_is_support");
    return types->values[index] == "PETG" && !(support && !support->values.empty() && support->get_at(index));
}

inline bool uses_petg_for_support(const Print &print)
{
    for (const PrintObject *object : print.objects()) {
        if (!object->has_support_material())
            continue;
        const auto &config = object->config();
        if (is_regular_petg(print.full_print_config(), config.support_filament.value) ||
            is_regular_petg(print.full_print_config(), config.support_interface_filament.value))
            return true;
    }
    return false;
}

} // namespace Slic3r::GUI
