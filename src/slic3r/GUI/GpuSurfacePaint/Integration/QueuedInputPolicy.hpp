#ifndef slic3r_GUI_QueuedInputPolicy_hpp_
#define slic3r_GUI_QueuedInputPolicy_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintAnnotationTarget.hpp"
#include "SingleStrokeInputPolicy.hpp"
#include "StrokeQueue.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace Slic3r::GUI {

// A rejected input never invalidates already accepted samples.
void notify_gpu_paint_input_rejection(const GpuPaintStrokeQueue& queue, bool allocation_failed);

// Triangle strokes are local to the hit volume. Hover and queue admission
// must agree, including when another volume already owns Page history.
inline constexpr bool gpu_paint_page_triangle_supported(SurfacePaintAnnotationTarget target) noexcept
{
    return target == SurfacePaintAnnotationTarget::MmuSegmentation ||
           target == SurfacePaintAnnotationTarget::FuzzySkin;
}

// Native Fill freezes the local plane into its read-only connected selection.
// Keep the legacy finite zero/nonunit half-space semantics; inactive planes
// ignore their unused normal. Overhang-only selection remains unsupported.
inline bool gpu_paint_fill_region_input_supported(
    const TriangleSelector::ClippingPlane& clipping, bool overhangs_only) noexcept
{
    return !overhangs_only && (!clipping.is_active() ||
        (clipping.normal.allFinite() && std::isfinite(clipping.offset)));
}

// Pointer uses the same screen chord accuracy as the existing CPU projection.
inline double gpu_paint_pointer_projection_resolution(
    bool hierarchy_authority, double radius, double zoom) noexcept
{
    return hierarchy_authority ? std::clamp(std::abs(radius * zoom) * 0.1, 1.0, 6.0) : 1.0;
}

// A disabled right paint button remains camera navigation, including Shift.
inline bool gpu_paint_pointer_button_supported(bool right_button, int right_state) noexcept
{
    return !right_button || right_state != -1;
}

inline bool gpu_paint_pointer_navigation_only(
    bool right_event, int right_state, bool active_capture) noexcept
{
    return right_event && !active_capture &&
        !gpu_paint_pointer_button_supported(true, right_state);
}

inline bool gpu_paint_pointer_release_matches(
    bool right_capture, bool left_up, bool right_up) noexcept
{
    return right_capture ? right_up : left_up;
}

inline bool gpu_paint_pointer_capture_finished(bool right_capture,
    bool left_up, bool right_up, bool motion, bool left_held, bool right_held) noexcept
{
    return gpu_paint_pointer_release_matches(right_capture, left_up, right_up) ||
        (motion && !(right_capture ? right_held : left_held));
}

// Projected groups are already ordered current-to-previous by the CPU helper.
// Retain the valid destination prefix and never bridge a miss/another volume.
template<class MeshAt>
inline size_t gpu_paint_pointer_projection_prefix_groups(
    size_t group_count, int captured_mesh, MeshAt&& mesh_at)
{
    size_t prefix = 0u;
    while (prefix < group_count && mesh_at(prefix) == captured_mesh) ++prefix;
    return prefix;
}

// Preserve the CPU projection's endpoint order, spacing and zero sentinel.
// Raycasting, mesh grouping and the existing world simplifier stay in the caller.
inline std::vector<Vec2d> gpu_paint_projected_mouse_seed_positions(
    const Vec2d& mouse, const Vec2d& previous, double resolution)
{
    std::vector<Vec2d> positions{mouse};
    if (previous != Vec2d::Zero()) {
        const double distance = (mouse - previous).norm();
        if (distance > EPSILON) {
            const size_t intervals = std::max<size_t>(1u,
                static_cast<size_t>(std::ceil(distance / std::max(resolution, 1.0))));
            const Vec2d step = (previous - mouse) / intervals;
            for (size_t interval = 1u; interval < intervals; ++interval)
                positions.emplace_back(mouse + interval * step);
            positions.emplace_back(previous);
        }
    }
    return positions;
}

// Seal the accepted prefix and release capture for both brush and fill.
// Budget exhaustion also suppresses the held gesture; a normal release passes
// zero after the input gate has observed its matching Up.
inline void gpu_paint_stop_queued_input(
    GpuPaintStrokeQueue& queue, GpuPaintSingleStrokeInputGate& gate,
    bool& rejected_gesture, bool& region_pointer_capture,
    uint8_t buttons_still_down) noexcept
{
    gate.reject_until_release(buttons_still_down);
    queue.seal();
    rejected_gesture = buttons_still_down != 0u;
    region_pointer_capture = false;
}

} // namespace Slic3r::GUI
#endif
