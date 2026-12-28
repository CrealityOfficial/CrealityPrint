#ifndef slic3r_GUI_DoubleWallConfig_hpp_
#define slic3r_GUI_DoubleWallConfig_hpp_

#include <cmath>

#include "GUI_App.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/PresetBundle.hpp"

namespace Slic3r { namespace GUI {

// All double-wall previews use the active profile's absolute outer-wall width.
// Percentage, automatic and unavailable widths use the optical model's fallback.
inline double double_wall_outer_thickness()
{
    const auto* bundle = wxGetApp().preset_bundle;
    if (bundle != nullptr) {
        const auto& config = bundle->prints.get_edited_preset().config;
        const auto* widths = dynamic_cast<const ConfigOptionVector<FloatOrPercent>*>(
            config.option("outer_wall_line_width"));
        if (widths != nullptr && !widths->values.empty()) {
            const FloatOrPercent& width = widths->values.front();
            if (!width.percent && std::isfinite(width.value) && width.value > 0.0)
                return width.value;
        }
    }
    return COLOR_DECOMPOSE_OUTER_WALL_THICKNESS;
}

// Apply only the wall count here: the caller may still be assembling and
// serializing its mixed-filament rows, so a full-config reload would be premature.
inline void apply_double_wall_wall_loops()
{
    auto* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return;

    DynamicPrintConfig& config = bundle->prints.get_edited_preset().config;
    const auto* loops = config.option<ConfigOptionInt>("wall_loops");
    if (loops != nullptr && loops->value == 2)
        return;

    DynamicPrintConfig changes;
    changes.set_key_value("wall_loops", new ConfigOptionInt(2));
    if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
        tab->load_config(changes);
        // The print tab normally owns the edited preset config. Also update
        // the preset if the tab is currently backed by another config object.
        if (tab->get_config() != &config)
            config.apply(changes);
    } else {
        config.apply(changes);
        if (auto* plater = wxGetApp().plater())
            plater->on_config_change(changes);
    }
    if (auto* plater = wxGetApp().plater())
        plater->update_project_dirty_from_presets();
}

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_DoubleWallConfig_hpp_
