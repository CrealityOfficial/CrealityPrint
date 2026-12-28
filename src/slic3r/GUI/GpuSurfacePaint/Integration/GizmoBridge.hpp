#ifndef slic3r_GpuPaintGizmoBridge_hpp_
#define slic3r_GpuPaintGizmoBridge_hpp_

#include <cstdint>

namespace Slic3r::GUI {

// Per-event timings recorded by the GPU Brush Preview bridge. Keeping these in
// a value object prevents the legacy gizmo event handler from carrying a group
// of GPU-only counters through its CPU fallback path.
struct GpuPaintDragUpstreamTiming {
    uint64_t support_us = 0;
    uint64_t begin_us = 0;
    uint64_t cursor_sample_us = 0;
    uint64_t append_us = 0;
    uint64_t dirty_us = 0;
    uint64_t sample_count = 0;
};

// Context shared by the generic event setup and the GPU brush-preview bridge.
// The bridge completes the upstream profile before it cancels a failed preview,
// preserving the profiling boundary of the original inline implementation.
struct GpuPaintDragUpstreamProfileContext {
    bool enabled = false;
    bool finished = false;
    uint64_t event_started_us = 0;
    uint64_t raycast_calls_before = 0;
    uint64_t raycast_total_before_us = 0;
    uint64_t event_gap_us = 0;
    uint64_t setup_us = 0;
    uint64_t projection_us = 0;
    uint64_t projection_input_position_count = 0;
    uint64_t projection_raycast_position_count = 0;
    uint64_t projection_output_position_count = 0;
    uint64_t projection_closest_facet_count = 0;
    GpuPaintDragUpstreamTiming timing;
};

struct GpuPaintBrushPreviewResult {
    bool handled = false;
};

} // namespace Slic3r::GUI

#endif
