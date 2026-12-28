#ifndef slic3r_GUI_GpuPaintPersistentHierarchyWorking_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyWorking_hpp_

// P4H-W2 drag-time wire contract for a persistent hierarchy working tree.
//
// The CPU is allowed to build one fixed-point root table per accepted brush
// segment and to append those immutable records to the GL owner.  Every
// micro-cell relation, refinement, coverage-union, allocation, and categorical
// state decision is made by compute shaders from these records.  Consequently
// Brush/height CPU code never chooses working leaves. Region tools supply
// exact logical assignments; compute locates/writes them in the private tree.
// Logical identity is the
// source-facet dyadic key; node_index/generation below are disposable physical
// locators and must never enter Store, history, persistence, or equality.
//
// The first working dispatch starts from the immutable committed image. Later
// append-only updates advance from publication-verified READY and its canonical
// COW roots/pages. A private checkpoint may materialize a completed prefix
// and rebase the host wire to a bounded overlapping suffix; wire_base records
// that retired prefix without changing the single-stroke transaction. Because
// a categorical parent coverage mask is not child-resolvable, treating that
// transport rebase as correctness-complete for arbitrary later refinement also
// requires a publication-verified coverage seal before the retired history is
// discarded. A deterministic prefix hash rejects non-append replacements. The
// candidate header remains STAGING until the final pass proves that no frontier,
// page, precision, or capacity failure occurred.

#include "../Rendering/PersistentHierarchyRuntime.hpp"
#include "../Geometry/SparseCoverage.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r::GUI {

// ABI16 packs ordered progress into one word, retaining96-byte WORK while
// allowing two-word64-predicate masks. ABI15 packed RegionCells using
// existing root words. ABI 14 added the 96-byte ordered Brush/WORK frontier;
// ABI 13 removed retired process bindings. Keep host and shader paired. These
// private wire versions do not change Sparse/Page formats or saved projects.
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingAbiVersion = 20u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingWorkgroupSize = 64u;
// Binding 13 holds Page dirty evidence (or a temporary history-patch payload).
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingRequiredBindings = 14u;
// The retained host wire is a sliding suffix above a publication-verified READY
// image. This is a compaction trigger, not a stroke-length limit.
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingWireCompactionThreshold = 1024u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments = 64u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingMaxRoots = 4'000'000u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingMaxBrushRoots = 80'000'000u;
// A height drag may revisit roots across overlapping bands. These host
// history limits are independent of the active GPU traversal queue.
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingMaxHeightRoots = 12'000'000u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingMaxBrushUnionFacets = 12'000'000u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingMaxFrontier = 4'000'000u;

// One std430 descriptor selects a contiguous range in the immutable 64-byte
// fixed-root array and freezes all integer relation/coverage inputs for that
// segment.  error_bound_u16 is the conservative categorical uncertainty paired
// with the sample count.  target_state is common to the complete stroke and is
// repeated here only so corrupted/mixed descriptors fail validation in-shader.
// RegionCells carries its per-cell business target in the fixed-root record;
// descriptor target_state remains the common transaction discriminator.
enum class GpuPaintWorkingOperation : uint32_t { Brush = 0u, HeightRange = 1u, RegionCells = 2u };

// Brush/Erase retains repeated geometric inputs for the whole stroke. This is
// an admission ceiling, not an allocation size or a distinct-frontier limit.
inline constexpr uint32_t gpu_paint_working_root_limit(GpuPaintWorkingOperation operation)
{
    if (operation == GpuPaintWorkingOperation::HeightRange)
        return kGpuPaintPersistentHierarchyWorkingMaxHeightRoots;
    return operation == GpuPaintWorkingOperation::Brush ?
        kGpuPaintPersistentHierarchyWorkingMaxBrushRoots : kGpuPaintPersistentHierarchyWorkingMaxRoots;
}

inline constexpr uint32_t gpu_paint_working_union_limit(GpuPaintWorkingOperation operation)
{
    if (operation == GpuPaintWorkingOperation::HeightRange)
        return kGpuPaintPersistentHierarchyWorkingMaxHeightRoots;
    return operation == GpuPaintWorkingOperation::Brush ?
        kGpuPaintPersistentHierarchyWorkingMaxBrushUnionFacets : kGpuPaintPersistentHierarchyWorkingMaxFrontier;
}

inline constexpr bool gpu_paint_working_root_count_fits(
    GpuPaintWorkingOperation operation, uint64_t retained, uint64_t appended)
{
    const uint64_t limit = gpu_paint_working_root_limit(operation);
    return retained <= limit && appended <= limit - retained;
}

// A Brush parent coverage mask cannot reconstruct coverage in later children.
// Keep this stroke's geometry until a verified coverage seal exists. Page
// checkpoints may still retire physical windows, within the original budgets.
// Height and exact Region assignments retain their existing bounded overlap.
inline bool gpu_paint_working_history_may_retire(GpuPaintWorkingOperation operation)
{
    switch (operation) {
    case GpuPaintWorkingOperation::HeightRange:
    case GpuPaintWorkingOperation::RegionCells:
        return true;
    case GpuPaintWorkingOperation::Brush:
    default:
        return false;
    }
}

struct alignas(16) GpuPaintPersistentHierarchyWorkingSegmentGpuRecord {
    uint32_t root_offset = 0u;
    uint32_t root_count = 0u;
    uint32_t relation_dimensions = 0u;
    uint32_t sample_count = 0u;

    int32_t  brush_end_q = 0;
    uint32_t inside_radius_q = 0u;
    uint32_t outside_radius_q = 0u;
    uint32_t precision_edge_limit_q = 0u;

    uint32_t coverage_radius_q = 0u;
    uint32_t categorical_threshold_u16 = 0u;
    uint32_t error_bound_u16 = 0u;
    uint32_t target_state = 0u;

    uint32_t max_lod = 0u;
    uint32_t inside_proof_enabled = 0u;
    uint32_t operation = 0u;
    uint32_t reserved2 = 0u;
};

// Frontier nodes retain the canonical key plus the exact physical node that
// currently represents it in the private working image.  node_kind is Root or
// ChildNode; child nodes use node_index = slot * 4 + child and validate the slot
// generation before every access.  No consumer may persist this record.
struct alignas(16) GpuPaintPersistentHierarchyWorkingFrontierGpuRecord {
    uint32_t facet_id = 0u;
    uint32_t level = 0u;
    uint32_t path_lo = 0u;
    uint32_t path_hi = 0u;

    uint32_t node_kind = static_cast<uint32_t>(GpuPaintSparseParentKind::Root);
    uint32_t node_index = 0u;
    uint32_t node_generation = kGpuPaintSparseInvalidGeneration;
    uint32_t reserved = 0u;

    // P2 time-slice continuation.  A cell that exhausts the global work
    // quantum is re-enqueued with the next unconsumed history cursor and its
    // exact categorical accumulator.  These fields are zero for fresh cells
    // and are private scratch just like the physical node locator above.
    uint32_t history_cursor = kGpuPaintSparseInvalidSlot;
    uint32_t union_mask = 0u;
    uint32_t categorical_threshold_u16 = 0u;
    uint32_t error_bound_u16 = 0u;
    uint32_t sample_count = 0u;
    uint32_t deepest_max_lod = 0u;
    uint32_t accumulation_flags = 0u;
    // With FrontierIncrementalHistoryStart, the first new per-facet history
    // node for this frozen slice. Children retain it; full replay ignores it.
    // Otherwise this word is reserved and remains zero. WORK resumes through
    // history_cursor, not this start hint.
    uint32_t reserved1 = 0u;

    // Ordered Brush packets contain at most64 new descriptors. Bit i refers
    // to frozen slice_base_segment_count + i. The physical node is unchanged
    // until its virtual classifications finish; every field survives WORK.
    uint32_t pending_new_mask = 0u;
    uint32_t child_new_mask = 0u;
    uint32_t birth_replay_end = 0u;
    uint32_t child_birth_replay_end = 0u;
    // Bits0..2 retain raw residency; bits3..4 are classification stage;
    // Bit 5 requests child visits. Bits 8..10 freeze the first unresolved
    // parent descriptor. Other bits remain reserved and checked.
    uint32_t virtual_residency_and_progress = 0u;
    uint32_t virtual_coverage_mask = 0u;
    uint32_t pending_new_mask_hi = 0u;
    uint32_t child_new_mask_hi = 0u;

    constexpr uint32_t ordered_residency() const noexcept
        { return virtual_residency_and_progress & 7u; }
    constexpr uint32_t ordered_classification_stage() const noexcept
        { return (virtual_residency_and_progress >> 3u) & 3u; }
    constexpr uint32_t ordered_needs_child_visit() const noexcept
        { return (virtual_residency_and_progress >> 5u) & 1u; }
};

// Shared std430/indirect control.  The host resets it before each recomputation
// and then runs a fixed max_lod pass schedule without reading it.  The finalizer
// publishes READY only when every count is within capacity and all error fields
// remain zero.  The two indirect command triples are alternated with frontier
// ping-pong buffers; zero workgroups are a valid completed level.
struct alignas(16) GpuPaintPersistentHierarchyWorkingControlGpuRecord {
    uint32_t current_count = 0u;
    uint32_t next_count = 0u;
    uint32_t frontier_capacity = 0u;
    uint32_t segment_count = 0u;

    uint32_t allocation_count = 0u;
    uint32_t reused_page_count = 0u;
    uint32_t uniform_override_count = 0u;
    uint32_t state_write_count = 0u;

    uint32_t max_lod_observed = 0u;
    uint32_t overflow_flags = 0u;
    uint32_t error_flags = 0u;
    uint32_t exhausted = 0u;

    uint32_t indirect_args[3] = {0u, 1u, 1u};
    uint32_t publication_state =
        static_cast<uint32_t>(GpuPaintPersistentHierarchyPublicationState::Empty);

    uint32_t visited_cell_count = 0u;
    uint32_t segment_cell_test_count = 0u;
    uint32_t boundary_terminal_count = 0u;
    uint32_t reserved0 = 0u;

    uint32_t level_pass_count = 0u;
    uint32_t work_quota_pass = 0u; // First WORK boundary, one based.
    uint32_t carried_frontier_count = 0u; // Records copied after that boundary.
    uint32_t work_cursor_suspended = 0u;
};

static_assert(sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord) == 64u);
static_assert(sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) == 96u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, pending_new_mask) == 64u);
static_assert(alignof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) == 16u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, child_new_mask) == 68u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, birth_replay_end) == 72u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, child_birth_replay_end) == 76u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, virtual_residency_and_progress) == 80u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, virtual_coverage_mask) == 84u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, pending_new_mask_hi) == 88u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord, child_new_mask_hi) == 92u);
static_assert(sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord) == 96u);
static_assert(offsetof(GpuPaintPersistentHierarchyWorkingControlGpuRecord,
                       indirect_args) == 48u);

inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingOverflowFrontier = 1u << 0u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingOverflowWork = 1u << 1u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingOverflowCowOverride = 1u << 2u;
// Fresh/source-seeded frontier items must replay the complete per-facet stroke
// history. Incremental READY-seeded items leave this flag clear and consume
// only the suffix beginning at u_applied_segment_count.
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingFrontierFullReplay = 1u << 0u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingFrontierContinuation = 1u << 1u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingFrontierIncrementalHistoryStart = 1u << 2u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingFrontierOrderedBrush = 1u << 3u;
inline constexpr uint32_t kGpuPaintOrderedBrushBatchMaxSegments = 32u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingErrorInvalidSegment = 1u << 0u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingErrorInvalidRoot = 1u << 1u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingErrorInvalidNode = 1u << 2u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingErrorPrecision = 1u << 3u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyWorkingErrorAllocation = 1u << 4u;

struct GpuPaintPersistentHierarchyWorkingSegment {
    GpuPaintWorkingOperation operation = GpuPaintWorkingOperation::Brush;
    GpuPaintSparseFixedPointContract fixed_point;
    GpuPaintSparseCoverageContract coverage;
    std::vector<GpuPaintSparseFixedPointRootGpuRecord> roots;

    // Compact CPU staging omits the clip plane and GPU record alignment words.
    struct alignas(16) HeightRoot {
        uint32_t facet_id = 0u;
        int32_t az = 0, bz = 0, cz = 0;
        int32_t ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;

        GpuPaintSparseFixedPointRootGpuRecord expanded() const
        {
            GpuPaintSparseFixedPointRootGpuRecord root;
            root.facet_id = facet_id;
            root.ax = ax; root.ay = ay; root.az = az;
            root.bx = bx; root.by = by; root.bz = bz;
            root.cx = cx; root.cy = cy; root.cz = cz;
            return root;
        }
        static HeightRoot from(const GpuPaintSparseFixedPointRootGpuRecord& root)
        {
            return {root.facet_id, root.az, root.bz, root.cz, root.ax, root.ay,
                    root.bx, root.by, root.cx, root.cy};
        }
    };
    static_assert(sizeof(HeightRoot) == 48u);
    using HeightRoots = SurfacePaintHostVector<HeightRoot>;
    HeightRoots height_roots;
};

// One source facet is the page cache's minimum admission unit. Partition only
// scheduling descriptors: every root keeps its original frozen predicate/key.
bool gpu_paint_partition_working_segment_roots(
    GpuPaintPersistentHierarchyWorkingSegment segment, uint32_t roots_per_batch,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_segments);

struct GpuPaintPersistentHierarchyWorkingWire {
    uint32_t abi_version = kGpuPaintPersistentHierarchyWorkingAbiVersion;
    uint32_t target_state = 0u;
    std::vector<GpuPaintPersistentHierarchyWorkingSegmentGpuRecord> segments;
    std::vector<GpuPaintSparseFixedPointRootGpuRecord> roots;
    std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> initial_frontier;
    // Height execution reconstructs bounded GPU frontier records from the
    // canonical wire roots. Retain only the source-facet union on the host.
    std::vector<uint32_t> initial_height_facets;
    // Hash state after each complete descriptor/root payload.  The public
    // prefix-hash validator deliberately recomputes from the wire so callers
    // can detect arbitrary edits; the drag runtime may use this trusted cache
    // because this wire is append-only for the lifetime of a stroke.
    std::vector<uint64_t> prefix_payload_hashes;

    size_t initial_frontier_count() const
    {
        return initial_frontier.size() + initial_height_facets.size();
    }

    bool valid_initial_frontier_storage() const
    {
        if (segments.empty())
            return initial_frontier.empty() && initial_height_facets.empty();
        return segments.front().operation == static_cast<uint32_t>(GpuPaintWorkingOperation::HeightRange) ?
            initial_frontier.empty() : initial_height_facets.empty();
    }
};

// Session-owned state for append-only wire construction.  The facet epoch
// avoids rebuilding/sorting the complete union frontier for every mouse
// sample, while retaining the backing allocation across strokes of one mesh.
// It is CPU-side bookkeeping only and is not part of the GPU wire ABI.
struct GpuPaintPersistentHierarchyWorkingWireAppendState {
    uint32_t source_facet_count = 0u;
    uint32_t frontier_epoch = 1u;
    uint32_t target_state = 0u;
    uint32_t coverage_pattern_version = 0u;
    uint32_t coverage_sample_count = 0u;
    uint16_t coverage_threshold_u16 = 0u;
    uint16_t max_lod = 0u;
    bool initialized = false;
    std::vector<uint32_t> frontier_visit_epochs;

    void reset()
    {
        source_facet_count = 0u;
        target_state = 0u;
        coverage_pattern_version = 0u;
        coverage_sample_count = 0u;
        coverage_threshold_u16 = 0u;
        max_lod = 0u;
        initialized = false;
        ++frontier_epoch;
        if (frontier_epoch == 0u) {
            std::fill(frontier_visit_epochs.begin(),
                      frontier_visit_epochs.end(), 0u);
            frontier_epoch = 1u;
        }
    }
};

// Per-source-facet CSR index from historical segment indices. The shader uses
// this to replay only the segments that actually reach a facet, instead of
// iterating the complete cumulative wire for every frontier cell.
struct GpuPaintPersistentHierarchyWorkingHistoryIndex {
    std::vector<uint32_t> facet_segment_offsets;
    std::vector<uint32_t> facet_segment_indices;
};

enum class GpuPaintPersistentHierarchyWorkingStatus : uint8_t {
    Success = 0,
    InvalidArgument,
    InvalidTargetState,
    SegmentLimitExceeded,
    RootLimitExceeded,
    InvalidFixedPointContract,
    InvalidCoverageContract,
    IncompatibleStrokeContract,
    EmptyRootSet,
    InvalidRoot,
    DuplicateFacet,
    SizeOverflow,
    FrontierLimitExceeded,
    AdmissionRejected
};

inline const char* gpu_paint_persistent_hierarchy_working_status_name(
    GpuPaintPersistentHierarchyWorkingStatus status)
{
    switch (status) {
    case GpuPaintPersistentHierarchyWorkingStatus::Success:                    return "success";
    case GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument:            return "invalid_argument";
    case GpuPaintPersistentHierarchyWorkingStatus::InvalidTargetState:         return "invalid_target_state";
    case GpuPaintPersistentHierarchyWorkingStatus::SegmentLimitExceeded:       return "segment_limit_exceeded";
    case GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded:          return "root_limit_exceeded";
    case GpuPaintPersistentHierarchyWorkingStatus::InvalidFixedPointContract:  return "invalid_fixed_point_contract";
    case GpuPaintPersistentHierarchyWorkingStatus::InvalidCoverageContract:    return "invalid_coverage_contract";
    case GpuPaintPersistentHierarchyWorkingStatus::IncompatibleStrokeContract: return "incompatible_stroke_contract";
    case GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet:               return "empty_root_set";
    case GpuPaintPersistentHierarchyWorkingStatus::InvalidRoot:                return "invalid_root";
    case GpuPaintPersistentHierarchyWorkingStatus::DuplicateFacet:             return "duplicate_facet";
    case GpuPaintPersistentHierarchyWorkingStatus::SizeOverflow:               return "size_overflow";
    case GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded:      return "frontier_limit_exceeded";
    case GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected:          return "admission_rejected";
    }
    return "unknown";
}

struct GpuPaintPersistentHierarchyWorkingReport {
    GpuPaintPersistentHierarchyWorkingStatus status =
        GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument;
    uint32_t segment_count = 0u;
    uint32_t root_record_count = 0u;
    uint32_t union_root_count = 0u;
    uint32_t appended_root_record_count = 0u;
    uint32_t appended_frontier_count = 0u;
    uint64_t segment_cell_test_budget = 0u;
    uint64_t scratch_bytes = 0u;
    uint32_t first_segment = UINT32_MAX;
    uint32_t first_facet = UINT32_MAX;
    uint32_t compacted_segment_count = 0u;
    uint32_t compacted_root_record_count = 0u;
};

// Creates deterministic wire input for the supplied frozen segment sequence.
// Per-segment roots are sorted by facet ID and the initial frontier is the sorted
// union of facets.  The shader's relation/mask union is commutative, so changing
// segment order cannot change logical output even though descriptor offsets
// naturally follow upload order.  All segments must freeze one coverage
// pattern/sample count/threshold and one target state.  Failure is transactional
// and leaves out_wire unchanged.
GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_build_persistent_hierarchy_working_wire(
    const std::vector<GpuPaintPersistentHierarchyWorkingSegment>& segments,
    uint32_t target_state,
    GpuPaintPersistentHierarchyWorkingWire& out_wire,
    GpuPaintPersistentHierarchyWorkingReport& out_report);

// Appends exactly one validated segment to the retained wire. Unlike the
// complete builder, this never revisits prior descriptors/roots or rebuilds
// the historical frontier union. Frontier records (or compact height IDs)
// preserve deterministic first-seen order (roots are canonical within each segment), which is
// semantically equivalent to the complete builder's sorted union.
// Failure leaves the accepted payload and append state unchanged. Reserved
// capacities may grow before an allocation rejection and remain accounted.
GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_append_persistent_hierarchy_working_wire(
    const GpuPaintPersistentHierarchyWorkingSegment& segment,
    uint32_t target_state,
    uint32_t source_facet_count,
    GpuPaintPersistentHierarchyWorkingWire& wire,
    GpuPaintPersistentHierarchyWorkingWireAppendState& append_state,
    GpuPaintPersistentHierarchyWorkingReport& out_report);

// Rebuilds the retained wire as the exact suffix [remove_segment_count, end).
// The caller may publish this suffix only above a READY image that has already
// materialized every removed segment. Descriptor offsets, hashes, frontier and
// append bookkeeping are rebuilt transactionally. At least one materialized
// segment remains, avoiding an ambiguous empty-wire READY identity.
GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_compact_persistent_hierarchy_working_wire_prefix(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    const GpuPaintPersistentHierarchyWorkingWireAppendState& append_state,
    uint32_t remove_segment_count,
    uint32_t source_facet_count,
    GpuPaintPersistentHierarchyWorkingWire& out_wire,
    GpuPaintPersistentHierarchyWorkingWireAppendState& out_append_state,
    GpuPaintPersistentHierarchyWorkingReport& out_report);

// Builds the CSR facet -> historical segment index from an already canonical
// retained wire. facet_segment_offsets has facet_count + 1 entries; each
// facet_segment_indices entry references wire.segments by upload order. Failure
// is transactional and leaves out_index unchanged.
GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_build_persistent_hierarchy_working_history_index(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t facet_count,
    GpuPaintPersistentHierarchyWorkingHistoryIndex& out_index,
    GpuPaintPersistentHierarchyWorkingReport& out_report);

// Debug serialization of one complete cumulative stroke wire. The file is a
// self-describing binary record of the exact segments/roots consumed by both
// the GPU working shader and the CPU coverage oracle, so an offline replay tool
// can reproduce a manual stroke deterministically. Failure is transactional
// and leaves the destination file untouched.
bool gpu_paint_persistent_hierarchy_working_dump_wire(
    const std::vector<GpuPaintPersistentHierarchyWorkingSegment>& segments,
    uint32_t target_state,
    uint64_t stroke_id,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t update_serial,
    const std::string& path,
    std::string& out_error,
    const GpuPaintPersistentHierarchyWorkingWire* retained_wire = nullptr);

bool gpu_paint_persistent_hierarchy_working_load_wire(
    const std::string& path,
    std::vector<GpuPaintPersistentHierarchyWorkingSegment>& out_segments,
    uint32_t& out_target_state,
    uint64_t& out_stroke_id,
    uint64_t& out_mesh_revision,
    uint64_t& out_domain_revision,
    uint64_t& out_base_commit_revision,
    uint64_t& out_update_serial,
    std::string& out_error);

// Validates the retained host union independently from bounded GPU queue storage.
// The union may exceed the active queue: runtime seeds each incremental slice.
// Accounts segment, fixed-root, two-queue and control/indirect scratch; page bytes
// belong to the persistent runtime. A zero budget or queue capacity is invalid.
GpuPaintPersistentHierarchyWorkingStatus
gpu_paint_admit_persistent_hierarchy_working_wire(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t gpu_frontier_capacity,
    uint64_t scratch_budget_bytes,
    GpuPaintPersistentHierarchyWorkingReport& out_report);

// Hashes the exact append-only prefix consumed by persistent READY seeding.
// Descriptors and their referenced fixed roots are serialized field-by-field;
// physical GL names, frontier ordering caches, and struct padding never enter
// the value. The full hash of prefix N must equal the prefix hash of N in every
// later cumulative wire before prior Page state may be reused.
bool gpu_paint_persistent_hierarchy_working_wire_prefix_hash(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t segment_count,
    uint64_t& out_hash);

// O(1) runtime-only variant for a wire produced solely through the complete
// builder or append API. Returns false when no matching append cache exists;
// callers must then use the validating function above.
bool gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    uint32_t segment_count,
    uint64_t& out_hash);

// CPU-only conservative W2 residency planner. phase0_owner_bytes includes all
// images retained by the borrowed Phase-0 owner. Two working layers (currently
// COW sparse overrides) are reserved even during first-update warm-up, because
// the next append makes READY and CANDIDATE live together. Evidence inputs are
// the actual/planned byte capacities for those sets; scratch_bytes is retained
// capacity, not merely the current logical upload length. A zero budget and
// integer overflow both reject.
bool gpu_paint_persistent_hierarchy_working_admit_peak_residency(
    uint64_t phase0_owner_bytes,
    uint64_t one_working_image_bytes,
    uint64_t ready_evidence_bytes,
    uint64_t candidate_evidence_bytes,
    uint64_t scratch_bytes,
    uint64_t budget_bytes,
    uint64_t& out_peak_bytes);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyWorking_hpp_
