#ifndef slic3r_GUI_PendingPreviewFormat_hpp_
#define slic3r_GUI_PendingPreviewFormat_hpp_
#include <cstddef>
namespace Slic3r::GUI {
// Must match pending_paint_state in gpu_paint_gouraud.fs. The eighth texel
// carries the frozen overhang predicate; group headers have the same stride.
inline constexpr size_t kGpuPaintPendingRecordTexels = 8u;
inline constexpr size_t kGpuPaintPendingSampleTexels = 2u * kGpuPaintPendingRecordTexels;
// Shared preview-only ceiling for CPU admission and GPU upload/growth.
inline constexpr size_t kGpuPaintPendingReachableBudgetBytes = size_t(512u) << 20u;
}
#endif
