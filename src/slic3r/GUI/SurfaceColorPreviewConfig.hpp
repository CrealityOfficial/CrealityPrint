#ifndef slic3r_SurfaceColorPreviewConfig_hpp_
#define slic3r_SurfaceColorPreviewConfig_hpp_

#include "SurfaceColorPreviewColor.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <array>
#include <cmath>

namespace Slic3r {

// Resolve the nominal process/printer values in full_fff_config() order.
// Plater::config() is only a canvas-specific subset; it has no Texture Mapping
// widths or strength. Read the presets directly without cloning a full project
// configuration twice per volume per rendered frame. Sources outlive this view.
class SurfaceColorPreviewConfig final : public ConfigOptionResolver
{
public:
    SurfaceColorPreviewConfig(const ConfigOptionResolver &print_preset,
                              const ConfigOptionResolver &default_filament,
                              const ConfigOptionResolver &printer_preset,
                              const ConfigOptionResolver &project_config)
        : m_sources { &project_config, &printer_preset, &default_filament,
                      &print_preset, &FullPrintConfig::defaults() }
    {}

    const ConfigOption *optptr(const t_config_option_key &key) const override
    {
        for (const ConfigOptionResolver *source : m_sources) {
            if (const ConfigOption *option = source->optptr(key))
                return option;
        }
        return nullptr;
    }

private:
    const std::array<const ConfigOptionResolver *, 5> m_sources;
};

// Shared by the real GUI entry point and regression tests, so tests exercise
// configuration collection rather than supplying a prevalidated specification.
inline bool configure_surface_color_preview(
    SurfaceColorPreviewSpecification &result, const ConfigOptionResolver &config,
    const ConfigOptionResolver *object_overrides = nullptr)
{
    result.simulation_parameters_valid = false;
    const auto *strength = config.option<ConfigOptionPercent>("texture_mapping_global_strength");
    const auto *maximum = config.option<ConfigOptionFloat>("texture_mapping_max_outer_wall_width");
    const auto *minimum = config.option<ConfigOptionFloat>("texture_mapping_min_outer_wall_width");
    const auto *height = config.option<ConfigOptionFloat>("layer_height");
    const auto *width = config.option<ConfigOptionFloatsOrPercentsNullable>("outer_wall_line_width");
    const auto *nozzles = config.option<ConfigOptionFloats>("nozzle_diameter");
    if (strength == nullptr || maximum == nullptr || minimum == nullptr ||
        height == nullptr || width == nullptr || nozzles == nullptr ||
        nozzles->values.empty() || !std::isfinite(nozzles->values.front()) ||
        nozzles->values.front() <= 0.0)
        return false;
    try {
        // Handles explicit mm, percentages, inherited line_width and automatic
        // nozzle-derived widths using the same Flow helper as the slicer.
        result.base_outer_width_mm = Flow::extrusion_width(
            "outer_wall_line_width", width, config, 0);
    } catch (...) {
        return false;
    }
    result.layer_height_mm = height->value;
    const auto parameters = texture_mapping_process_parameters(
        config, result.sidewall_options.modulation_mode, object_overrides);
    result.global_strength = parameters.strength_percent / 100.0;
    result.maximum_outer_width_mm = parameters.maximum_outer_width_mm;
    result.minimum_outer_width_mm = parameters.minimum_outer_width_mm;
    result.simulation_parameters_valid =
        std::isfinite(result.base_outer_width_mm) && result.base_outer_width_mm > 0.0 &&
        std::isfinite(result.layer_height_mm) && result.layer_height_mm > 0.0 &&
        std::isfinite(result.global_strength) && result.global_strength >= 0.0 &&
        result.global_strength <= 1.0 &&
        std::isfinite(result.minimum_outer_width_mm) && result.minimum_outer_width_mm > 0.0 &&
        std::isfinite(result.maximum_outer_width_mm) &&
        result.maximum_outer_width_mm >= result.minimum_outer_width_mm;
    return result.simulation_parameters_valid;
}

} // namespace Slic3r

#endif // slic3r_SurfaceColorPreviewConfig_hpp_
