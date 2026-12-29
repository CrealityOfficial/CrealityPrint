#ifndef slic3r_GUI_WipeTowerPreview_hpp_
#define slic3r_GUI_WipeTowerPreview_hpp_

#include "libslic3r/MixedFilament.hpp"

#include <cstddef>
#include <vector>

namespace Slic3r::GUI {

// Count physical filaments from the current project before any slicing result exists.
inline size_t wipe_tower_preview_filament_count(const std::vector<int>& plate_extruders,
                                               size_t num_physical,
                                               const MixedFilamentManager& mixed_filaments)
{
    if (plate_extruders.empty())
        return num_physical;

    std::vector<unsigned int> filament_ids;
    filament_ids.reserve(plate_extruders.size());
    for (int filament_id : plate_extruders)
        if (filament_id > 0)
            filament_ids.push_back(static_cast<unsigned int>(filament_id));

    // Share slicing's expansion, including hidden inner-wall mixtures and zero weights.
    return mixed_filaments.expand_filament_usage(filament_ids, num_physical).physical_filament_ids.size();
}

} // namespace Slic3r::GUI

#endif
