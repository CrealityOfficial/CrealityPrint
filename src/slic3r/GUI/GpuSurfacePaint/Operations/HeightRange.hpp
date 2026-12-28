#ifndef slic3r_GUI_GpuPaintHeightRange_hpp_
#define slic3r_GUI_GpuPaintHeightRange_hpp_
#include "../Working/PersistentHierarchySegmentBuilder.hpp"
#include <array>

namespace Slic3r { class MeshChunkTree; }
namespace Slic3r::GUI {
class GpuPaintWorkingPageArchive;
// Before registering a NEW height sample, discard only older predicates
// dominated by a proven whole-facet write in that sample. Requires the
// complete, uncompacted input and its original Page baseline.
uint32_t gpu_paint_prune_overwritten_height_roots(
    GpuPaintPersistentHierarchyWorkingWire& wire,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& contracts,
    size_t sample_begin, const GpuPaintWorkingPageArchive& baseline);

struct GpuPaintHeightRangePageBudget {
    const GpuPaintWorkingPageArchive* archive = nullptr;
    uint32_t block_limit = 0u;
    // Earlier samples can replace dependencies before this input runs.
    bool repeated_input = false;
    // Only a complete, uncompacted predecessor wire can prove which roots
    // retain or remove their baseline dependencies. Null keeps singleton input.
    const GpuPaintPersistentHierarchyWorkingWire* predecessor_wire = nullptr;
    // Enable only for a single stroke with a complete same-target predecessor.
    uint32_t merge_target = UINT32_MAX;
};
// Same inclusion tolerance as TriangleSelector::HeightRange. The boundary
// refinement uses the frozen PaintPrecisionContract, in world millimetres.
inline constexpr double kGpuPaintHeightRangeTolerance = 0.02;
// Display-only union of the accepted height intervals, in the frozen affine Z
// coordinate (translation cancels). Never part of Store, history or serialization.
struct GpuPaintHeightRangePreview {
    std::vector<std::array<float, 2>> bands;
    Vec3f z_row = Vec3f::Zero();
    uint64_t stroke_id = 0u;
    uint64_t revision = 0u;
    uint32_t target_state = 0u;
};
bool gpu_paint_append_height_range_preview(
    GpuPaintHeightRangePreview& preview, double lower_z, double height, uint32_t target_state);

// Root count alone does not bound work: a tall sliver intersecting both height
// planes may create thousands of boundary cells. Freeze the lattice once and
// partition using source count, refinement work and immutable page dependencies.
// Later samples keep at most one dependency-growing root per batch. Only
// roots proved whole-root for predecessors and this sample, with no baseline
// Page dependencies, may share it.
// Compact height roots remain compact through partitioning and are expanded
// directly into the final wire by admission, with no model-sized staging copy.
inline constexpr uint32_t kGpuPaintHeightRangeRootsPerBatch = 8192u;
inline constexpr uint64_t kGpuPaintHeightRangeWorkPerBatch = 131072u;
// Only independent batches from one accepted height sample may be reordered.
inline constexpr uint32_t kGpuPaintHeightLocalityBatchWindow = 128u;
struct GpuPaintHeightRangeBatchReport {
    uint32_t elided_roots = 0u;
    uint32_t root_count = 0u;
    uint32_t batch_count = 0u;
    uint32_t refined_root_count = 0u;
    uint32_t oversized_singleton_count = 0u;
    uint64_t max_root_work = 0u;
    uint64_t max_batch_work = 0u;
    uint64_t total_estimated_work = 0u;
    uint32_t page_budget_splits = 0u;
    uint32_t max_batch_blocks = 0u;
    uint32_t oversized_page_facet = UINT32_MAX;
    uint32_t repeated_proven_roots = 0u;
    uint32_t repeated_singleton_roots = 0u;
    uint32_t repeated_uncertain_roots = 0u;
    uint32_t repeated_grouped_uncertain_roots = 0u;
    uint32_t repeated_zero_dependency_grouped_roots = 0u;
    uint32_t repeated_dependency_splits = 0u;
    uint64_t predecessor_proof_capacity_bytes = 0u;
    bool predecessor_proof_scratch_rejected = false;
    uint32_t locality_windows = 0u;
    uint32_t locality_reordered_batches = 0u;
    uint32_t locality_pin_windows_before = 0u;
    uint32_t locality_pin_windows_after = 0u;
    bool locality_scratch_rejected = false;
};
// Scheduling estimate only. Never enumerates cells or decides their paint state;
// exact classification/refinement and capacity admission remain GPU-owned.
// Zero denotes an invalid root/height contract.
uint64_t gpu_paint_height_range_root_work_estimate(
    const GpuPaintSparseFixedPointRootGpuRecord& root,
    const GpuPaintSparseFixedPointContract& fixed_point);
inline constexpr uint32_t kGpuPaintHeightSingleRootSliceRoots = 4096u;
inline constexpr uint64_t kGpuPaintHeightSingleRootSliceWork = 2'000'000u;
// A sealed, private replay has no per-frame preview deadline. Group more
// work per fence. These estimates do not change shader or page admission.
inline constexpr uint32_t kGpuPaintHeightReplayRoots = 8192u;
inline constexpr uint64_t kGpuPaintHeightReplayWork = 8'000'000u;
struct GpuPaintHeightWorkSlice {
    uint32_t segment_count = 0u;
    uint32_t root_count = 0u;
    uint64_t estimated_work = 0u;
};
// Trim to whole descriptors before admission. An indivisible descriptor's
// minimum queue size must participate in both scratch and residency planning.
inline uint32_t gpu_paint_bound_height_slice(const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t begin, uint32_t end, uint32_t& frontier_capacity)
{
    if (begin >= end || end > wire.segments.size()) return begin;
    const uint32_t first = wire.segments[begin].root_count;
    if (!first || first > kGpuPaintPersistentHierarchyWorkingMaxFrontier) return begin;
    if (frontier_capacity < first) frontier_capacity = first;
    uint32_t remaining = frontier_capacity;
    for (uint32_t i = begin; i < end; ++i) {
        const uint32_t count = wire.segments[i].root_count;
        if (count > remaining) return i;
        remaining -= count;
    }
    return end;
}

// A replay can group whole neighboring descriptors, including multi-root
// peers. Their order, pin units and exact predicates remain unchanged.
GpuPaintHeightWorkSlice gpu_paint_plan_height_replay_slice(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied_segments,
    uint32_t root_limit = kGpuPaintHeightReplayRoots,
    uint64_t work_limit = kGpuPaintHeightReplayWork);
// Descriptor count is root count only for a verified contiguous singleton run.
// Actual archive pin admission and shader overflow remain the hard boundaries.
// One oversized root retains the existing exact shader-cursor continuation.
GpuPaintHeightWorkSlice gpu_paint_plan_height_single_root_slice(
    const GpuPaintPersistentHierarchyWorkingWire& wire, uint32_t applied_segments,
    uint32_t root_limit = kGpuPaintHeightSingleRootSliceRoots,
    uint64_t work_limit = kGpuPaintHeightSingleRootSliceWork);
bool gpu_paint_partition_height_range_segment(
    GpuPaintPersistentHierarchyWorkingSegment&& segment,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_batches,
    uint32_t roots_per_batch = kGpuPaintHeightRangeRootsPerBatch,
    uint64_t work_per_batch = kGpuPaintHeightRangeWorkPerBatch,
    GpuPaintHeightRangeBatchReport* out_report = nullptr,
    const GpuPaintHeightRangePageBudget* page_budget = nullptr);
bool gpu_paint_partition_height_range_segment(
    const GpuPaintPersistentHierarchyWorkingSegment& segment,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_batches,
    uint32_t roots_per_batch = kGpuPaintHeightRangeRootsPerBatch,
    uint64_t work_per_batch = kGpuPaintHeightRangeWorkPerBatch,
    GpuPaintHeightRangeBatchReport* out_report = nullptr,
    const GpuPaintHeightRangePageBudget* page_budget = nullptr);

// Keep paged brush descriptors small enough for a later archive checkpoint to
// change their dependencies without turning every source facet into a separate
// descriptor. The runtime still performs exact pin admission for each slice.
inline constexpr uint32_t kGpuPaintPagedBrushRootsPerBatch = 8u;
inline constexpr uint32_t kGpuPaintPagedBrushBaselineBlocksPerBatch = 24u;
struct GpuPaintPagedBrushBatchReport {
    uint32_t batch_count = 0u;
    uint32_t max_batch_roots = 0u;
    uint32_t max_baseline_blocks = 0u;
    uint32_t dependency_splits = 0u;
    uint32_t oversized_singletons = 0u;
};
bool gpu_paint_partition_paged_brush_segment(
    GpuPaintPersistentHierarchyWorkingSegment segment,
    const GpuPaintWorkingPageArchive* archive,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_batches,
    GpuPaintPagedBrushBatchReport* out_report = nullptr);

// p0 is a mesh-local point on the lower world-Z plane; radius stores the full
// band height. AABB traversal only selects source roots. All cell decisions,
// including hidden and disconnected surfaces, execute in the working shader.
GpuPaintPersistentHierarchySegmentBuildStatus gpu_paint_build_height_range_segment(
    const TriangleMesh& mesh, const MeshChunkTree& tree,
    const SurfacePaintTransformMetric& metric,
    const GpuPaintStrokeBrushSample& sample, const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report);
} // namespace Slic3r::GUI
#endif
