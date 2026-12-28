#pragma once
#include "../Working/PersistentHierarchyWorkingRuntime.hpp"

namespace Slic3r::GUI {
// Immutable RegionCells need no intermediate user-visible publication. Batch
// more existing facet spans to avoid a fence/event round trip per few thousand
// leaves. This is a scheduling target only: pin, COW, byte and watchdog admission
// may still shrink a dispatch. The 4096-cell indivisible span is unchanged.
inline void gpu_paint_configure_region_slices(GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    const uint32_t records = options.page_native_fast_path ? 16384u : 4096u;
    options.max_single_root_segments_per_slice = records;
    options.max_single_root_segments_per_catch_up_slice = records * 2u;
}
}
