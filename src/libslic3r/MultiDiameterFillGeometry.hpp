#ifndef slic3r_MultiDiameterFillGeometry_hpp_
#define slic3r_MultiDiameterFillGeometry_hpp_

#include "Point.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace Slic3r::MultiDiameter::ModelPlanning {

// Removing a vertex replaces two edges by a chord. The removed triangle
// plus the remaining ring have the original winding, even for a folded
// contour. Summing absolute triangle areas therefore bounds every positive
// lobe without charging the empty space inside a bent needle's convex hull.
inline double sparse_tip_area_bound(const Points &ring, double hull)
{
    // Limit the quadratic search to small clipping fragments.
    if (ring.size() < 3 || ring.size() > 64) return hull;
    Points remaining = ring;
    double twice_area = 0.;
    while (remaining.size() >= 3) {
        double smallest = std::numeric_limits<double>::max();
        size_t tip = 0;
        const size_t count = remaining.size();
        for (size_t i = 0; i < count; ++i) {
            const Vec2d origin = remaining[i].cast<double>();
            const Vec2d a = remaining[(i + count - 1) % count].cast<double>() - origin;
            const Vec2d b = remaining[(i + 1) % count].cast<double>() - origin;
            const double triangle = std::abs(cross2(a, b));
            if (triangle < smallest) {
                smallest = triangle;
                tip = i;
            }
        }
        twice_area += smallest;
        if (twice_area >= 2. * hull) return hull;
        remaining.erase(remaining.begin() + tip);
    }
    return 0.5 * twice_area;
}

} // namespace Slic3r::MultiDiameter::ModelPlanning
#endif
