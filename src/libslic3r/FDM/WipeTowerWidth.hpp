#ifndef slic3r_WipeTowerWidth_hpp_
#define slic3r_WipeTowerWidth_hpp_

#include <cmath>

namespace Slic3r {

// Align the side of an equal-area square to a whole number of wall lines.
template<class T> inline T square_wipe_tower_width(T area, T wall_width)
{
    return std::ceil(std::sqrt(area) / wall_width) * wall_width;
}

} // namespace Slic3r

#endif
