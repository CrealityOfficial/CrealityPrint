#include "FilamentManagerInitialization.hpp"

#include "MixedFilament.hpp"
#include "PrintConfig.hpp"
#include "VirtualFilamentResolver.hpp"

#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

TextureMappingLoadResult initialize_runtime_filament_managers(
    const DynamicPrintConfig &config,
    size_t num_physical,
    MixedFilamentManager &mixed_manager,
    TextureMappingManager &texture_manager)
{
    std::vector<std::string> physical_colors;
    if (const auto *option = config.option<ConfigOptionStrings>("filament_colour"))
        physical_colors = option->values;
    physical_colors.resize(num_physical, "#26A69A");

    // Start from definitions rather than a previously hydrated manager. A
    // clear_custom_entries() call would retain old automatic mixed rows.
    MixedFilamentManager mixed_candidate;
    if (const auto *option = config.option<ConfigOptionString>("mixed_filament_definitions"))
        mixed_candidate.load_custom_entries(option->value, physical_colors);

    const auto bool_value = [&config](const char *key) {
        const auto *option = config.option<ConfigOptionBool>(key);
        return option != nullptr && option->value;
    };
    const auto float_value = [&config](const char *key, float fallback) {
        const auto *option = config.option<ConfigOptionFloat>(key);
        return option != nullptr ? float(option->value) : fallback;
    };
    mixed_candidate.apply_gradient_settings(
        bool_value("mixed_filament_gradient_mode") ? 1 : 0,
        float_value("mixed_filament_height_lower_bound", 0.04f),
        float_value("mixed_filament_height_upper_bound", 0.16f),
        bool_value("mixed_filament_advanced_dithering"));

    // Texture IDs follow the final physical + allocated mixed prefix, including
    // missing mixed components that intentionally retain their virtual slot.
    TextureMappingManager texture_candidate;
    const auto *texture_definitions = config.option<ConfigOptionString>("texture_mapping_definitions");
    TextureMappingLoadResult result = texture_candidate.load_definitions(
        texture_definitions != nullptr ? texture_definitions->value : std::string(),
        texture_mapping_id_context(num_physical, mixed_candidate));

    mixed_manager = std::move(mixed_candidate);
    texture_manager = std::move(texture_candidate);
    return result;
}

} // namespace Slic3r
