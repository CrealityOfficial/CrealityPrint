#ifndef slic3r_GUI_BrushVisibility_hpp_
#define slic3r_GUI_BrushVisibility_hpp_

#include "libslic3r/Point.hpp"
#include <array>
#include <cmath>

namespace Slic3r::GUI {

enum class GpuPaintSeedVisibility { Invalid, Front, BackOrGrazing };

// As in surface_paint_local_to_world, omit translation so that offset
// instances have identical rounding at the edge of the visible hemisphere.
inline Vec3f gpu_paint_seed_normal(const std::array<Vec3f, 3>& points, const Matrix3d& linear, bool mirrored)
{
    const Vec3f a = (linear * points[0].cast<double>()).cast<float>();
    const Vec3f b = (linear * points[1].cast<double>()).cast<float>();
    const Vec3f c = (linear * points[2].cast<double>()).cast<float>();
    Vec3f normal = (b - a).cross(c - a);
    if (mirrored)
        normal = -normal;
    return normal;
}

// Normals are unnormalized cross products. Match the validity threshold of
// the facet grower and compare angles independently of the triangle area.
inline GpuPaintSeedVisibility gpu_paint_seed_visibility(const Vec3f& normal, const Vec3f& unit_ray)
{
    const float length = normal.norm();
    const float facing = normal.dot(unit_ray);
    if (!(length > 1e-12f) || !std::isfinite(length) || !std::isfinite(facing))
        return GpuPaintSeedVisibility::Invalid;
    return facing < -1e-6f * length ? GpuPaintSeedVisibility::Front : GpuPaintSeedVisibility::BackOrGrazing;
}

} // namespace Slic3r::GUI
#endif
