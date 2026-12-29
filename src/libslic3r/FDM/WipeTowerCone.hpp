#ifndef slic3r_WipeTowerCone_hpp_
#define slic3r_WipeTowerCone_hpp_

#include "../Polygon.hpp"

namespace Slic3r::WipeTowerCone {
// The centreline box is layer-local. Scale the stabilizer to the full tower dimensions.
Polygon contour(const Vec2f &lo, const Vec2f &hi, float width, float height, float depth, float angle, double z);
}

#endif
