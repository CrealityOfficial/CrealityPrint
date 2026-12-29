#ifndef slic3r_GUI_BrushOverhang_hpp_
#define slic3r_GUI_BrushOverhang_hpp_

#include "libslic3r/Geometry.hpp"
#include <cmath>

namespace Slic3r::GUI {

// -1 disables filtering; an enabled zero-degree range admits no facets.
// Store the angle in immutable input, not a reference to the live UI control.
inline bool gpu_paint_brush_overhang_valid(float angle)
{
    return std::isfinite(angle) && (angle == -1.f || (angle >= 0.f && angle <= 90.f));
}

inline float gpu_paint_brush_overhang_limit(float angle)
{
    return -std::cos(Geometry::deg2rad(angle));
}

inline bool gpu_paint_brush_overhang_admits(const Vec3f& normal_world, float limit)
{
    const float length = normal_world.norm();
    return normal_world.allFinite() && std::isfinite(length) && length > 0.f &&
        normal_world.z() / length < limit;
}

} // namespace Slic3r::GUI
#endif
