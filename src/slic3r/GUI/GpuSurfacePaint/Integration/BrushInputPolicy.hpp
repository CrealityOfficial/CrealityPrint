#ifndef slic3r_GUI_GpuPaintBrushInputPolicy_hpp_
#define slic3r_GUI_GpuPaintBrushInputPolicy_hpp_

#include "libslic3r/Point.hpp"
#include <algorithm>

namespace Slic3r::GUI {

// A projected brush must follow the picking ray. Parallel rays have a
// common direction, not a common origin. Freeze the direction in mesh
// coordinates so replay never consults a later camera.
struct GpuPaintBrushProjection {
    Vec3f parallel_ray = Vec3f::Zero();

    static GpuPaintBrushProjection orthographic(const Transform3d& transform, const Vec3d& forward)
    {
        GpuPaintBrushProjection result;
        result.parallel_ray = (transform.linear().inverse() * forward).normalized().cast<float>();
        return result;
    }

    Vec3f direction(const Vec3f& hit, const Vec3f& eye) const
    {
        if (!parallel_ray.isZero(0.f))
            return parallel_ray;
        const Vec3f ray = hit - eye;
        if (ray.squaredNorm() > 0.f)
            return ray.normalized();
        return Vec3f::UnitZ();
    }

    // TriangleSelector's cursor factory takes an origin rather than a ray.
    Vec3f cursor_source(const Vec3f& hit, const Vec3f& eye) const
    {
        if (parallel_ray.isZero(0.f))
            return eye;
        return hit - parallel_ray * std::max(1.f, (hit - eye).norm());
    }
};

// Read-only input to the common brush capability gate. Screen constraints do
// not alter the coverage operation represented by Circle/Sphere samples.
struct GpuPaintBrushScope {
    bool gpu_available = false;
    bool authority_tool = false;
    bool brush_tool = false;
    bool surface_cursor = false;
    bool height_cursor = false;
    bool vertical_only = false;
    bool horizontal_only = false;
    bool overhang_only = false;

    bool supported() const noexcept {
        return gpu_available && authority_tool && brush_tool &&
            (surface_cursor || (height_cursor && !overhang_only));
    }
};

// One accepted gesture owns a screen-space anchor and frozen direction. A
// surface miss only breaks the world-space capsule; it must not move this
// anchor. Release/cancellation explicitly resets validity, including (0, 0).
class GpuPaintBrushInputConstraint {
public:
    void begin(const Vec2d& anchor, bool vertical_only, bool horizontal_only) noexcept {
        m_anchor = anchor;
        m_axis = vertical_only ? Axis::Vertical : horizontal_only ? Axis::Horizontal : Axis::Free;
        m_active = true;
    }

    Vec2d project(const Vec2d& raw) const noexcept {
        Vec2d result = raw;
        if (m_active) {
            if (m_axis == Axis::Vertical) result.x() = m_anchor.x();
            else if (m_axis == Axis::Horizontal) result.y() = m_anchor.y();
        }
        return result;
    }

    void reset() noexcept { m_active = false; m_axis = Axis::Free; }
    bool active() const noexcept { return m_active; }

private:
    enum class Axis { Free, Vertical, Horizontal };
    Vec2d m_anchor = Vec2d::Zero();
    Axis m_axis = Axis::Free;
    bool m_active = false;
};

} // namespace Slic3r::GUI
#endif
