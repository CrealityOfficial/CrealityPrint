#ifndef slic3r_GUI_CanonicalPageReceipt_hpp_
#define slic3r_GUI_CanonicalPageReceipt_hpp_

#include "../Archive/WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <limits>
#include <functional>

namespace Slic3r::GUI {

struct GpuPaintPageCompatibilityArtifactReport;

struct GpuPaintPageCompatibilityArtifactOptions {
    uint64_t scratch_limit_bytes = 24ull << 20u;
    uint64_t max_output_capacity_bytes = 512ull << 20u;
    // Optional stricter caller cap; the producer derives its default node
    // capacity from scratch_limit_bytes instead of imposing a second fixed cap.
    size_t max_root_scratch_nodes = std::numeric_limits<size_t>::max();
    // Preferred window, reduced to leave the largest single-root workspace
    // inside scratch_limit_bytes. This does not enlarge the producer quota.
    uint32_t reader_cache_blocks = 64u;
    uint64_t progress_interval_us = 1000000u;
    std::function<void(const GpuPaintPageCompatibilityArtifactReport&)> progress;
    // A pressure retry may consume surviving exact artifacts without
    // immediately refilling the optional cache it just reclaimed.
    bool retain_artifacts = true;
    // Optional workers first convert uncached, expensive explicit roots. This
    // affects scheduling only; final output/identity retain ascending facets.
    bool prioritize_unconverted_roots = false;
};

struct GpuPaintPageCompatibilityArtifactReport {
    uint64_t visited_facets = 0u, projected_roots = 0u, projected_nodes = 0u;
    uint64_t compact_projected_roots = 0u, largest_projected_root_nodes = 0u;
    uint64_t root_scratch_node_limit = 0u;
    uint64_t artifact_reused_roots = 0u, artifact_reused_nodes = 0u;
    uint64_t artifact_stored_roots = 0u, artifact_rejected_roots = 0u;
    uint64_t artifact_process_bytes = 0u, output_capacity_bytes = 0u;
    uint64_t identity_nodes = 0u, elapsed_us = 0u, scratch_peak_bytes = 0u;
    // Exact-value progress, never a prefix borrowed from another revision.
    uint64_t identity_prefix_reused_nodes = 0u, identity_prefix_reused_facets = 0u;
    uint64_t identity_checkpoint_nodes = 0u, identity_checkpoint_facets = 0u;
    uint64_t root_count_us = 0u, page_projection_us = 0u, root_encoding_us = 0u;
    uint64_t identity_hash_us = 0u, artifact_decode_us = 0u;
    // Sealed packed-root canonical identity traversal, without Snapshot decode.
    uint64_t artifact_identity_us = 0u, artifact_identity_roots = 0u, artifact_identity_nodes = 0u;
    uint64_t artifact_identity_scratch_peak_bytes = 0u;
    uint64_t output_append_us = 0u, output_finish_us = 0u;
    uint64_t artifact_lookup_us = 0u, artifact_admission_us = 0u;
    uint64_t artifact_prune_us = 0u;
    uint64_t priority_scanned_roots = 0u, priority_cache_hits = 0u, priority_cache_misses = 0u;
    uint64_t priority_projected_roots = 0u, priority_projected_nodes = 0u;
    uint64_t priority_cache_admitted = 0u, priority_cache_rejected = 0u;
    uint64_t priority_decode_skipped_nodes = 0u, priority_elapsed_us = 0u;
    bool priority_complete = false, priority_rejection_yield = false;
    // Gauges and source-cache lifetime counters, including leased retirement.
    uint64_t artifact_cache_entry_count = 0u;
    uint64_t artifact_cache_retained_nodes = 0u;
    uint64_t artifact_cache_retained_bytes = 0u;
    uint64_t artifact_cache_payload_bytes = 0u;
    uint64_t artifact_cache_metadata_bytes = 0u;
    uint64_t artifact_cache_hits_total = 0u;
    uint64_t artifact_cache_missing_roots_total = 0u;
    uint64_t artifact_cache_proof_mismatch_roots_total = 0u;
    uint64_t artifact_cache_capacity_rejected_total = 0u;
    uint64_t artifact_cache_entry_limit_rejected_total = 0u;
    uint64_t artifact_cache_oversized_rejected_total = 0u;
    uint64_t artifact_cache_dependency_rejected_total = 0u;
    uint64_t artifact_cache_pool_rejected_total = 0u;
    uint64_t artifact_cache_allocation_rejected_total = 0u;
    uint64_t artifact_cache_value_rejected_total = 0u;
    uint64_t artifact_cache_evicted_roots_total = 0u;
    uint64_t artifact_cache_evicted_nodes_total = 0u;
    uint64_t artifact_cache_pruned_roots_total = 0u;
    uint64_t artifact_cache_pruned_nodes_total = 0u;
    uint64_t artifact_cache_candidate_examined_total = 0u;
    uint64_t artifact_cache_leased_candidate_skipped_total = 0u;
    uint64_t reader_cold_read_bytes = 0u, reader_cache_peak_bytes = 0u;
    uint64_t reader_cold_read_us = 0u, reader_cold_unique_blocks = 0u, reader_cold_reload_blocks = 0u;
    uint64_t reader_cold_unique_read_bytes = 0u, reader_cold_reload_read_bytes = 0u;
    uint64_t reader_cache_misses = 0u, reader_cache_evictions = 0u;
    uint64_t reader_root_reserve_bytes = 0u;
    uint32_t reader_cache_selected_blocks = 0u, reader_cache_allocated_blocks = 0u;
    bool reader_cold_diagnostics_complete = false;
    uint64_t scope_rejected_bytes = 0u;
    uint32_t facet = UINT32_MAX;
    bool identity_reused = false, scope_valid = true, complete = false;
    const char* stage = "begin";
    uint32_t page_failure = 0u;
    SurfacePaintCompatibilityResult encoding_result = SurfacePaintCompatibilityResult::InvalidInput;
    SurfacePaintCompatibilityBuildReport encoding;
};

inline constexpr uint32_t kGpuPaintCanonicalPageReceiptVersion = 2u;
inline constexpr uint32_t kGpuPaintCanonicalRootDigestTreeVersion = 2u;
inline constexpr uint32_t kGpuPaintCanonicalRootDigestTreeChunkRoots = 4096u;

enum class GpuPaintCanonicalPageReceiptProvenance : uint8_t {
    Empty = 0,
    // Projection of an already validated CPU Store value. This is the first
    // migration rung: it proves the immutable page owner used by display and
    // next-stroke residency, but is not itself a pre-publication authority.
    CanonicalStoreProjection,
    // Immutable terminal working archive compared against the independently
    // published canonical Store. Qualified height, brush and region operations
    // may retain authority after the complete semantic proof succeeds.
    TerminalWorkingShadow,
    // Independently sealed terminal page value. Its target identity is derived
    // directly from canonical baseline roots plus folded terminal archive roots,
    // before a CPU Store projection exists. A retained Store receipt, when the
    // lineage has one, is the immutable baseline proof rather than a target CPU
    // hierarchy; an implicit-default Page origin needs no Store receipt.
    TerminalWorkingCandidate,
    // Whole-annotation reset, qualified without replaying discarded nodes.
    UniformReset
};

// Frozen operation qualification carried by the receipt itself.  Callers do
// not get to set authority_eligible directly: Stage 3 derives it from this
// operation plus the complete terminal/store semantic proof below.
enum class GpuPaintCanonicalPageAuthorityOperation : uint8_t {
    ShadowOnly = 0,
    HeightRange,
    Brush,
    RegionCells,
    ClearAll
};

constexpr bool gpu_paint_canonical_page_authority_operation_enabled(
    GpuPaintCanonicalPageAuthorityOperation operation) noexcept
{
    return operation == GpuPaintCanonicalPageAuthorityOperation::HeightRange ||
        operation == GpuPaintCanonicalPageAuthorityOperation::Brush ||
        operation == GpuPaintCanonicalPageAuthorityOperation::RegionCells ||
        operation == GpuPaintCanonicalPageAuthorityOperation::ClearAll;
}

constexpr const char* gpu_paint_canonical_page_authority_operation_name(
    GpuPaintCanonicalPageAuthorityOperation operation) noexcept
{
    return operation == GpuPaintCanonicalPageAuthorityOperation::HeightRange ?
        "height_range" :
        (operation == GpuPaintCanonicalPageAuthorityOperation::Brush ?
            "brush" :
            (operation == GpuPaintCanonicalPageAuthorityOperation::RegionCells ?
                "region_cells" :
                (operation == GpuPaintCanonicalPageAuthorityOperation::ClearAll ?
                    "clear_all" : "shadow_only")));
}

// A terminal Page candidate may be a valid semantic no-op relative to the
// exact Page value frozen at pointer-down. Keep that outcome distinct from a
// malformed candidate: no-op finalization releases the speculative working
// owner without publishing a revision or an undo entry.
enum class GpuPaintTerminalPageCandidateStatus : uint8_t {
    Rejected = 0,
    Prepared,
    NoChange
};

// Diagnostic-only consumer outcome. None of these fields grants publication
// authority, and a failed materialization never replaces the caller's Store.
enum class GpuPaintPageMaterializationFailure : uint8_t {
    None, InvalidReceipt, Cancelled, DepthLimit, RootScratchLimit,
    InvalidNode, ArchiveRead, PageGeneration, PageFormat, RootDigest,
    SemanticBuild, SemanticIdentity, NodeBudget, InvalidSnapshot,
    CompatibilityIdentity, StoreBuild, HostMemory, Allocation, Exception
};

inline const char* gpu_paint_page_materialization_failure_name(
    GpuPaintPageMaterializationFailure failure) noexcept
{
    using F = GpuPaintPageMaterializationFailure;
    switch (failure) {
    case F::None: return "none";
    case F::InvalidReceipt: return "invalid_receipt";
    case F::Cancelled: return "cancelled";
    case F::DepthLimit: return "depth_limit";
    case F::RootScratchLimit: return "root_scratch_limit";
    case F::InvalidNode: return "invalid_node";
    case F::ArchiveRead: return "archive_read";
    case F::PageGeneration: return "page_generation";
    case F::PageFormat: return "page_format";
    case F::RootDigest: return "root_digest";
    case F::SemanticBuild: return "semantic_build";
    case F::SemanticIdentity: return "semantic_identity";
    case F::NodeBudget: return "node_budget";
    case F::InvalidSnapshot: return "invalid_snapshot";
    case F::CompatibilityIdentity: return "compatibility_identity";
    case F::StoreBuild: return "store_build";
    case F::HostMemory: return "host_memory";
    case F::Allocation: return "allocation";
    case F::Exception: return "exception";
    }
    return "unknown";
}

struct GpuPaintPageMaterializationReport {
    GpuPaintPageMaterializationFailure failure = GpuPaintPageMaterializationFailure::None;
    GpuPaintPageMaterializationFailure detail = GpuPaintPageMaterializationFailure::None;
    const char* stage = "receipt"; // Static literals; diagnostic path never allocates.
    uint32_t facet = UINT32_MAX, page = UINT32_MAX;
    uint64_t completed_nodes = 0u, host_rejections = 0u;
    uint64_t root_projection_us = 0u, snapshot_validation_us = 0u, store_build_us = 0u;
    uint64_t projection_preflight_us = 0u, projection_wait_us = 0u;
    uint64_t reader_cache_limit_bytes = 0u, reader_cache_peak_bytes = 0u;
    uint64_t reader_materialized_pages = 0u, reader_encoded_blocks = 0u, reader_encode_us = 0u;
    uint64_t reader_cold_blocks = 0u, reader_cold_read_bytes = 0u, reader_cold_read_us = 0u;
    uint64_t reader_cold_cached_pages = 0u;
    uint64_t reader_cold_unique_blocks = 0u, reader_cold_reload_blocks = 0u;
    uint64_t reader_cold_unique_read_bytes = 0u, reader_cold_reload_read_bytes = 0u;
    uint64_t reader_cold_read_diagnostic_bytes = 0u;
    uint32_t reader_cache_selected_blocks = 0u, reader_cache_allocated_blocks = 0u;
    uint32_t reader_cache_admission_fallbacks = 0u;
    uint64_t reader_cache_misses = 0u, reader_cache_evictions = 0u, reader_failed_blocks = 0u;
    uint64_t reader_memory_denied_blocks = 0u, reader_allocation_failed_blocks = 0u;
    uint64_t root_cache_reused_roots = 0u, root_cache_reused_nodes = 0u;
    uint64_t root_cache_stored_roots = 0u, root_cache_retained_bytes = 0u;
    uint64_t root_cache_global_retained_bytes = 0u;
    uint64_t root_fragment_cursor = 0u, root_fragment_total = 0u;
    uint64_t root_fragment_visited = 0u, root_fragment_skipped = 0u;
    uint64_t root_fragment_attempted = 0u, root_fragment_projected = 0u;
    uint64_t root_fragment_worker_slices = 0u, root_fragment_progress_publications = 0u;
    uint64_t root_fragment_checkpoint_total = 0u, root_fragment_canonical_total = 0u;
    uint64_t root_fragment_checkpoint_next_index = 0u, root_fragment_canonical_next_index = 0u;
    uint64_t root_fragment_checkpoint_visited = 0u, root_fragment_canonical_visited = 0u;
    // Resident scheduling is separate from the manifest cursor/rotation hints.
    uint64_t root_fragment_resident_total = 0u, root_fragment_resident_cursor = 0u;
    uint64_t root_fragment_resident_visited = 0u;
    uint64_t root_fragment_resident_metadata_cursor = 0u, root_fragment_resident_metadata_visited = 0u;
    uint64_t root_fragment_resident_metadata_uniform = 0u, root_fragment_resident_metadata_mixed = 0u;
    uint64_t root_fragment_resident_metadata_calls = 0u, root_fragment_resident_metadata_succeeded = 0u;
    uint64_t root_fragment_resident_projected = 0u;
    uint64_t root_fragment_resident_consumer_calls = 0u, root_fragment_resident_consumer_succeeded = 0u;
    uint64_t root_fragment_consumer_calls = 0u, root_fragment_consumer_succeeded = 0u;
    uint64_t root_fragment_current_node_count = 0u;
    uint32_t root_fragment_current_kind = 0u, root_fragment_current_state = UINT32_MAX;
    bool root_fragment_current_resident_phase = false;
    uint64_t root_fragment_uniform_skipped = 0u, root_fragment_duplicate_skipped = 0u;
    uint64_t root_fragment_root_scratch_skipped = 0u, root_fragment_host_memory_skipped = 0u;
    uint64_t root_fragment_allocation_skipped = 0u, root_fragment_consumer_skipped = 0u;
    GpuPaintPageMaterializationFailure root_fragment_last_skipped_failure = GpuPaintPageMaterializationFailure::None;
    uint32_t root_fragment_last_skipped_facet = UINT32_MAX, root_fragment_last_skipped_page = UINT32_MAX;
    bool reader_cold_read_diagnostics_complete = false;
    bool private_reader_used = false;
    bool semantic_verified = false;
    bool canonical_projection_fused = false, projection_cache_reused = false;
};

// Worker-only scheduling hints. They hold no Page owner and grant no proof;
// changed manifest order/counts can change coverage timing but never cache hits.
struct GpuPaintRootFragmentPrewarmOptions {
    size_t checkpoint_start_index = 0u, canonical_start_index = 0u;
    // Zero preserves the original root_limit bound on all visited metadata.
    size_t max_metadata_visits = 0u;
    bool skip_uniform_roots = false, skip_checkpoint_duplicates = false;
    // Bounded diagnostic readers may project without populating shared caches.
    bool retain_folded_projection = true;
    // Worker-owned sorted unique facet hints, capped at 4096. These point only
    // to scalar IDs and must remain alive for the call. They grant no proof.
    const uint32_t* resident_facets = nullptr;
    size_t resident_facet_count = 0u;
    // Resident-only cheap audit before decoding a physical Mixed root. The
    // current sealed canonical count can disprove an old count even when the
    // root is too large for optional scratch. It never proves a reusable hit.
    std::function<bool(uint32_t facet, uint64_t canonical_node_count)> current_root_metadata_consumer;
    // Receives exact CURRENT root input. An empty, valid snapshot plus facet
    // represents a default Uniform root; explicit default nodes remain invalid.
    // If set, this replaces the legacy consumer for both scheduling phases.
    std::function<bool(const SurfacePaintHierarchySnapshot&, uint32_t facet,
        bool resident_phase)> current_root_consumer;
};

// One optional worker keeps its bounded reader/scratch through all slices.
// Time is checked at completed-root boundaries; a root still observes pause
// and cancellation inside its traversal. GUI progress carries scalar reports.
struct GpuPaintRootFragmentWorkerOptions {
    size_t root_limit = 256u;
    uint64_t slice_time_us = 25000u;
    uint64_t progress_interval_us = 50000u;
    uint32_t reader_cache_blocks = 2u;
};

// Semantic counts include one node per implicit default root. A projection
// can omit at most root_count of those nodes. This is only a necessary lower
// bound, not an estimate of scratch, directories or the eventual plan peak.
inline uint64_t gpu_paint_page_projection_minimum_bytes(
    uint64_t logical_nodes, uint32_t root_count) noexcept
{
    const uint64_t nodes = logical_nodes > root_count ? logical_nodes - root_count : 0u;
    constexpr uint64_t node_bytes = sizeof(SurfacePaintHierarchyNodeSnapshot);
    return nodes > std::numeric_limits<uint64_t>::max() / node_bytes ?
        std::numeric_limits<uint64_t>::max() : nodes * node_bytes;
}

// Compact evidence captured from the validator's existing first mismatching
// root comparison. Kind values intentionally match the canonical digest wire
// contract (1 = uniform, 3 = mixed); a mixed root reports state code 255.
// This is diagnostic-only Stage-1 data and is never consulted for authority.
struct GpuPaintCanonicalRootMismatchEvidence {
    bool available = false;
    bool changed_manifest_root = false;
    uint32_t archive_root_kind = 0u;
    uint32_t archive_final_state = UINT32_MAX;
    uint32_t store_root_kind = 0u;
    uint32_t store_final_state = UINT32_MAX;
    GpuPaintCanonicalRootDigest archive_digest;
    GpuPaintCanonicalRootDigest store_digest;
    bool archive_folded_digest_available = false;
    bool archive_folded_matches_store = false;
    uint32_t archive_folded_root_kind = 0u;
    uint32_t archive_folded_final_state = UINT32_MAX;
    GpuPaintCanonicalRootDigest archive_folded_digest;
};

// Fixed-order segment tree over 4096-root chunks. The detached terminal
// validator already visits every target root, so Stage 2 accumulates leaves in
// that existing pass and builds only a few thousand upper nodes for an 8.4M
// facet model. Physical page ids never enter this logical evidence.
struct GpuPaintCanonicalRootDigestTree {
    uint32_t version = 0u;
    uint32_t root_count = 0u;
    uint32_t chunk_roots = 0u;
    uint32_t chunk_count = 0u;
    uint32_t leaf_base = 0u;
    SurfacePaintHostVector<GpuPaintCanonicalRootDigest,
        SurfacePaintHostMemoryKind::Archive> nodes;

    bool valid() const noexcept;
    const GpuPaintCanonicalRootDigest* root() const noexcept;
    uint64_t retained_bytes() const noexcept;
};

// GL-free immutable binding between a canonical logical value and its host page
// archive. Physical GL names, cache slots, allocator generations and fences are
// deliberately absent. Store projections/terminal shadows bind a CPU Store;
// a terminal candidate instead derives the target identity from a validated
// baseline plus immutable terminal pages and is reconciled with Store later.
class GpuPaintCanonicalPageReceipt;

// Only successful Page materialization can seal this non-owning provenance.
// Copies preserve its capability; default/foreign/expired witnesses grant none.
class GpuPaintPageStoreProjectionWitness {
public:
    // Sealed provenance only; matches() still rejects expired/foreign owners.
    bool ready() const noexcept { return m_sealed; }
    bool matches(const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
        const SurfacePaintRevision& logical_revision,
        const SurfacePaintSparseStructuralStore& store) const noexcept;
private:
    friend class GpuPaintCanonicalPageReceipt;
    bool m_sealed = false;
    std::weak_ptr<const GpuPaintCanonicalPageReceipt> m_receipt;
    std::weak_ptr<const SurfacePaintSparseHierarchy> m_hierarchy;
    SurfacePaintRevision m_source_revision;
    GpuPaintPageSemanticIdentityV2 m_semantic_identity;
    SurfacePaintSparseStructuralIdentity m_store_identity;
    uint32_t m_root_count = 0u;
    SurfacePaintState m_default_state = SurfacePaintState::Unpainted;
};

class GpuPaintCanonicalPageReceipt {
public:
    static bool prepare_store_projection(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        const SurfacePaintSparseStructuralSnapshotReceipt& store_receipt,
        const SurfacePaintRevision& revision,
        const SurfacePaintSparseStructuralIdentity& identity,
        uint32_t root_count,
        SurfacePaintState default_state,
        GpuPaintCanonicalPageReceipt& out) noexcept;

    static bool prepare_terminal_working_shadow(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        const SurfacePaintSparseStructuralSnapshotReceipt& target_store_receipt,
        const SurfacePaintRevision& target_revision,
        const SurfacePaintSparseStructuralIdentity& target_identity,
        uint32_t root_count,
        SurfacePaintState default_state,
        uint64_t base_commit_revision,
        uint64_t working_update_serial,
        GpuPaintCanonicalPageAuthorityOperation authority_operation,
        GpuPaintCanonicalPageReceipt& out,
        const std::atomic<bool>* cancel_requested = nullptr) noexcept;

    static bool prepare_terminal_working_candidate(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        const SurfacePaintRevision& target_revision,
        uint32_t root_count,
        SurfacePaintState default_state,
        uint64_t base_commit_revision,
        uint64_t working_update_serial,
        const GpuPaintPageSemanticIdentityV2& predecessor_semantic_identity,
        GpuPaintCanonicalPageAuthorityOperation authority_operation,
        GpuPaintCanonicalPageReceipt& out,
        const std::atomic<bool>* cancel_requested = nullptr) noexcept;

    // Fast Page-authority candidate. The archive has already folded changed
    // roots and incrementally patched PageSemanticIdentityV2 while publishing
    // checkpoints, so terminal preparation is O(1) in hierarchy nodes. It does
    // not manufacture a legacy Store FNV; that remains background work.
    static GpuPaintTerminalPageCandidateStatus
    prepare_terminal_page_semantic_candidate(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        const SurfacePaintRevision& target_revision,
        uint32_t root_count,
        SurfacePaintState default_state,
        uint64_t base_commit_revision,
        uint64_t working_update_serial,
        const GpuPaintPageSemanticIdentityV2& predecessor_semantic_identity,
        GpuPaintCanonicalPageAuthorityOperation authority_operation,
        GpuPaintCanonicalPageReceipt& out) noexcept;

    // Creates the empty target itself: callers cannot label arbitrary pages as
    // a reset. Publication still binds the exact predecessor and next revision.
    static GpuPaintTerminalPageCandidateStatus prepare_clear_all(
        const SurfacePaintRevision& target_revision,
        const GpuPaintPageSemanticIdentityV2& predecessor,
        GpuPaintCanonicalPageReceipt& out) noexcept;

    bool valid() const noexcept;
    // Explicit CPU-consumer boundary, never the stroke commit path. Streams
    // folded roots into budgeted immutable node blocks, independently verifies
    // PageSemantic V2 and the canonical snapshot, and only then returns a Store.
    // Private reads keep lazy-cache allocations entirely inside this call;
    // required when its caller measures a thread-local preparation scope.
    // Optional preparation may return the sole completed Store owner by
    // disabling complete-result retention; bounded root fragments remain shared.
    // Produces the final legacy encoding without a model-sized CPU Store.
    // Only this member's successful return joins the current immutable Page
    // receipt and the independently sealed core encoding/Store identity.
    bool materialize_compatibility_data(
        const SurfacePaintCompatibilityBudget& budget,
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt>& out,
        SurfacePaintSparseStructuralIdentity& out_identity,
        GpuPaintPageCompatibilityArtifactReport& report,
        const std::atomic<bool>* cancelled = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr,
        const GpuPaintPageCompatibilityArtifactOptions& options = {}) const noexcept;

    // The snapshot must be the exact current root just produced by this
    // receipt's prewarm traversal. The method is the private trusted producer
    // seam used by its continuous-artifact wrapper, never a hash-only import.
    bool prewarm_compatibility_artifacts_continuous(
        size_t cursor, size_t max_root_scratch_nodes,
        GpuPaintPageMaterializationReport& report,
        GpuPaintPageCompatibilityArtifactReport& artifacts,
        const std::atomic<bool>* cancelled = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr,
        const GpuPaintRootFragmentPrewarmOptions& options = {},
        const GpuPaintRootFragmentWorkerOptions& continuous = {},
        const std::function<void(const GpuPaintPageMaterializationReport&)>& progress = {}) const noexcept;

    static uint64_t compatibility_artifact_process_bytes() noexcept;
    static constexpr uint64_t compatibility_artifact_limit_bytes() noexcept { return 256ull << 20u; }

    bool materialize_store(size_t node_budget, SurfacePaintSparseStructuralStore& out,
        const std::atomic<bool>* cancel_requested = nullptr,
        size_t max_root_scratch_nodes = std::numeric_limits<size_t>::max(),
        GpuPaintPageMaterializationReport* out_report = nullptr,
        bool private_read_cache = false,
        const SurfacePaintBackgroundWorkControl* work = nullptr,
        bool retain_complete_projection = true,
        GpuPaintPageStoreProjectionWitness* out_witness = nullptr,
        const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt_owner = {}) const noexcept;
    // Optional background-only root preparation, without a complete CPU Store.
    // Cursor visits this checkpoint's roots first, then the canonical-origin
    // manifest. Those manifests schedule work; neither proves a revision delta.
    // Cancel/pause preserves already validated immutable root fragments.
    bool prewarm_root_fragments(size_t cursor, size_t root_limit,
        const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
        GpuPaintPageMaterializationReport* out_report = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr,
        const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer = {},
        const GpuPaintRootFragmentPrewarmOptions& options = {}) const noexcept;
    // CPU-only persistent worker entry. It does not create threads, publish a
    // Store/model, or await the GUI between slices. Progress and final reports
    // are cumulative from cursor; callback state must not retain node payloads.
    bool prewarm_root_fragments_continuous(size_t cursor,
        const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
        const GpuPaintRootFragmentWorkerOptions& worker_options,
        GpuPaintPageMaterializationReport* out_report = nullptr,
        const SurfacePaintBackgroundWorkControl* work = nullptr,
        const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer = {},
        const GpuPaintRootFragmentPrewarmOptions& options = {},
        const std::function<void(const GpuPaintPageMaterializationReport&)>& progress = {}) const noexcept;
    bool renderer_eligible() const noexcept
    {
        return m_provenance ==
                   GpuPaintCanonicalPageReceiptProvenance::
                       CanonicalStoreProjection &&
            valid();
    }
    // StoreProjection describes an already published CPU authority. A terminal
    // shadow becomes eligible after complete Store comparison; a Stage-3B
    // candidate becomes eligible after its independent canonical page proof.
    // Both remain restricted to qualified stroke operations and later Store
    // reconciliation is mandatory.
    bool authority_eligible() const noexcept
    {
        const bool terminal_shadow = m_provenance ==
                GpuPaintCanonicalPageReceiptProvenance::
                    TerminalWorkingShadow &&
            m_shadow_evidence_complete &&
            m_canonical_shadow_matches_store;
        const bool terminal_candidate = m_provenance ==
                GpuPaintCanonicalPageReceiptProvenance::
                    TerminalWorkingCandidate &&
            m_page_evidence_complete;
        const bool uniform_reset = m_provenance ==
            GpuPaintCanonicalPageReceiptProvenance::UniformReset;
        return (terminal_shadow || terminal_candidate || uniform_reset) &&
            gpu_paint_canonical_page_authority_operation_enabled(
                m_authority_operation) &&
            valid();
    }
    bool matches(const SurfacePaintRevision& revision,
                 const SurfacePaintSparseStructuralIdentity& identity,
                 uint32_t root_count,
                 SurfacePaintState default_state) const noexcept;
    bool matches_page_semantic(
        const SurfacePaintRevision& revision,
        const GpuPaintPageSemanticIdentityV2& identity,
        uint32_t root_count,
        SurfacePaintState default_state) const noexcept;

    uint32_t version() const noexcept { return m_version; }
    GpuPaintCanonicalPageReceiptProvenance provenance() const noexcept
    {
        return m_provenance;
    }
    const SurfacePaintRevision& revision() const noexcept { return m_revision; }
    const SurfacePaintSparseStructuralIdentity& identity() const noexcept
    {
        return m_identity;
    }
    bool compatibility_identity_available() const noexcept
    {
        return m_compatibility_identity_available;
    }
    const GpuPaintPageSemanticIdentityV2&
    page_semantic_identity() const noexcept
    {
        return m_page_semantic_identity;
    }
    const GpuPaintPageSemanticIdentityV2&
    predecessor_page_semantic_identity() const noexcept
    {
        return m_predecessor_page_semantic_identity;
    }
    const std::shared_ptr<const GpuPaintPageSemanticChunkTree>&
    page_semantic_tree() const noexcept
    {
        return m_page_semantic_tree;
    }
    uint32_t root_count() const noexcept { return m_root_count; }
    SurfacePaintState default_state() const noexcept { return m_default_state; }
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive() const noexcept
    {
        return m_archive;
    }
    const SurfacePaintSparseStructuralSnapshotReceipt& store_receipt() const noexcept
    {
        return m_store_receipt;
    }
    bool shadow_evidence_complete() const noexcept
    {
        return m_shadow_evidence_complete;
    }
    bool page_evidence_complete() const noexcept
    {
        return m_page_evidence_complete;
    }
    bool shadow_matches_store() const noexcept
    {
        return m_shadow_evidence_complete && m_shadow_matches_store;
    }
    bool canonical_shadow_matches_store() const noexcept
    {
        return m_shadow_evidence_complete &&
            m_canonical_shadow_matches_store;
    }
    uint64_t working_update_serial() const noexcept
    {
        return m_working_update_serial;
    }
    uint32_t changed_root_count() const noexcept
    {
        return m_changed_root_count;
    }
    uint64_t changed_root_manifest_hash() const noexcept
    {
        return m_changed_root_manifest_hash;
    }
    uint32_t first_mismatch_facet() const noexcept
    {
        return m_first_mismatch_facet;
    }
    uint32_t raw_mismatch_root_count() const noexcept
    {
        return m_raw_mismatch_root_count;
    }
    uint32_t canonical_mismatch_root_count() const noexcept
    {
        return m_canonical_mismatch_root_count;
    }
    uint32_t first_canonical_mismatch_facet() const noexcept
    {
        return m_first_canonical_mismatch_facet;
    }
    const GpuPaintCanonicalRootMismatchEvidence&
    first_mismatch_evidence() const noexcept
    {
        return m_first_mismatch_evidence;
    }
    const GpuPaintCanonicalRootDigestTree& root_digest_tree() const noexcept
    {
        return m_root_digest_tree;
    }
    const SurfacePaintSparseStructuralIdentity& baseline_identity() const noexcept
    {
        return m_baseline_identity;
    }
    uint64_t base_commit_revision() const noexcept
    {
        return m_base_commit_revision;
    }
    GpuPaintCanonicalPageAuthorityOperation authority_operation() const noexcept
    {
        return m_authority_operation;
    }

private:
    bool materialize_store_impl(size_t node_budget, SurfacePaintSparseStructuralStore& out,
        const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
        GpuPaintPageMaterializationReport* out_report, bool private_read_cache,
        const SurfacePaintBackgroundWorkControl* work, bool retain_complete_projection) const noexcept;
    friend class GpuPaintCanonicalStoreOwner;
    struct FragmentWorkspace;
    bool prewarm_root_fragment_slice(size_t cursor, size_t root_limit,
        const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
        GpuPaintPageMaterializationReport* out_report,
        const SurfacePaintBackgroundWorkControl* work,
        const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer,
        const GpuPaintRootFragmentPrewarmOptions& options,
        FragmentWorkspace* workspace, uint64_t slice_time_us) const noexcept;
    bool rebind_cold_archive(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        GpuPaintCanonicalPageReceipt& out) const noexcept;

    uint32_t m_version = 0u;
    GpuPaintCanonicalPageReceiptProvenance m_provenance =
        GpuPaintCanonicalPageReceiptProvenance::Empty;
    SurfacePaintRevision m_revision;
    SurfacePaintSparseStructuralIdentity m_identity;
    GpuPaintPageSemanticIdentityV2 m_page_semantic_identity;
    GpuPaintPageSemanticIdentityV2 m_predecessor_page_semantic_identity;
    std::shared_ptr<const GpuPaintPageSemanticChunkTree>
        m_page_semantic_tree;
    uint32_t m_root_count = 0u;
    SurfacePaintState m_default_state = SurfacePaintState::Unpainted;
    std::shared_ptr<const GpuPaintWorkingPageArchive> m_archive;
    SurfacePaintSparseStructuralSnapshotReceipt m_store_receipt;
    SurfacePaintSparseStructuralIdentity m_baseline_identity;
    uint64_t m_base_commit_revision = 0u;
    uint64_t m_working_update_serial = 0u;
    uint32_t m_changed_root_count = 0u;
    uint64_t m_changed_root_manifest_hash = 0u;
    uint32_t m_first_mismatch_facet = UINT32_MAX;
    uint32_t m_raw_mismatch_root_count = 0u;
    uint32_t m_canonical_mismatch_root_count = 0u;
    uint32_t m_first_canonical_mismatch_facet = UINT32_MAX;
    GpuPaintCanonicalRootMismatchEvidence m_first_mismatch_evidence;
    GpuPaintCanonicalRootDigestTree m_root_digest_tree;
    GpuPaintCanonicalPageAuthorityOperation m_authority_operation =
        GpuPaintCanonicalPageAuthorityOperation::ShadowOnly;
    // Shared only by copies and proved physical cold rebinds of this exact
    // immutable value. The cache retains no Store/node payload strongly.
    struct ProjectionCache;
    mutable std::shared_ptr<ProjectionCache> m_projection_cache;
    bool m_shadow_evidence_complete = false;
    bool m_shadow_matches_store = false;
    bool m_canonical_shadow_matches_store = false;
    bool m_page_evidence_complete = false;
    bool m_compatibility_identity_available = false;
};

} // namespace Slic3r::GUI

#endif // slic3r_GUI_CanonicalPageReceipt_hpp_
