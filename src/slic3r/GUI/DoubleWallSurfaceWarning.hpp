#ifndef slic3r_GUI_DoubleWallSurfaceWarning_hpp_
#define slic3r_GUI_DoubleWallSurfaceWarning_hpp_

#include "libslic3r/MixedFilament.hpp"

namespace Slic3r::GUI {

// Surface effects need a warning whenever the sidebar contains a public
// double-wall recipe, even before assignment or while its sources are missing.
inline bool has_listed_double_wall_filament(const MixedFilamentManager& mixed_filaments)
{
    for (const MixedFilament& mixed : mixed_filaments.mixed_filaments())
        if (!mixed.internal && !mixed.deleted && mixed.has_inner_wall_overrides())
            return true;
    return false;
}

} // namespace Slic3r::GUI

#endif
