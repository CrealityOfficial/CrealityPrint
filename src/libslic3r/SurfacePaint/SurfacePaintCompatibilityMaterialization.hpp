#ifndef slic3r_SurfacePaint_SurfacePaintCompatibilityMaterialization_hpp_
#define slic3r_SurfacePaint_SurfacePaintCompatibilityMaterialization_hpp_

// CPU-only compatibility materialization for the final sparse-authority
// boundary. This module converts one immutable logical hierarchy snapshot into
// a deterministic plan that a later TriangleSelector/FacetsAnnotation adapter
// can consume without inspecting GPU pages or mutable GUI objects. It does not
// mutate TriangleSelector, publish Model state, serialize physical allocation,
// wait on GL, or decide whether pending stroke work may be discarded.
//
// All node identities remain source-facet dyadic keys. Mixed nodes explicitly
// request TriangleSelector's split_sides=3 subdivision and use the versioned
// SurfacePaint child permutation. Leaf-edge records retain exact integer line
// and interval coordinates. Consequently an adapter has enough information to
// reproduce internal T-junction compensation and to map source-boundary spans
// across facets without deriving topology from floating-point positions.

#include "SurfacePaintHierarchy.hpp"
#include "../TriangleSelector.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace Slic3r {

class SurfacePaintSparseStructuralSnapshotReceipt;
class SurfacePaintBackgroundWorkControl;
class SurfacePaintCompatibilityFragmentCacheAccess;

struct SurfacePaintCompatibilityFragmentCacheStats {
    uint64_t limit_bytes = 0u;
    uint64_t charged_bytes = 0u;
    uint64_t process_charged_bytes = 0u;
    uint64_t hits = 0u;
    uint64_t misses = 0u;
    uint64_t retained_roots = 0u;
    uint64_t retained_nodes = 0u;
    uint64_t value_evicted_roots = 0u;
    uint64_t value_evicted_nodes = 0u;
    uint64_t value_rejected_roots = 0u;
    uint64_t audit_retired_roots = 0u;
    uint64_t audit_retired_nodes = 0u;
    uint64_t audit_retired_bytes = 0u;
    uint64_t audit_active_leases = 0u;
};

struct SurfacePaintCompatibilityFragmentCacheAuditCount {
    uint64_t roots = 0u, nodes = 0u, bytes = 0u;
};

struct SurfacePaintCompatibilityFragmentCacheAuditSample {
    uint32_t facet = UINT32_MAX;
    uint64_t cached_nodes = 0u, current_nodes = 0u;
    SurfacePaintHierarchyNodeKind current_kind = SurfacePaintHierarchyNodeKind::Uniform;
    bool current_kind_known = true;
};

// Worker-only diagnostics over cache-sized immutable inputs. A completed pass
// is a bounded observation, never a proof or a simultaneous cache snapshot.
// Retired bytes leave the resident index; outstanding leases remain charged.
struct SurfacePaintCompatibilityFragmentCacheAuditReport {
    bool valid_input = false, completed = false, cancelled = false;
    uint64_t compared_nodes = 0u, elapsed_us = 0u;
    uint64_t retired_leased_bytes = 0u, retire_raced_roots = 0u;
    SurfacePaintCompatibilityFragmentCacheAuditCount examined, exact_match;
    SurfacePaintCompatibilityFragmentCacheAuditCount missing_root, node_count_changed;
    SurfacePaintCompatibilityFragmentCacheAuditCount key_changed, kind_changed, state_changed;
    SurfacePaintCompatibilityFragmentCacheAuditCount scope_skipped, non_root_skipped, retired;
    // The category counts refer to OLD retained inputs; current_nodes counts
    // their corresponding current roots. These diagnostics never enter proof.
    SurfacePaintCompatibilityFragmentCacheAuditCount count_changed_now_uniform, count_changed_now_mixed;
    SurfacePaintCompatibilityFragmentCacheAuditCount count_changed_kind_unknown, count_only_unchanged;
    uint64_t count_changed_current_nodes = 0u, count_changed_uniform_current_nodes = 0u;
    uint64_t count_changed_mixed_current_nodes = 0u;
    uint64_t count_changed_unknown_current_nodes = 0u;
    uint32_t count_changed_sample_count = 0u;
    std::array<SurfacePaintCompatibilityFragmentCacheAuditSample, 8u> count_changed_samples{};
};

struct SurfacePaintCompatibilityResidentFacetHintRequest {
    uint32_t snapshot_version = kSurfacePaintHierarchySnapshotVersion, facet_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    size_t max_facets = 4096u;
};
enum class SurfacePaintCompatibilityResidentFacetHintStatus : uint8_t {
    Ready, Truncated, Cancelled, InvalidInput, MemoryRejected, Exception
};
struct SurfacePaintCompatibilityResidentFacetHints {
    SurfacePaintCompatibilityResidentFacetHints() = default;
    SurfacePaintCompatibilityResidentFacetHints(SurfacePaintCompatibilityResidentFacetHints&&) noexcept = default;
    SurfacePaintCompatibilityResidentFacetHints& operator=(SurfacePaintCompatibilityResidentFacetHints&&) noexcept = default;
    SurfacePaintCompatibilityResidentFacetHints(const SurfacePaintCompatibilityResidentFacetHints&) = delete;
    SurfacePaintCompatibilityResidentFacetHints& operator=(const SurfacePaintCompatibilityResidentFacetHints&) = delete;
    SurfacePaintCompatibilityResidentFacetHintStatus status = SurfacePaintCompatibilityResidentFacetHintStatus::InvalidInput;
    SurfacePaintCompatibilityResidentFacetHintRequest request;
    SurfacePaintHostVector<uint32_t> facets;
    uint64_t examined_entries = 0u, accounted_bytes = 0u, elapsed_us = 0u;
    bool completed = false;
};
const char* surface_paint_compatibility_resident_facet_hint_status_name(
    SurfacePaintCompatibilityResidentFacetHintStatus status) noexcept;

enum class SurfacePaintCompatibilityRootWarmOutcome : uint8_t {
    NotCalled, UniformNoRetention, ExactReused, Stored, ValueRejected, CapacityRejected,
    MemoryRejected, AllocationRejected, Cancelled, InvalidInput, InvalidSnapshot,
    ProofBudgetRejected, ProofMismatch, ProofRejected
};
struct SurfacePaintCompatibilityRootWarmReport {
    SurfacePaintCompatibilityRootWarmOutcome outcome = SurfacePaintCompatibilityRootWarmOutcome::NotCalled;
    uint64_t calls = 0u, uniform_calls = 0u, mixed_calls = 0u, current_nodes = 0u;
    uint64_t exact_reused_roots = 0u, exact_reused_nodes = 0u, stored_roots = 0u, stored_nodes = 0u;
    bool cancelled = false;
    uint32_t facet = UINT32_MAX;
};
const char* surface_paint_compatibility_root_warm_outcome_name(SurfacePaintCompatibilityRootWarmOutcome outcome) noexcept;

// Optional worker-owned cache of complete-facet proof fragments. Entries own a
// bounded, exact input copy, never a whole Store/Page owner. Every hit compares
// all logical node fields; neither caller hashes nor physical block identity
// can qualify changed input. All instances share a 32 MiB process ceiling,
// including entries leased by workers after eviction. Cache lifetime/clear does
// not change committed authority, and cancellation keeps completed fragments.
// Optional warming favors avoided node/edge/stitch work per charged byte;
// equally cheap scans cannot replace resident proofs. This retention hint
// never qualifies input or changes the deterministic conversion proof.
class SurfacePaintCompatibilityFragmentCache final {
public:
    explicit SurfacePaintCompatibilityFragmentCache(uint64_t maximum_bytes = 32ull << 20);
    ~SurfacePaintCompatibilityFragmentCache();
    SurfacePaintCompatibilityFragmentCache(const SurfacePaintCompatibilityFragmentCache&) = delete;
    SurfacePaintCompatibilityFragmentCache& operator=(const SurfacePaintCompatibilityFragmentCache&) = delete;
    SurfacePaintCompatibilityFragmentCacheStats stats() const noexcept;
    void clear() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    friend class SurfacePaintCompatibilityFragmentCacheAccess;
};

std::shared_ptr<SurfacePaintCompatibilityFragmentCache>
surface_paint_shared_compatibility_fragment_cache();

// Worker-only bounded scheduling observation. No payload leases, input nodes or
// model-sized directory are retained. Facets are unique/sorted, single-root,
// scope-filtered and hard-capped at4096. HostAllocator charges the small vector
// to the caller's scope; destroy it within that same worker allocation scope.
// Cancellation/failure returns no partial hints.
SurfacePaintCompatibilityResidentFacetHints surface_paint_collect_compatibility_resident_facet_hints(
    const SurfacePaintCompatibilityResidentFacetHintRequest& request,
    const SurfacePaintCompatibilityFragmentCache& cache,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr) noexcept;

// The Page caller verifies its current uniform metadata before calling this
// eviction-only helper. It accepts the default uniform state without changing
// snapshot grammar. It never stores output or qualifies a cache hit.
SurfacePaintCompatibilityFragmentCacheAuditReport surface_paint_refresh_compatibility_uniform_root_fragments(
    const SurfacePaintCompatibilityResidentFacetHintRequest& scope, uint32_t facet,
    SurfacePaintState current_state, SurfacePaintCompatibilityFragmentCache& cache,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr) noexcept;

// Eviction-only count observation from a valid current Page root's canonical
// digest, before expensive folding. Equal counts do not imply exact input or
// state; kind is deliberately unknown, including count=1. No array is read or
// constructed. Only unequal same-scope, single-facet count variants retire.
SurfacePaintCompatibilityFragmentCacheAuditReport surface_paint_refresh_compatibility_root_count_fragments(
    const SurfacePaintCompatibilityResidentFacetHintRequest& scope, uint32_t facet,
    uint64_t current_nodes, SurfacePaintCompatibilityFragmentCache& cache,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr) noexcept;

// Binary-search only retained facets in an already validated immutable value.
// Different snapshot/default/facet-count scopes are observed but never retired.
// No whole-model directory/input copy is created. Cancellation reports an
// incomplete pass and never classifies an unfinished comparison as stale.
SurfacePaintCompatibilityFragmentCacheAuditReport
surface_paint_audit_compatibility_fragment_cache(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt, uint32_t facet_count,
    SurfacePaintCompatibilityFragmentCache& cache, bool retire_mismatches = false,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr) noexcept;

// Constant-size scheduling hint, never a proof or admission decision. Small
// inputs use root fragments; larger inputs need substantial resident coverage
// and bounded exact samples before opting out of the established v5 batches.
bool surface_paint_compatibility_fragment_cache_worthwhile(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count,
    const SurfacePaintCompatibilityFragmentCache& cache) noexcept;
bool surface_paint_compatibility_fragment_cache_worthwhile(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt, uint32_t facet_count,
    const SurfacePaintCompatibilityFragmentCache& cache) noexcept;

inline constexpr uint32_t kSurfacePaintCompatibilityPlanVersion       = 4u;
// Version 5 retains selector output and a digest of bounded facet proofs,
// not the expanded node/edge/stitch arrays. Version 4 remains the reference.
inline constexpr uint32_t kSurfacePaintCompatibilityStreamPlanVersion = 5u;
// Process-local root fragments retain the same legacy selector grammar. Their
// ordered proof digest is independent of node-count changes in earlier roots.
inline constexpr uint32_t kSurfacePaintCompatibilityRootFragmentPlanVersion = 6u;
// Version 7 consumes sparse exact root fragments inside the fixed v5 source
// batches. Cold roots share one reference proof per batch, independent of the
// retained coverage. This version is process-only; selector grammar is unchanged.
inline constexpr uint32_t kSurfacePaintCompatibilityHybridPlanVersion = 7u;
inline constexpr uint32_t kSurfacePaintCompatibilityHashVersion       = 5u;
inline constexpr uint32_t kSurfacePaintCompatibilityAccountingVersion = 8u;
inline constexpr uint32_t kSurfacePaintCompatibilityTopologyVersion   = 1u;
inline constexpr uint32_t kSurfacePaintCompatibilityBarrierVersion    = 1u;
// Initial legacy -> canonical proof. The plan-hash slot binds the source
// annotation token, not a reverse-materialization plan. No topology receipt
// is implied; ordinary compatibility publishers continue to use version 1.
inline constexpr uint32_t kSurfacePaintExactImportBarrierVersion       = 2u;
inline constexpr uint32_t kSurfacePaintCompatibilityInvalidIndex      =
    std::numeric_limits<uint32_t>::max();
inline constexpr uint8_t kSurfacePaintCompatibilityInvalidEdge =
    std::numeric_limits<uint8_t>::max();

enum class SurfacePaintCompatibilityResult : uint8_t {
    Success = 0,
    InvalidInput,
    InvalidSnapshot,
    FacetOutOfRange,
    LegacyIndexOverflow,
    BudgetExceeded,
    NonConformingLeafPartition,
    InvalidTopology,
    NonConformingFacetSeam,
    UnsupportedFacetSeamRatio,
    PlanMismatch,
    PendingWork,
    UnpublishedSnapshot,
    HierarchyHashMismatch
};

const char* surface_paint_compatibility_result_name(
    SurfacePaintCompatibilityResult result);

// Hard admission limits for the temporary canonical plan. Counts describe
// logical output, not allocator capacity. max_accounted_bytes uses the stable
// versioned accounting model reported below and therefore never depends on sizeof,
// STL capacity, compiler padding, or a physical GPU page layout.
struct SurfacePaintCompatibilityBudget {
    uint64_t max_materialized_facets = std::numeric_limits<uint64_t>::max();
    uint64_t max_nodes                = std::numeric_limits<uint64_t>::max();
    uint64_t max_leaves               = std::numeric_limits<uint64_t>::max();
    uint64_t max_leaf_edges           = std::numeric_limits<uint64_t>::max();
    uint64_t max_stitch_pairs         = std::numeric_limits<uint64_t>::max();
    uint64_t max_selector_nibbles     = std::numeric_limits<uint64_t>::max();
    uint64_t max_accounted_bytes      = std::numeric_limits<uint64_t>::max();

    static SurfacePaintCompatibilityBudget unlimited();
};

struct SurfacePaintCompatibilityMemoryUsage {
    uint32_t accounting_version  = kSurfacePaintCompatibilityAccountingVersion;
    uint64_t materialized_facets = 0u;
    uint64_t nodes                = 0u;
    uint64_t leaves               = 0u;
    uint64_t leaf_edges           = 0u;
    uint64_t stitch_pairs         = 0u;
    uint64_t selector_nibbles     = 0u;
    uint64_t total_accounted_bytes = 0u;

    bool operator==(const SurfacePaintCompatibilityMemoryUsage& other) const;
    bool operator!=(const SurfacePaintCompatibilityMemoryUsage& other) const
    {
        return !(*this == other);
    }
};

// One materialized source-facet root. Only facets that require a legacy
// bitstream entry are present: explicit sparse roots are always present, while
// an implicit Unpainted root is omitted exactly as TriangleSelector::serialize
// omits an unsplit NONE facet. A non-Unpainted hierarchy default materializes
// every otherwise implicit facet under the caller's hard budget.
struct SurfacePaintCompatibilityFacet {
    uint32_t facet_id = 0u;
    uint32_t root_node_index = kSurfacePaintCompatibilityInvalidIndex;
    uint64_t first_selector_nibble = 0u;
    uint64_t selector_nibble_count = 0u;
    uint64_t leaf_count = 0u;
    uint16_t max_level = 0u;
    bool     implicit_default = false;

    bool operator==(const SurfacePaintCompatibilityFacet& other) const;
    bool operator!=(const SurfacePaintCompatibilityFacet& other) const
    {
        return !(*this == other);
    }
};

// Canonical logical node, sorted by SurfacePaintCellKey. parent/children index
// this same immutable vector and carry no pointer or allocation generation.
// Mixed nodes retain their selector split and special side. Uniform nodes
// carry a categorical selector_state_code and no children.
struct SurfacePaintCompatibilityNode {
    SurfacePaintCellKey key;
    SurfacePaintHierarchyNodeKind kind = SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
    uint32_t parent_node_index = kSurfacePaintCompatibilityInvalidIndex;
    std::array<uint32_t, kSurfacePaintChildCount> child_node_indices{{
        kSurfacePaintCompatibilityInvalidIndex,
        kSurfacePaintCompatibilityInvalidIndex,
        kSurfacePaintCompatibilityInvalidIndex,
        kSurfacePaintCompatibilityInvalidIndex}};
    uint8_t selector_child_index = kSurfacePaintInvalidChildIndex;
    uint8_t selector_split_sides = 0u;
    uint8_t selector_special_side = 0u;
    uint8_t selector_state_code = std::numeric_limits<uint8_t>::max();
    bool    implicit_default = false;

    bool operator==(const SurfacePaintCompatibilityNode& other) const;
    bool operator!=(const SurfacePaintCompatibilityNode& other) const
    {
        return !(*this == other);
    }
};

// Directed leaf endpoints at denominator 2^level, stored in the first two
// barycentric coordinates. The third is their complement to the denominator.
struct SurfacePaintCompatibilityLeafEdge {
    uint32_t leaf_node_index = kSurfacePaintCompatibilityInvalidIndex;
    std::array<uint32_t, 2> first{}, second{};
    uint16_t level = 0;
    uint8_t local_edge = kSurfacePaintCompatibilityInvalidEdge;
    uint8_t source_edge = kSurfacePaintCompatibilityInvalidEdge;

    bool operator==(const SurfacePaintCompatibilityLeafEdge& other) const;
    bool operator!=(const SurfacePaintCompatibilityLeafEdge& other) const
    {
        return !(*this == other);
    }
};

static_assert(kSurfacePaintMaxLevel < 32u, "Leaf-edge coordinates require a wider representation");
static_assert(sizeof(SurfacePaintCompatibilityLeafEdge) == 24u, "Update compatibility accounting for this layout");

// One deterministic internal T-junction obligation. The coarse edge is
// overlapped by the complete fine edge on the opposite side of the same exact
// barycentric line. Multiple records with the same coarse edge describe the
// fine partition that a TriangleSelector strict-output adapter must honor.
struct SurfacePaintCompatibilityStitchPair {
    uint32_t coarse_edge_index = kSurfacePaintCompatibilityInvalidIndex;
    uint32_t fine_edge_index = kSurfacePaintCompatibilityInvalidIndex;

    bool operator==(const SurfacePaintCompatibilityStitchPair& other) const;
    bool operator!=(const SurfacePaintCompatibilityStitchPair& other) const
    {
        return !(*this == other);
    }
};

// Frozen, CPU-owned source-mesh adjacency. Callers provide exactly one record
// for every (facet_id, source_edge) pair, including boundary records whose
// neighbor ids are invalid. reverse_interval describes endpoint identity, not
// triangle normals or a world transform: false maps t to t, true maps t to
// 1-t. Reciprocal records must agree. This makes mirrored winding and
// non-uniform transforms irrelevant to the logical seam identity.
struct SurfacePaintCompatibilityFacetAdjacency {
    uint32_t facet_id = kSurfacePaintCompatibilityInvalidIndex;
    uint8_t source_edge = kSurfacePaintCompatibilityInvalidEdge;
    uint32_t neighbor_facet_id = kSurfacePaintCompatibilityInvalidIndex;
    uint8_t neighbor_source_edge = kSurfacePaintCompatibilityInvalidEdge;
    bool reverse_interval = false;

    bool operator==(const SurfacePaintCompatibilityFacetAdjacency& other) const;
    bool operator!=(const SurfacePaintCompatibilityFacetAdjacency& other) const
    {
        return !(*this == other);
    }
};

struct SurfacePaintCompatibilityTopology {
    uint32_t topology_version = kSurfacePaintCompatibilityTopologyVersion;
    uint32_t facet_count = 0u;
    std::vector<SurfacePaintCompatibilityFacetAdjacency> facet_edges;
};

// Canonicalized, immutable-by-convention form of the frozen source topology.
// canonical is sorted by adjacency_less and validated for reciprocal
// agreement; hash is the versioned FNV-1a over that canonical vector. Building
// this once per mesh revision lets the hot commit path skip the O(facet_count
// * log facet_count) sort, the full-mesh reciprocity validation, and the
// full-mesh hash on every stroke commit.
struct SurfacePaintCanonicalCompatibilityTopology {
    uint32_t facet_count = 0u;
    uint64_t hash = 0u;
    std::vector<SurfacePaintCompatibilityFacetAdjacency> canonical;
};

// Canonical overlap on one shared source edge. first_* is always the
// lexicographically smaller (facet, source_edge), so input record order cannot
// affect the plan. Intervals are expressed at common_level in first-side
// orientation. Every record is an exact dyadic overlap obligation; arbitrary
// coarse/fine level differences are valid and may produce multiple records for
// one coarse interval. A TriangleSelector strict-output consumer triangulates
// the corresponding T-junctions.
struct SurfacePaintCompatibilityFacetSeam {
    uint32_t first_leaf_edge_index = kSurfacePaintCompatibilityInvalidIndex;
    uint32_t second_leaf_edge_index = kSurfacePaintCompatibilityInvalidIndex;
    uint32_t first_facet_id = kSurfacePaintCompatibilityInvalidIndex;
    uint32_t second_facet_id = kSurfacePaintCompatibilityInvalidIndex;
    uint8_t first_source_edge = kSurfacePaintCompatibilityInvalidEdge;
    uint8_t second_source_edge = kSurfacePaintCompatibilityInvalidEdge;
    uint16_t first_level = 0u;
    uint16_t second_level = 0u;
    uint16_t common_level = 0u;
    uint64_t interval_begin = 0u;
    uint64_t interval_end = 0u;
    bool reverse_interval = false;

    bool operator==(const SurfacePaintCompatibilityFacetSeam& other) const;
    bool operator!=(const SurfacePaintCompatibilityFacetSeam& other) const
    {
        return !(*this == other);
    }
};

// Immutable-by-convention output. selector_nibbles use TriangleSelector's
// existing little-endian nibble grammar, including reverse child traversal for
// split nodes. Keeping nibbles rather than vector<bool> gives persistence and
// tests an ordinary canonical byte sequence; a later adapter expands each low
// four bits and constructs TriangleSplittingData atomically on a private
// selector clone. No TriangleSelector object is owned by this value.
using SurfacePaintCompatibilityStateMask =
    std::array<uint32_t, (kSurfacePaintMaterialCount + 32u) / 32u>;

struct SurfacePaintCompatibilityMaterializationPlan {
    uint32_t plan_version = kSurfacePaintCompatibilityPlanVersion;
    uint32_t child_permutation_version =
        kSurfacePaintTriangleSelectorPermutationVersion;
    uint32_t facet_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint64_t source_hierarchy_hash = 0u;
    uint64_t source_topology_hash = 0u;
    uint64_t streamed_proof_hash = 0u; // v5/v6/v7; v4 hash format is unchanged
    std::vector<SurfacePaintCompatibilityFacet> facets;
    std::vector<SurfacePaintCompatibilityNode> nodes;
    std::vector<uint32_t> leaf_node_indices;
    std::vector<SurfacePaintCompatibilityLeafEdge> leaf_edges;
    std::vector<SurfacePaintCompatibilityStitchPair> internal_stitches;
    std::vector<SurfacePaintCompatibilityFacetSeam> facet_seams;
    std::vector<uint8_t> selector_nibbles;
    SurfacePaintCompatibilityStateMask used_state_mask{};
    SurfacePaintCompatibilityMemoryUsage memory_usage;
    uint64_t plan_hash = 0u;

    bool operator==(const SurfacePaintCompatibilityMaterializationPlan& other) const;
    bool operator!=(const SurfacePaintCompatibilityMaterializationPlan& other) const
    {
        return !(*this == other);
    }
};

struct SurfacePaintCompatibilityBuildReport {
    SurfacePaintCompatibilityResult result = SurfacePaintCompatibilityResult::InvalidInput;
    uint64_t source_node_count = 0u;
    // Attempted nodes hashed into the private fused encoder identity. Failed
    // roots may report work here but never commit the caller's prefix.
    uint64_t encoded_identity_nodes = 0u;
    uint64_t implicit_default_root_count = 0u;
    uint64_t node_seed_staging_bytes = 0u;
    uint64_t leaf_edge_payload_bytes = 0u;
    uint64_t peak_scratch_bytes = 0u;
    uint64_t streamed_batches = 0u;
    bool streamed_snapshot_receipt_reused = false;
    // Execution diagnostics only; never enter the canonical plan/hash. The
    // aggregate workspace reservation includes all concurrent expanded proofs.
    uint32_t streamed_parallel_width = 0u;
    uint64_t streamed_parallel_batches = 0u;
    uint64_t streamed_serial_retry_batches = 0u;
    uint64_t streamed_snapshot_validation_reused_batches = 0u;
    uint64_t streamed_linear_link_batches = 0u;
    uint64_t streamed_cache_reused_batches = 0u;
    uint64_t streamed_cache_reused_nodes = 0u;
    uint64_t streamed_cache_retained_bytes = 0u;
    SurfacePaintCompatibilityFragmentCacheAuditReport cache_audit;
    SurfacePaintCompatibilityRootWarmReport root_warm;
    uint64_t streamed_cold_batches = 0u;
    uint64_t streamed_cold_nodes = 0u;
    uint64_t node_link_resolve_us = 0u;
    uint64_t streamed_preflight_us = 0u;
    uint64_t peak_concurrent_workspace_budget_bytes = 0u;
    uint64_t retained_output_bytes = 0u;
    uint64_t peak_batch_bytes = 0u;
    uint64_t largest_batch_nodes = 0u;
    bool streamed_workspace_exceeded = false;
    SurfacePaintCompatibilityMemoryUsage required;
    SurfacePaintCellKey first_failed_key;
    uint64_t first_failed_edge_index = std::numeric_limits<uint64_t>::max();
    uint64_t expected_plan_hash = 0u;
    uint64_t actual_plan_hash = 0u;
};

// Process-only final-output proof. Encoded roots own legacy selector bits (two
// low-first nibbles per byte), never an input snapshot or expanded proof. Only
// the checked producer can construct them. Page owners must separately prove
// that each immutable root is the current input; hashes alone cannot do that.
inline constexpr uint32_t kSurfacePaintCompatibilityEncodedProofVersion = 9u;
// Domain of the existing persisted TriangleSplittingData annotation token.
// This is separate from the process-only encoded proof version.
inline constexpr uint32_t kSurfacePaintCompatibilityAnnotationTokenVersion = 1u;
class SurfacePaintCompatibilityEncodedRoot;
class SurfacePaintCompatibilityEncodedReceipt;
class SurfacePaintCompatibilityEncodedAssembler;
class SurfacePaintCompatibilityEncodedAccess;
class SurfacePaintSparseStructuralIdentityBuilder;

// Non-owning, synchronous input for an already ordered physical root projection.
// Kind stores residency in bits 0..2 and subdivision in bits 3..5.
// Values retain the Page projection's integer kind/state lanes until checked;
// an unknown kind or a state wider than the CPU domain must not be narrowed.
// The encoder retains no pointer and performs the same complete grammar proof
// as the Snapshot entry point. This is a logical root, not a compact GPU recipe.
struct SurfacePaintCompatibilityRootNode {
    uint16_t level = 0u;
    uint64_t child_path = 0u;
    uint32_t kind = 0u;
    uint32_t state = UINT32_MAX;
};
struct SurfacePaintCompatibilityRootNodeView {
    const SurfacePaintCompatibilityRootNode* nodes = nullptr;
    size_t count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint32_t snapshot_version = kSurfacePaintHierarchySnapshotVersion;
};

// Bounded CPU-domain projection. Producers validate wide physical values before
// narrowing; the encoder still proves the full grammar, ordering and identity.
struct SurfacePaintCompatibilityCompactRootNode {
    uint32_t child_path = 0u;
    uint16_t level = 0u;
    uint8_t kind = 0u;
    uint8_t state = UINT8_MAX;
};
static_assert(sizeof(SurfacePaintCompatibilityCompactRootNode) == 8u && kSurfacePaintMaxLevel <= 16u,
    "compact root paths must cover the complete CPU hierarchy domain");
struct SurfacePaintCompatibilityCompactRootNodeView {
    const SurfacePaintCompatibilityCompactRootNode* nodes = nullptr;
    size_t count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint32_t snapshot_version = kSurfacePaintHierarchySnapshotVersion;
};

// One process-wide 512 MiB ceiling, including cached roots, in-flight flat
// output, publication copies and retired owners. Root-cache retention applies
// its additional 256 MiB sublimit without charging these same bytes twice.
class SurfacePaintCompatibilityEncodedMemoryLease final {
public:
    ~SurfacePaintCompatibilityEncodedMemoryLease();
    static std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> try_acquire(uint64_t bytes) noexcept;
    bool try_resize(uint64_t bytes) noexcept;
    uint64_t bytes() const noexcept;
    static uint64_t process_charged_bytes() noexcept;
    static uint64_t process_limit_bytes() noexcept;
private:
    struct Impl;
    SurfacePaintCompatibilityEncodedMemoryLease();
    std::unique_ptr<Impl> m_impl;
};

class SurfacePaintCompatibilityEncodedRoot final {
public:
    ~SurfacePaintCompatibilityEncodedRoot();
    uint32_t facet_id() const noexcept;
    uint32_t facet_count() const noexcept;
    SurfacePaintState default_state() const noexcept;
    uint64_t source_node_count() const noexcept;
    uint64_t selector_nibble_count() const noexcept;
    uint64_t source_hierarchy_hash() const noexcept;
    uint64_t proof_hash() const noexcept;
    uint64_t capacity_bytes() const noexcept;
    bool implicit_default() const noexcept;
    const std::vector<uint8_t>& packed_bytes() const noexcept;
    const SurfacePaintCompatibilityStateMask& state_mask() const noexcept;
    const SurfacePaintCompatibilityMemoryUsage& memory_usage() const noexcept;
private:
    struct Impl;
    explicit SurfacePaintCompatibilityEncodedRoot(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
    friend class SurfacePaintCompatibilityEncodedAccess;
    friend class SurfacePaintCompatibilityEncodedAssembler;
};

class SurfacePaintCompatibilityEncodedReceipt final {
public:
    ~SurfacePaintCompatibilityEncodedReceipt();
    bool valid() const noexcept;
    uint32_t facet_count() const noexcept;
    SurfacePaintState default_state() const noexcept;
    uint64_t source_node_count() const noexcept;
    uint64_t selector_nibble_count() const noexcept;
    uint64_t proof_hash() const noexcept;
    uint64_t output_hash() const noexcept;
    // Computed from the same sealed output as output_hash(), in one read pass.
    uint64_t annotation_token() const noexcept;
    uint64_t capacity_bytes() const noexcept;
    const TriangleSelector::TriangleSplittingData& data() const noexcept;
    const SurfacePaintCompatibilityMemoryUsage& memory_usage() const noexcept;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedMemoryLease> allocation_lease() const noexcept;
    // Consume only after the worker has sealed its private publication receipt.
    // The transferred backing stays globally charged until the receipt dies;
    // keep the consumed receipt as the candidate's allocation lease.
    void take_data(TriangleSelector::TriangleSplittingData& out) noexcept;
private:
    struct Impl;
    explicit SurfacePaintCompatibilityEncodedReceipt(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
    friend class SurfacePaintCompatibilityEncodedAccess;
    friend class SurfacePaintCompatibilityEncodedAssembler;
};

// Single-worker streaming writer. Every facet, including implicit defaults,
// must be supplied exactly once in increasing order. No root-sized directory
// or whole-model input mirror is retained. Uniform roots allocate no artifact.
// max_capacity_bytes includes actual vector capacities and growth overlap.
// Persistent backing is charged to the global ledger outside caller TLS;
// root proof/decode scratch remains in the caller's private worker scope.
class SurfacePaintCompatibilityEncodedAssembler final {
public:
    ~SurfacePaintCompatibilityEncodedAssembler();
    static SurfacePaintCompatibilityResult begin(
        uint32_t facet_count, SurfacePaintState default_state,
        const SurfacePaintCompatibilityBudget& budget, uint64_t max_capacity_bytes,
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler>& out,
        SurfacePaintCompatibilityBuildReport& report,
        const std::atomic<bool>* cancel = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr);
    SurfacePaintCompatibilityResult append_uniform(uint32_t facet, SurfacePaintState state,
        SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr);
    SurfacePaintCompatibilityResult append_encoded(const SurfacePaintCompatibilityEncodedRoot& root,
        SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr);
    SurfacePaintCompatibilityResult finish(std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt>& out,
        SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr);
private:
    struct Impl;
    explicit SurfacePaintCompatibilityEncodedAssembler(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};

// Empty input means this facet's implicit default. Nonempty input must contain
// exactly one complete canonical root. Version 8 proves exact canonical tree
// grammar, child identity, noncollapsibility and complete recursive coverage;
// complete four-child dyadic subdivision proves the partition inductively.
// The independent reference builder remains the diagnostic output oracle.
// All failures/cancellation preserve the caller's previous output.
SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget,
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);
// The optional begun legacy identity builder is advanced using a private
// copy during validation. It and out are replaced only after the whole root
// succeeds. The fused scan emits the exact existing identity and hash domains.
SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintCompatibilityRootNodeView& root, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget,
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report,
    SurfacePaintSparseStructuralIdentityBuilder* identity = nullptr,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);
SurfacePaintCompatibilityResult surface_paint_encode_compatibility_root(
    const SurfacePaintCompatibilityCompactRootNodeView& root, uint32_t facet_count, uint32_t facet,
    const SurfacePaintCompatibilityBudget& budget,
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& out,
    SurfacePaintCompatibilityBuildReport& report,
    SurfacePaintSparseStructuralIdentityBuilder* identity = nullptr,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);
SurfacePaintCompatibilityResult surface_paint_decode_compatibility_encoded_root(
    const SurfacePaintCompatibilityEncodedRoot& root, SurfacePaintHierarchySnapshot& out,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);
// Appends this sealed root to an already begun legacy identity builder in the
// original (facet, level, numeric child_path) order. Uses only a compact subtree
// index and two bounded frontiers, never a decoded Snapshot or node sort. Both
// the packed seal and canonical source hash are checked. The builder is replaced
// only after the entire root succeeds; cancellation/failure leaves it unchanged.
// Scratch is host-accounted in the caller's scope and is at most 12 bytes/node
// plus three allocator headers. This proves identity, not current Page ownership.
SurfacePaintCompatibilityResult surface_paint_append_compatibility_encoded_root_identity(
    const SurfacePaintCompatibilityEncodedRoot& root,
    SurfacePaintSparseStructuralIdentityBuilder& builder,
    SurfacePaintCompatibilityBuildReport& report, const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);
// Independent reference rebuild, intended for tests/diagnostics, not publication.
SurfacePaintCompatibilityResult surface_paint_validate_compatibility_encoded_receipt(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityEncodedReceipt& receipt,
    SurfacePaintCompatibilityBuildReport& report);

// Builds into a private candidate and replaces out_plan only on Success.
// facet_count binds logical facet ids to one mesh revision and is also part of
// the plan hash. Internal leaf coverage is proved exactly; an unmatched or
// multiply covered interior dyadic edge is rejected before publication.
SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t                              facet_count,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report);

// Topology-aware overload used by sparse authority. The topology is copied
// only into canonical hashes and seam obligations; the plan never stores a
// mesh pointer. Failure, including an invalid reciprocal edge or unsupported
// local LOD ratio, leaves out_plan unchanged.
SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report);

// Canonical-topology overload used by the sparse authority hot path. The
// caller is expected to have built the canonical value once per mesh revision
// through surface_paint_build_canonical_compatibility_topology(); this entry
// skips the sort/validation/hash passes that the raw-topology overload performs
// on every call. The seam evaluation still iterates only the materialized
// facets' adjacencies, so the plan cost stays proportional to the touched
// hierarchy rather than the full source mesh.
SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report);

// Bounded production adapter for an Unpainted-default snapshot. Each complete
// source facet is proved by the reference builder, then its expanded plan is
// released. Full root-edge partitions plus reciprocal canonical topology prove
// cross-facet coverage at arbitrary dyadic ratios without retaining seam pairs.
// Logical count/index limits remain binding; byte admission covers retained
// selector output, its two publication copies and the largest batch workspace.
// Up to four independent batches share ONE bounded workspace reservation;
// constrained budgets and oversized roots fall back to the original serial
// builder. Execution width cannot change partitions, output or the plan hash.
// Cancel returns PendingWork; failure leaves out_plan untouched. Inherited
// input must first be composed to an Unpainted-default snapshot.
// A non-null cache selects v7 hybrid proofs: source batch boundaries stay fixed,
// exact hot roots are reused and all cold roots in a batch share one builder.
SurfacePaintCompatibilityResult surface_paint_build_streamed_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel = nullptr,
    uint32_t max_parallel_batches = 4u,
    SurfacePaintCompatibilityFragmentCache* cache = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);

// Proves and retains one complete canonical source root without projecting the
// whole model. Uniform roots use direct validated encoding and need no cache.
// Only a finished proof enters retention; cancellation preserves older entries.
// budget limits this root's transient proof; the caller separately reserves
// headroom for the process-bounded persistent cache in the shared host ledger.
SurfacePaintCompatibilityResult surface_paint_warm_compatibility_root_cache(
    const SurfacePaintHierarchySnapshot& root_snapshot,
    uint32_t facet_count,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityFragmentCache& cache,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr,
    bool allow_eviction = false);

// A receipt owns the exact already-validated immutable snapshot and its hash.
// Reuses that proof for preflight and complete-facet batch structure; every
// batch still runs exact node-link, geometry/grammar/coverage checks. No
// caller-supplied hash or unchecked "trusted" flag qualifies an arbitrary
// snapshot for this path.
SurfacePaintCompatibilityResult surface_paint_build_streamed_compatibility_materialization(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel = nullptr,
    uint32_t max_parallel_batches = 4u,
    SurfacePaintCompatibilityFragmentCache* cache = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr);

// Rebuilds the expected canonical plan with unlimited logical budget and
// compares every field. This CPU reference validator is intentionally more
// expensive than hash comparison and is intended for save/slice admission,
// fault injection, and tests rather than the pointer hot path.
SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t                              facet_count,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report);

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report);

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report);

// Canonicalizes one frozen topology once per mesh revision. Returns Success and
// fills out_canonical only when the topology is valid and reciprocal; any
// failure leaves out_canonical untouched.
SurfacePaintCompatibilityResult surface_paint_build_canonical_compatibility_topology(
    const SurfacePaintCompatibilityTopology& topology,
    SurfacePaintCanonicalCompatibilityTopology& out_canonical,
    SurfacePaintCompatibilityBuildReport& out_report);

// Converts a fully validated plan into the existing persistence value without
// constructing or mutating a TriangleSelector. The function expands each
// canonical nibble in least-significant-bit order, preserves reverse-child
// traversal already frozen by the plan, and replaces out_data only after the
// snapshot/plan pair passes the full reference validator. Publishing this value
// into FacetsAnnotation remains an owner-thread transaction outside this pure
// module.
SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t                              facet_count,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report);

SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report);

// Hot-path variant for callers that already validated the plan (hash + build
// success) and only need the persistence value. Skips the full reference-plan
// rebuild that validate/materialize normally perform.
SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data_verified(
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report);

// Versioned FNV-1a over the complete canonical plan except plan_hash itself.
// It is stable across CPU containers and GPU allocation order, and is an
// integrity identity rather than a cryptographic authentication primitive.
uint64_t surface_paint_compatibility_plan_hash(
    const SurfacePaintCompatibilityMaterializationPlan& plan);

// Save and slice must both obtain a token from the same current committed Store
// snapshot. The caller copies Store volume/revision/hash fields into request and
// must explicitly report whether a stroke/working transaction remains pending.
// This module cannot flush GL by itself and therefore rejects rather than waits.
struct SurfacePaintCompatibilityBarrierRequest {
    uint64_t volume_id = std::numeric_limits<uint64_t>::max();
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    uint64_t commit_revision = 0u;
    uint64_t store_logical_hash = 0u;
    uint64_t expected_hierarchy_hash = 0u;
    bool committed_snapshot_published = false;
    bool has_pending_work = true;
};

struct SurfacePaintCompatibilityBarrierToken {
    uint32_t barrier_version = kSurfacePaintCompatibilityBarrierVersion;
    uint64_t volume_id = std::numeric_limits<uint64_t>::max();
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    uint64_t commit_revision = 0u;
    uint64_t store_logical_hash = 0u;
    uint64_t hierarchy_hash = 0u;
    uint64_t materialization_plan_hash = 0u;
    uint32_t facet_count = 0u;
    uint64_t selector_bit_count = 0u;
    uint64_t input_hash = 0u;

    bool operator==(const SurfacePaintCompatibilityBarrierToken& other) const;
    bool operator!=(const SurfacePaintCompatibilityBarrierToken& other) const
    {
        return !(*this == other);
    }
};

// Produces a consumer-independent token: save and slice receive identical
// input_hash values for the same committed snapshot and plan. Failure leaves
// out_token unchanged. The function validates the embedded plan hash but does
// not replace the full canonical validator above when untrusted data is used.
SurfacePaintCompatibilityResult surface_paint_make_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBarrierToken& out_token);

// Fast-path variant for callers that already recomputed and compared
// plan.plan_hash on the hot path; skips the second full plan-hash pass.
SurfacePaintCompatibilityResult surface_paint_make_compatibility_barrier_token_verified(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    uint64_t verified_plan_hash,
    SurfacePaintCompatibilityBarrierToken& out_token);

// The private Page producer separately binds its exact streamed Store identity
// to this complete output receipt. This function proves output coverage and
// binds that supplied authority identity; it does not validate a raw Page hash.
SurfacePaintCompatibilityResult surface_paint_make_encoded_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityEncodedReceipt& receipt,
    uint64_t verified_topology_hash,
    SurfacePaintCompatibilityBarrierToken& out_token);

// Rebinds a persisted Published compatibility receipt to a new process-local
// volume/revision. The persisted proof contributes only immutable logical
// fields (hierarchy hash, plan hash, facet count and selector bit count); all
// authority/revision fields come from request and input_hash is recomputed.
// This avoids rebuilding the potentially very large derived plan on reload
// while still failing closed on any structural/annotation proof mismatch.
// Version 2 exact-import evidence keeps its annotation-token binding and
// version when rebased to an equivalent retained history cursor; it never
// becomes a version 1 topology/materialization receipt.
SurfacePaintCompatibilityResult
surface_paint_rebase_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityBarrierToken& persisted_proof,
    uint32_t expected_facet_count,
    SurfacePaintCompatibilityBarrierToken& out_token);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintCompatibilityMaterialization_hpp_
