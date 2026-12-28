#ifndef slic3r_MultiDiameterPathClearance_hpp_
#define slic3r_MultiDiameterPathClearance_hpp_

#include "AdaptiveLayerMerge.hpp"
#include "Flow.hpp"
#include <algorithm>

namespace Slic3r::MultiDiameter {

inline double deposited_bottom_z(const ZSpan &span, DepositionCrossSection section, double height)
{
    return section == DepositionCrossSection::RoundBridge ? std::min(span.bottom_z, span.top_z - height) : span.bottom_z;
}

inline double deposited_line_spacing(double width, double height, DepositionCrossSection section)
{
    return section == DepositionCrossSection::RoundBridge || width < height ?
        width : Flow::rounded_rectangle_extrusion_spacing(width, height);
}

// Rounded shoulders may touch. Neither centerline nor the extrusion spacing
// of two distinct placed objects may be consumed by the other bead.
inline double minimum_center_distance(double width_a, double spacing_a, double width_b, double spacing_b)
{
    return std::max({0.5 * width_a, 0.5 * width_b, 0.5 * (spacing_a + spacing_b)});
}

} // namespace Slic3r::MultiDiameter
#endif
