#ifndef slic3r_GUI_GpuPaintFilamentPaletteState_hpp_
#define slic3r_GUI_GpuPaintFilamentPaletteState_hpp_

#include "libslic3r/PresetBundle.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

namespace Slic3r::GUI {

// Match update_multi_material_filament_presets: a present project option,
// including an empty value, takes precedence over the edited print preset.
// Exact synchronized nonvirtual rows retain their enabled/deleted flags on
// reload, so increasing physical count cannot introduce a new virtual slot.
inline bool gpu_paint_filament_palette_configuration_preserved(
    const PresetBundle& presets) noexcept
{
    if (presets.mixed_filaments.virtual_count() != 0u ||
        presets.texture_mapping.zone_count() != 0u ||
        presets.texture_mapping.read_only_protected())
        return false;
    const auto* texture = presets.project_config.option<ConfigOptionString>("texture_mapping_definitions");
    if (!texture)
        texture = presets.prints.get_edited_preset().config.option<ConfigOptionString>("texture_mapping_definitions");
    // Pending definitions may introduce a suffix when the preset is reloaded.
    if (texture && !texture->value.empty())
        return false;
    const auto* definitions = presets.project_config.option<ConfigOptionString>("mixed_filament_definitions");
    if (!definitions)
        definitions = presets.prints.get_edited_preset().config.option<ConfigOptionString>("mixed_filament_definitions");
    const bool definitions_empty = !definitions || definitions->value.empty();
    const bool manager_empty = presets.mixed_filaments.mixed_filaments().empty();
    if (definitions_empty || manager_empty)
        return definitions_empty && manager_empty;
    try {
        // Serialization normalizes stable IDs. Mutate only this disposable
        // copy; the live manager and effective configuration remain unchanged.
        auto observed = presets.mixed_filaments;
        return observed.serialize_custom_entries() == definitions->value;
    } catch (...) {
        return false;
    }
}

// Model snapshots do not restore physical/mixed palette membership.
inline bool texture_mapping_undo_namespace_compatible(
    const UndoRedo::TextureMappingUndoState& saved,
    const UndoRedo::TextureMappingUndoState& current)
{
    if (saved.num_physical == current.num_physical &&
        saved.mixed_virtual_count == current.mixed_virtual_count)
        return true;
    // Appending physical IDs without M, or appending M at fixed N, leaves
    // old paint IDs valid. Any Texture suffix would move in either operation.
    const bool physical_append = saved.num_physical < current.num_physical &&
        saved.mixed_virtual_count == 0u && current.mixed_virtual_count == 0u;
    const bool mixed_append = saved.num_physical == current.num_physical &&
        saved.mixed_virtual_count < current.mixed_virtual_count;
    if (!physical_append && !mixed_append)
        return false;
    TextureMappingManager before, after;
    return before.load_definitions(saved.definitions,
               {saved.num_physical, saved.mixed_virtual_count}).supported() &&
        after.load_definitions(current.definitions,
               {current.num_physical, current.mixed_virtual_count}).supported() &&
        before.zone_count() == 0u && after.zone_count() == 0u;
}

} // namespace Slic3r::GUI

#endif
