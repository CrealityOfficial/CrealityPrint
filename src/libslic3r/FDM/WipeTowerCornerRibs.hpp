#ifndef slic3r_WipeTowerCornerRibs_hpp_
#define slic3r_WipeTowerCornerRibs_hpp_

#include "../Polygon.hpp"

namespace Slic3r::WipeTowerCornerRibs {
// Millimetres in the tower frame. The input box and the returned polygon
// describe the extrusion centreline of the shared perimeter.
Polygon contour(const Vec2f &min_center, const Vec2f &max_center, float wall_width, float layer_height,
                float rib_length, float z, float first_wall_z, float tower_height, bool fillet = false);
}

#endif
