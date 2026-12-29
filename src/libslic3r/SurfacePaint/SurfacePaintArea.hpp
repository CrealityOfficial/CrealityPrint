#pragma once

#include "libslic3r/Point.hpp"

namespace Slic3r {

// Surface area in world mm2. Transform edges, not positions: translations do
// not affect area. Unlike a scalar scale factor this also handles nonuniform
// scaling, rotated volume axes, shear and reflections without an inverse.
inline double surface_paint_triangle_area(const Vec3d& a, const Vec3d& b,
                                         const Vec3d& c, const Matrix3d& linear)
{
    const Vec3d ab = linear * (b - a);
    const Vec3d ac = linear * (c - a);
    return ab.cross(ac).norm() * 0.5;
}

} // namespace Slic3r
