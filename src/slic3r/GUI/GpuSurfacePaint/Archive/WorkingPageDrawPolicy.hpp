#ifndef slic3r_GUI_WorkingPageDrawPolicy_hpp_
#define slic3r_GUI_WorkingPageDrawPolicy_hpp_

#include <cstddef>
#include <cstdint>

namespace Slic3r::GUI {

enum class GpuPaintPageDrawAccess : uint8_t {
    // A consumer may follow any current COW root into its pinned parent pages.
    PreserveComputePins,
    // The source-facet vertex ownership gate excludes every current COW facet.
    // Only this parent range's complete immutable dependencies can be read.
    // Pin ownership is unchanged; prepare_active() restores their residency
    // before the next current-layer draw or compute dispatch.
    ParentOnly
};

// Production batch planning, independent of GL residency and allocation.
// Dependencies returns a pointer to the root's unique transitive block list.
// The caller supplies its existing set; no model-sized directory is created.
template<class BlockSet, class Dependencies>
uint32_t gpu_paint_plan_page_draw_batch(
    uint32_t first, uint32_t limit, uint32_t capacity,
    const BlockSet& pins, GpuPaintPageDrawAccess access,
    Dependencies dependencies, BlockSet& needed)
{
    if (access == GpuPaintPageDrawAccess::ParentOnly)
        needed.clear();
    else
        needed = pins;
    if (first >= limit || needed.size() > capacity) return 0u;
    uint32_t end = first;
    while (end < limit) {
        const auto* blocks = dependencies(end);
        std::size_t extra = 0u;
        if (blocks)
            for (uint32_t block : *blocks)
                if (!needed.count(block)) ++extra;
        if (extra > capacity - needed.size()) break;
        if (blocks) needed.insert(blocks->begin(), blocks->end());
        ++end;
    }
    return end - first;
}

} // namespace Slic3r::GUI
#endif
