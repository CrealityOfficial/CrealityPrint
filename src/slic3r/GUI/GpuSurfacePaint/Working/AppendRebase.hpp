#ifndef slic3r_GUI_GpuPaintAppendRebase_hpp_
#define slic3r_GUI_GpuPaintAppendRebase_hpp_

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace Slic3r::GUI {
struct GpuPaintAppendRebaseRelocation {
    bool valid = false;
    uint32_t removed_segment_count = 0u;
    uint32_t removed_root_count = 0u;
};

// GPU copies preserve old indices until relocation runs. If pressure forces
// another suffix copy first, subtract both removed prefixes exactly once.
// Appended records in a pending prefix would mix epochs and must be rejected.
inline GpuPaintAppendRebaseRelocation gpu_paint_plan_append_rebase_relocation(
    uint32_t pending_removed_segments, uint32_t pending_removed_roots,
    uint32_t pending_segments, uint32_t pending_history_nodes,
    uint32_t uploaded_segments, uint32_t uploaded_roots,
    uint32_t removed_segments, uint32_t removed_roots)
{
    if (removed_segments == 0u || removed_segments >= uploaded_segments ||
        removed_roots >= uploaded_roots)
        return {};
    if ((pending_removed_segments != 0u || pending_removed_roots != 0u) &&
        (pending_segments != uploaded_segments ||
         (pending_history_nodes != 0u && pending_history_nodes != uploaded_roots)))
        return {};
    const uint64_t segments = uint64_t(pending_removed_segments) + removed_segments;
    const uint64_t roots = uint64_t(pending_removed_roots) + removed_roots;
    if (segments > std::numeric_limits<uint32_t>::max() ||
        roots > std::numeric_limits<uint32_t>::max())
        return {};
    return {true, static_cast<uint32_t>(segments), static_cast<uint32_t>(roots)};
}

// Include facets which became empty in any pending epoch: their stale GPU heads
// still need invalidating even though they are absent from the active list.
inline void gpu_paint_merge_append_rebase_head_facets(
    std::vector<uint32_t>& pending, std::vector<uint32_t>& active)
{
    if (pending.empty()) {
        pending.swap(active);
        return;
    }
    pending.insert(pending.end(), active.begin(), active.end());
    std::sort(pending.begin(), pending.end());
    pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
}
} // namespace Slic3r::GUI
#endif
