#ifndef slic3r_GUI_WorkingPageArchive_hpp_
#define slic3r_GUI_WorkingPageArchive_hpp_

// Immutable, host-owned backing for publication-verified working COW pages.
// Addresses below source_page_capacity belong to the borrowed Phase-0 image;
// higher addresses identify this archive's immutable blocks, never GL slots.
// These are transient physical addresses, NOT Store/history/persistence keys.
// prepare() reads an immutable snapshot and may run on a CPU worker. Failure
// leaves the input snapshot unchanged. The owner publishes the prepared value
// only together with the corresponding Page receipt and renderer handoff.
// This module has no GL/GUI dependency and does not approximate paint geometry.

#include "../Geometry/SparseNodeTag.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
namespace Slic3r::GUI {

class GpuPaintWorkingPageArchive;
class CanonicalPageSource;
class GpuPaintColdArchiveBlock;
class GpuPaintColdArchiveFile;

inline constexpr uint32_t kGpuPaintArchivePagesPerBlock = 4096u;
// Shared scheduling/layout contract; optional display growth cannot relax it.
inline constexpr uint32_t kGpuPaintArchiveWorkingCacheBlocks = 192u;
inline constexpr uint32_t kGpuPaintArchiveWorkingPinGuarantee = kGpuPaintArchiveWorkingCacheBlocks / 2u;
// Soft locality target, not a limit on logical tree size.
inline constexpr uint32_t kGpuPaintArchiveRootLocalityTarget = 16u;
static_assert(kGpuPaintArchiveWorkingCacheBlocks % 2u == 0u &&
    kGpuPaintArchiveRootLocalityTarget < kGpuPaintArchiveWorkingPinGuarantee);
inline constexpr uint32_t kGpuPaintArchivePageWords = 20u;
inline constexpr uint32_t kGpuPaintArchiveBlockWords =
    kGpuPaintArchivePagesPerBlock * kGpuPaintArchivePageWords;
using GpuPaintArchiveNode = std::array<uint32_t, 4>;
using GpuPaintArchivePage = std::array<uint32_t, kGpuPaintArchivePageWords>;
inline constexpr GpuPaintArchiveNode kGpuPaintInactiveArchiveNode{0u, 1u, UINT32_MAX, 0u};
inline bool gpu_paint_archive_padding_valid(const GpuPaintArchivePage& page, SurfacePaintSubdivision split)
{
    for (unsigned c = surface_paint_subdivision_child_count(split); c < 4u; ++c)
        for (unsigned w = 0; w < 4u; ++w)
            if (page[4u*c+w] != kGpuPaintInactiveArchiveNode[w]) return false;
    return true;
}

struct GpuPaintArchiveBlockReference {
    uint32_t block = 0u, page_visits = 0u;
    GpuPaintArchiveBlockReference(uint32_t id = 0u, uint32_t visits = 0u)
        : block(id), page_visits(visits) {}
    // Existing scheduling consumers need only the block identity.
    operator uint32_t() const noexcept { return block; }
};
static_assert(sizeof(GpuPaintArchiveBlockReference) == 8u, "Block evidence must remain compact");
using GpuPaintArchiveBlockReferences =
    SurfacePaintHostVector<GpuPaintArchiveBlockReference, SurfacePaintHostMemoryKind::Archive>;

// Fixed-value description of a COMPLETE immutable Brush suffix. The producer
// sets complete only after validating/traversing every original descriptor;
// unit_count and maximum_unit_roots describe those indivisible units. This
// value does not verify a wire seal, scheduler eligibility or GPU ownership.
struct GpuPaintArchiveSealedBrushBounds {
    static constexpr uint32_t max_source_facets = 1024u;
    std::array<uint64_t, 16> facet_bits{};
    uint32_t source_root_count = 0u;
    uint32_t unit_count = 0u;
    uint32_t maximum_unit_roots = 0u;
    bool complete = false;
};

// Candidate metadata classification only, not physical allocation/admission.
// required_pin_blocks is a conservative per-unit upper bound, not a read set.
struct GpuPaintArchiveSealedBrushProgress {
    bool qualified = false;
    uint32_t default_capacity_blocks = 0u;
    uint32_t draw_reserve_blocks = 0u;
    uint32_t required_pin_blocks = 0u;
};

// A qualified progress value records keeping the supplied private layout.
// The conservative repair path leaves progress empty, even if its output fits.
struct GpuPaintArchiveSealedBrushLayout {
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    GpuPaintArchiveSealedBrushProgress progress;
};

// Version 3 binds the active subdivision to both digest lanes after uniform-child folding.
inline constexpr uint32_t kGpuPaintCanonicalRootDigestVersion = 3u;

// Order-independent logical digest for one source-facet hierarchy. It contains
// no physical page address, cache slot or allocator generation. Archive prepare
// can therefore accumulate it during the dependency walk it already performs,
// while a canonical Store snapshot can accumulate the same value in its native
// sorted order. The independent visible/structure lanes plus exact node count
// are shadow evidence only; they do not grant authority in Stage 1.
struct GpuPaintCanonicalRootDigest {
    uint32_t version = 0u;
    uint64_t visible_hash = 0u;
    uint64_t structure_hash = 0u;
    uint64_t explicit_node_count = 0u;

    bool valid() const noexcept;
    bool operator==(const GpuPaintCanonicalRootDigest& other) const noexcept;
    bool operator!=(const GpuPaintCanonicalRootDigest& other) const noexcept
    {
        return !(*this == other);
    }
};

GpuPaintCanonicalRootDigest gpu_paint_begin_canonical_root_digest() noexcept;
void gpu_paint_append_canonical_root_digest(
    GpuPaintCanonicalRootDigest& digest, uint32_t facet, uint16_t level,
    uint64_t child_path, uint32_t node_kind, uint32_t state) noexcept;

inline constexpr uint32_t kGpuPaintPageSemanticIdentityVersion = 3u;
inline constexpr uint32_t kGpuPaintPageSemanticChunkTreeVersion = 2u;
inline constexpr uint32_t kGpuPaintPageSemanticChunkRoots = 4096u;

// Runtime authority identity for immutable Page values.  This identity is
// deliberately independent from SurfacePaintSparseStructuralIdentity: the
// latter is the compatibility/serialization representation and may be built
// later on a CPU worker.  Physical page addresses and allocator generations
// never enter either semantic hash lane.
struct GpuPaintPageSemanticIdentityV2 {
    uint32_t version = 0u;
    uint32_t root_count = 0u;
    uint32_t default_state = UINT32_MAX;
    uint32_t chunk_roots = 0u;
    uint64_t visible_hash = 0u;
    uint64_t structure_hash = 0u;
    uint64_t logical_node_count = 0u;

    bool valid() const noexcept;
    bool operator==(const GpuPaintPageSemanticIdentityV2& other) const noexcept;
    bool operator!=(const GpuPaintPageSemanticIdentityV2& other) const noexcept
    {
        return !(*this == other);
    }
};

// Four independently mixed, algebraically replaceable lanes make a chunk
// update O(changed roots).  The exact logical node count is carried separately.
// Root contributions include the facet id, so combining children does not lose
// their location even though XOR/sum themselves are commutative.
struct GpuPaintPageSemanticChunkNode {
    uint64_t visible_xor = 0u;
    uint64_t visible_sum = 0u;
    uint64_t structure_xor = 0u;
    uint64_t structure_sum = 0u;
    uint64_t logical_node_count = 0u;
    uint32_t root_count = 0u;
};

struct GpuPaintPageSemanticChunkTree {
    uint32_t version = 0u;
    uint32_t root_count = 0u;
    uint32_t default_state = UINT32_MAX;
    uint32_t chunk_roots = 0u;
    uint32_t chunk_count = 0u;
    uint32_t leaf_base = 0u;
    SurfacePaintHostVector<GpuPaintPageSemanticChunkNode,
        SurfacePaintHostMemoryKind::Archive> nodes;
    GpuPaintPageSemanticIdentityV2 identity;

    bool valid() const noexcept;
    uint64_t retained_bytes() const noexcept;
};

// Mutable only while an unpublished archive checkpoint is prepared.  A builder
// clones the compact tree (about 0.4 MiB for 8.4M roots), applies root
// replacements in place, then publishes a new immutable shared owner.  No
// model-sized per-root digest table is retained.
class GpuPaintPageSemanticChunkTreeBuilder {
public:
    bool begin_default(uint32_t root_count, uint32_t default_state) noexcept;
    bool begin_from(
        const std::shared_ptr<const GpuPaintPageSemanticChunkTree>& baseline)
        noexcept;
    bool replace_root(
        uint32_t facet, const GpuPaintCanonicalRootDigest& before,
        const GpuPaintCanonicalRootDigest& after) noexcept;
    std::shared_ptr<const GpuPaintPageSemanticChunkTree> finish() noexcept;

private:
    std::shared_ptr<GpuPaintPageSemanticChunkTree> m_tree;
};

// Root lookup stays O(1), but checkpoint snapshots share untouched directory
// pages. This avoids cloning a model-sized node-based hash table whenever a
// working archive is published.
inline constexpr uint32_t kGpuPaintArchiveRootDirectoryPageSize = 4096u;
using GpuPaintArchiveRootDirectoryPage =
    std::array<uint32_t, kGpuPaintArchiveRootDirectoryPageSize>;

struct GpuPaintArchiveRoot {
    uint32_t facet = 0;
    GpuPaintArchiveNode node{};
    // Exact transitive block set. Render/compute admission is proportional to
    // the requested roots and their blocks, not to the model-sized directory.
    // The set is immutable so an archive checkpoint shares every unchanged
    // root instead of allocating and copying hundreds of thousands of vectors.
    std::shared_ptr<const GpuPaintArchiveBlockReferences> blocks;
    // Canonical-folded logical digest. The archive dependency walk applies the
    // same uniform-child collapse rule as the CPU canonical hierarchy, so this
    // single compact value feeds both shadow comparison and PageSemantic V2.
    // Keeping one digest avoids adding ~20 MiB to a dense height archive and
    // avoids enlarging every immutable checkpoint copy.
    GpuPaintCanonicalRootDigest logical_digest;
};

// Immutable archive revisions share root records in coarse pages. Preparing a
// later stroke copies only this small owner directory; the first write to a
// root page clones that page. This removes the O(all roots) shared_ptr/digest
// copy and the temporary double-capacity vector peak from every checkpoint.
inline constexpr uint32_t kGpuPaintArchiveRootsPerBlock = 1024u;

class GpuPaintArchiveRootTable {
public:
    using Block = SurfacePaintHostVector<GpuPaintArchiveRoot,
        SurfacePaintHostMemoryKind::Archive>;
    using BlockDirectory = SurfacePaintHostVector<std::shared_ptr<Block>,
        SurfacePaintHostMemoryKind::Archive>;

    size_t size() const noexcept { return m_size; }
    bool empty() const noexcept { return m_size == 0u; }
    void reserve(size_t roots);
    void push_back(GpuPaintArchiveRoot root);

    const GpuPaintArchiveRoot& operator[](size_t index) const;
    GpuPaintArchiveRoot& operator[](size_t index);
    const GpuPaintArchiveRoot& back() const;
    GpuPaintArchiveRoot& back();

    const BlockDirectory& block_owners() const noexcept { return m_blocks; }
    uint64_t retained_directory_bytes() const noexcept;

private:
    Block& writable_block(size_t block_index);

    BlockDirectory m_blocks;
    size_t m_size = 0u;
};

struct GpuPaintArchiveInput {
    uint32_t base_page_capacity = 0;
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> facets;
    SurfacePaintHostVector<GpuPaintArchiveNode, SurfacePaintHostMemoryKind::Archive> roots;
    SurfacePaintHostVector<GpuPaintArchivePage, SurfacePaintHostMemoryKind::Archive> pages;
};

// A flat fragment image uses signed texel indices. A block-paged parent first
// resolves the virtual block and then addresses its small resident payload.
// Virtual words remain uint32 bounded in this rollout; this grants no larger
// GL allocation or exemption from host/private producer limits.
enum class GpuPaintArchiveAddressing : uint8_t { FlatFragment = 0u, BlockPaged };
struct GpuPaintArchiveAddressCapacityPlan {
    GpuPaintArchiveAddressing addressing = GpuPaintArchiveAddressing::FlatFragment;
    uint64_t virtual_page_capacity = 0u; // Source prefix plus padded archive blocks.
    uint64_t word_count = 0u, word_limit = 0u, page_limit = 0u;
    bool pages_fit = false, words_fit = false;
    bool admitted() const noexcept { return pages_fit && words_fit; }
};
// page_limit includes the existing one-block reserve and preserves the
// frontier's slot*4+child lane. Counts saturate rather than wrap on overflow.
GpuPaintArchiveAddressCapacityPlan gpu_paint_archive_address_capacity_plan(
    uint64_t source_roots, uint64_t root_records, uint64_t source_pages,
    uint64_t archive_blocks, GpuPaintArchiveAddressing addressing) noexcept;
const char* gpu_paint_archive_addressing_name(GpuPaintArchiveAddressing addressing) noexcept;
enum class GpuPaintArchivePrepareFailure : uint8_t {
    None = 0u, Cancelled, VirtualPageCapacity, FlatWordCapacity, VirtualWordCapacity,
    HostMemory, Allocation, InvalidArchive
};
// Peak figures are conservative sums within a parallel phase and maxima across
// sequential phases. Unique/reload counts are per-reader, not whole-file IDs.
struct GpuPaintArchiveReadReport {
    uint64_t readers = 0u, cache_limit_bytes = 0u, cache_peak_upper_bytes = 0u;
    uint64_t cache_misses = 0u, cache_evictions = 0u;
    uint64_t cache_allocated_blocks = 0u, cache_admission_fallbacks = 0u;
    uint64_t cold_blocks = 0u, cold_read_bytes = 0u, cold_read_us = 0u;
    uint64_t cold_cached_pages = 0u, failed_blocks = 0u;
    uint64_t cold_unique_blocks = 0u, cold_reload_blocks = 0u;
    uint64_t cold_unique_read_bytes = 0u, cold_reload_read_bytes = 0u;
    uint64_t diagnostic_peak_upper_bytes = 0u;
    bool cold_read_diagnostics_complete = true;
};

struct GpuPaintArchivePrepareReport {
    GpuPaintArchivePrepareFailure failure = GpuPaintArchivePrepareFailure::None;
    const char* stage = "start"; // Static literals only; safe across a worker handoff.
    SurfacePaintHostMemoryRejection memory_rejection;
    GpuPaintArchiveAddressCapacityPlan plan;
    uint64_t root_count = 0u, block_count = 0u;
    // Per-call diagnostics only: failed walks never contribute root authority.
    uint32_t digest_initial_workers = 0u, digest_successful_workers = 0u;
    uint32_t digest_retry_count = 0u, digest_failed_attempts = 0u;
    const char* digest_failed_reason = "none";
    uint64_t digest_failed_page_visits = 0u, digest_failed_fold_candidates = 0u;
    uint64_t digest_failed_host_rejections = 0u, digest_failed_wall_us = 0u;
    uint64_t digest_failed_read_memory_denied_blocks = 0u;
    uint64_t digest_failed_read_allocation_failed_blocks = 0u;
    GpuPaintArchiveReadReport digest_failed_reads;
};
const char* gpu_paint_archive_prepare_failure_name(GpuPaintArchivePrepareFailure failure) noexcept;

#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
// Only the archive CPU test target defines this handler. Installed before
// prepare, immutable during its workers, and removed after prepare returns.
enum class GpuPaintArchiveDigestTestPoint : uint8_t {
    PartitionEntered, RootEvidenceReady, PartitionReported, AttemptJoined,
    // Caller-only allocation boundaries: attempt 0 precedes a real allocation;
    // attempt 1 follows optional-arena release and precedes the bounded retry.
    SharedRemapAllocation, DigestMetadataAllocation
};
enum class GpuPaintArchiveDigestTestFailure : uint8_t {
    None, HostMemory, PrivateQuota, Allocation, Cancelled, InvalidOrUnknown
};
struct GpuPaintArchiveDigestTestEvent {
    GpuPaintArchiveDigestTestPoint point;
    uint32_t attempt, partition, workers;
    size_t changed_ordinal;
    uint32_t entered_partitions, reported_partitions;
    GpuPaintArchiveDigestTestFailure failure;
};
// PartitionReported and AttemptJoined are observation-only and must not throw
// or mutate budgets, archive, cancellation or TLS; they may signal waiters.
void gpu_paint_archive_digest_test_point(const GpuPaintArchiveDigestTestEvent&);
#endif

struct GpuPaintArchivePrepareOptions {
    // Opt in only after all runtime consumers use block-first Page lookup.
    // The default preserves the old flat fragment admission contract.
    GpuPaintArchiveAddressing addressing = GpuPaintArchiveAddressing::FlatFragment;
    // Completed, disjoint root ranges may be archived while the GPU appends
    // another range to the same window. Keep their physical addresses stable;
    // never expose this private accumulator as a published GPU parent.
    bool stable_page_addresses = false;
    bool accumulate_changed_roots = false;
    // Repack inherited subtrees of fragmented touched roots as well as new
    // pages, so dependencies need not accumulate across successive strokes.
    bool compact_inherited_pages = false;
    // Host-only repair inputs explicitly select complete roots. This is never
    // enabled while GPU work still addresses the private raw window.
    bool compact_all_input_roots = false;
    // First repair pass may keep immutable blocks shared with checkpoint_base.
    // A second full-root pass is required if the locality contract still fails.
    bool reuse_checkpoint_base_pages = false;
    // Optional bounded sparse maintenance of privately owned raw payloads.
    // Shared Page/history or reader owners are never copied just to reduce the
    // current archive's logical payload. Complete block coverage is required.
    bool compact_sparse_pages = false;
    // Bounds optional pack allocator charges, including metadata COW. Owner
    // scan scratch is separately root/reference bounded and ledger-admitted.
    uint64_t sparse_repack_budget_bytes = 32u << 20u;
    uint32_t sparse_scan_root_limit = 262144u;
    uint32_t sparse_scan_reference_limit = 1048576u;
    uint32_t max_workers = 8u;
    std::shared_ptr<const std::atomic<bool>> cancel;
};

// Consumers own their read windows, never the cold file's foreground cache.
// One prepare only. Visits cover changed roots, not unique pages across all
// roots. Color folding is diagnostic, not proof that coverage/history may go.
struct GpuPaintArchiveGrowth {
    uint64_t previous_payload_bytes = 0, input_pages = 0;
    uint64_t copied_input_pages = 0, stable_cloned_pages = 0;
    uint64_t changed_roots = 0, semantic_unchanged_roots = 0;
    uint64_t changed_page_visits = 0, uniform_fold_candidates = 0;
    uint64_t retired_blocks = 0, retired_payload_bytes = 0;
    uint64_t materialized_blocks = 0, lazy_blocks = 0;
    uint64_t capacity_bytes = 0, shared_payload_bytes = 0;
    uint64_t exclusive_capacity_bytes = 0, shared_capacity_bytes = 0;
    uint64_t live_page_visits = 0, dead_page_lower_bound = 0, sparse_blocks = 0;
    uint64_t exclusive_dead_page_lower_bound = 0, shared_dead_page_lower_bound = 0;
    uint64_t sparse_repacked_roots = 0, sparse_repack_admitted_bytes = 0;
    uint64_t cold_reused_subtrees = 0u, cold_reuse_graph_checks = 0u;
    uint64_t cold_reuse_graph_shared_roots = 0u, cold_reuse_proof_blocks = 0u;
    uint64_t cold_reuse_proof_us = 0u;
    GpuPaintArchiveReadReport reads;
};

struct GpuPaintArchiveSparseMaintenanceReport {
    bool enabled = false, source_exclusive = false, applied = false, rejected = false;
    bool capacity_rejected = false;
    uint64_t scanned_roots = 0u, scanned_references = 0u;
    uint64_t candidate_blocks = 0u, candidate_capacity_bytes = 0u;
    uint64_t shared_blocks_skipped = 0u, shared_capacity_bytes_skipped = 0u;
    uint64_t candidate_dead_page_lower_bound = 0u;
    uint64_t shared_dead_page_lower_bound_skipped = 0u;
    uint64_t incomplete_owner_blocks = 0u, lazy_dependency_blocks_skipped = 0u;
    uint64_t copy_budget_blocks_skipped = 0u;
    uint64_t selected_blocks = 0u, selected_roots = 0u, admitted_copy_bytes = 0u;
    uint64_t retired_exclusive_capacity_bytes = 0u, new_capacity_bytes = 0u;
    // Directly owned vector capacity only. Future source retirement is a net
    // benefit lower bound, never a credit against simultaneous allocation peak.
    uint64_t retired_exclusive_metadata_lower_bytes = 0u;
    uint64_t metadata_growth_upper_bytes = 0u;
    // Pack allocator telemetry, not whole-maintenance or process RSS. Excludes
    // the owner scan and one fixed std::vector input descriptor allocation.
    uint64_t new_retained_host_bytes = 0u, prepare_peak_host_bytes = 0u;
    uint64_t source_capacity_bytes = 0u, source_exclusive_capacity_bytes = 0u;
    uint64_t result_capacity_bytes = 0u;
    GpuPaintArchiveReadReport reads;
    uint64_t cold_reused_subtrees = 0u, cold_reuse_proof_blocks = 0u;
    uint64_t cold_reuse_proof_us = 0u;
};

class GpuPaintWorkingPageArchive {
public:
    using Block = SurfacePaintHostVector<GpuPaintArchivePage, SurfacePaintHostMemoryKind::Archive>;
    uint32_t source_page_capacity = 0;
    uint32_t source_root_count = 0;
    uint64_t revision = 0;
    uint64_t compacted_inherited_pages = 0u; // This prepare only; physical, not semantic.
    GpuPaintArchiveRootTable roots;
    SurfacePaintHostVector<std::shared_ptr<const GpuPaintArchiveRootDirectoryPage>,
        SurfacePaintHostMemoryKind::Archive> root_directory;
    SurfacePaintHostVector<std::shared_ptr<const Block>, SurfacePaintHostMemoryKind::Archive> blocks;
    // Cold blocks retain exact physical addresses and immutable bytes. A raw
    // block always takes precedence; writers clear the matching cold slot.
    SurfacePaintHostVector<std::shared_ptr<const GpuPaintColdArchiveBlock>,
        SurfacePaintHostMemoryKind::Archive> cold_blocks;
    // A null slot can be an unmaterialized canonical block, not a free slot.
    // The liveness mask distinguishes lazy slots from blocks retired by later roots.
    std::shared_ptr<const CanonicalPageSource> canonical_source;
    // Stable source lineage survives retirement of a raw archive after a
    // verified cold conversion. It carries no Page payload ownership.
    std::shared_ptr<const uint8_t> canonical_origin_token;
    // Set only by verified cold conversion of the canonical origin. Merely
    // copying an ordinary archive must not gain canonical provenance.
    std::shared_ptr<const uint8_t> cold_canonical_origin_token;
    // Physical cold conversion preserves the source proof through this weak
    // lineage link. It never makes a cold archive a new canonical origin.
    std::weak_ptr<const GpuPaintWorkingPageArchive> cold_origin;
    SurfacePaintHostVector<uint8_t, SurfacePaintHostMemoryKind::Archive> canonical_live_blocks;
    // Sorted directory indices replaced since canonical_source. Cached drag
    // frames walk these deltas instead of rescanning every baseline root.
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> canonical_replaced_roots;
    // Root-table indices replaced by this immutable checkpoint revision. The
    // render-thread cache consumes this compact manifest to patch its dense GPU
    // directory without clearing and rebuilding every source-root slot.
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>
        checkpoint_changed_root_indices;
    // Number of root references to each block. Superseded blocks with no
    // remaining root are released; snapshots still in use retain ownership.
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> block_root_references;
    // Counts references, not unique pages: aliases may overcount live pages.
    // max(payload - visits, 0) is therefore a safe LOWER bound on dead pages.
    SurfacePaintHostVector<uint64_t, SurfacePaintHostMemoryKind::Archive> block_page_visits;
    bool page_visit_counts_valid = true;
    // Histogram indexed by one root's transitive archive-block count. COW
    // preparation adjusts only changed roots, keeping the exact draw-reserve
    // maximum without rescanning a multi-million-root archive.
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive>
        root_block_reference_histogram;
    // Compact semantic evidence is shared across immutable archive snapshots.
    // prepare() clones only the small tree and patches roots changed by the
    // current checkpoint; Page history may retain this owner directly.
    std::shared_ptr<const GpuPaintPageSemanticChunkTree> page_semantic_tree;
    uint64_t host_bytes = 0;
    GpuPaintArchiveGrowth growth;
    // Intrinsic container/directory/reference accounting prepared on the
    // archive worker. Shared root/page/directory blocks are charged separately
    // and deduplicated across history owners.
    uint64_t retained_metadata_bytes = 0;
    uint64_t appended_page_count = 0;
    uint32_t max_root_block_references = 0;
    // Exclusive physical end of a stable-address partial window. Unlike
    // page_capacity(), this does not include padding in its final block.
    uint32_t stable_page_end = 0u;
    uint32_t prepare_worker_count = 1u;
    // Rotating bounded owner scan; physical maintenance state, not identity.
    uint32_t sparse_scan_cursor = 0u;
    // Exact GPU-directory ancestor for a union of private preparation chunks.
    // Weak ownership avoids retaining a checkpoint/history chain.
    std::weak_ptr<const GpuPaintWorkingPageArchive> checkpoint_base;

    uint32_t page_capacity() const;
    // Optional locality maintenance follows the root's verified page visits.
    // Packing shares a partial block between adjacent roots, so one boundary
    // block is allowed above ceil(visits / pages_per_block). Aliases may make
    // this upper bound conservative; it never raises the working pin guarantee.
    // Missing/incomplete visit evidence keeps the original small-root target.
    uint32_t root_locality_target(const GpuPaintArchiveRoot& root) const noexcept;
    // Allocation-free metadata query on this immutable snapshot. It does not
    // load Pages, retain owners, alter repair policy or certify a GL budget.
    GpuPaintArchiveSealedBrushProgress sealed_brush_progress(
        const GpuPaintArchiveSealedBrushBounds& bounds) const noexcept;
    bool has_page_payload() const;
    bool has_deferred_blocks() const noexcept;
    // Legacy pointer access is only for permanently materialized archive data.
    // Canonical backing can evict a cached block; use read_page for recursion.
    const GpuPaintArchivePage* page(uint32_t slot) const;
    bool has_block(uint32_t block) const;
    std::shared_ptr<const Block> load_block(uint32_t block) const;
    bool read_page(uint32_t slot, GpuPaintArchivePage& out_page) const;
    uint32_t root_offset(uint32_t facet) const;
    const GpuPaintArchiveRoot* root(uint32_t facet) const;

    // Inputs are chronological, e.g. old shared base followed by READY delta.
    // Each input's local page range is rebased; references to earlier immutable
    // inputs/archive blocks are preserved exactly. Only reachable NEW pages
    // are copied. Existing block payloads remain shared, including on failure.
    static std::shared_ptr<const GpuPaintWorkingPageArchive> prepare(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& previous,
        uint32_t source_roots, uint32_t source_pages,
        std::vector<GpuPaintArchiveInput> inputs,
        const GpuPaintArchivePrepareOptions& options = {},
        GpuPaintArchivePrepareReport* report = nullptr);
    // Repair fragmented roots in an already-read-back private window, then
    // optionally evacuate sparse raw blocks with complete root coverage and
    // exclusive archive/payload ownership, under the actual pack byte quota.
    // Keeps checkpoint ancestry and extends the changed-root union for every
    // relocated root. Mandatory failure returns null for the READY fallback;
    // optional maintenance failure keeps the successfully repaired value.
    static std::shared_ptr<const GpuPaintWorkingPageArchive> repair_prefetched_layout(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& value,
        const GpuPaintArchivePrepareOptions& options,
        GpuPaintArchiveSparseMaintenanceReport* sparse_report = nullptr,
        GpuPaintArchivePrepareReport* report = nullptr);
    // CPU-only private layout selection. The existing three-argument repair
    // remains conservative; this result does not admit or publish GPU storage.
    static GpuPaintArchiveSealedBrushLayout prepare_sealed_brush_layout(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& value,
        const GpuPaintArchivePrepareOptions& options,
        const GpuPaintArchiveSealedBrushBounds& bounds);
    // Exact metadata/owner proof for a storage-only cold rebind. No Page is
    // read and no payload owner is retained. Roots, lookup directory and lazy
    // source remain identical; each replaced raw slot must carry the cold
    // writer's private read-back/memcmp proof for that exact raw control block.
    bool verified_exact_cold_rebind_of(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& original) const noexcept;

    // An all-or-nothing physical representation change. Logical metadata stays
    // shared; raw owners are deduplicated across this complete history graph.
    // Failure leaves inputs and out unchanged. The caller binds new receipts.
    static bool prepare_cold_history(
        const std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>>& archives,
        const std::shared_ptr<const std::atomic<bool>>& cancel,
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>>& out) noexcept;
};

class GpuPaintColdArchiveBlock {
public:
    uint32_t page_count() const noexcept { return m_pages; }
    uint64_t retained_bytes() const noexcept;
    const void* storage_identity() const noexcept { return m_file.get(); }
    uint64_t storage_retained_bytes() const noexcept;
    uint64_t storage_disk_bytes() const noexcept;
    bool read_block(GpuPaintWorkingPageArchive::Block& out) const noexcept;
    std::shared_ptr<const GpuPaintWorkingPageArchive::Block> load_block() const noexcept;
    // Granted only after the cold writer read back and compared every byte.
    // Weak owner identity remains meaningful after raw retirement and cannot
    // confuse a later allocation at the same address with the verified input.
    bool verified_exact_raw_origin(
        const std::weak_ptr<const GpuPaintWorkingPageArchive::Block>& raw,
        const GpuPaintWorkingPageArchive::Block* raw_address) const noexcept
    {
        const std::weak_ptr<const GpuPaintWorkingPageArchive::Block> empty;
        return m_exact_origin_verified && raw_address && raw_address == m_raw_origin_address &&
            (raw.owner_before(empty) || empty.owner_before(raw)) &&
            !m_raw_origin.owner_before(raw) && !raw.owner_before(m_raw_origin);
    }
private:
    friend class GpuPaintWorkingPageArchive;
    std::shared_ptr<GpuPaintColdArchiveFile> m_file;
    uint64_t m_offset = 0u, m_checksum = 0u;
    uint32_t m_pages = 0u;
    std::weak_ptr<const GpuPaintWorkingPageArchive::Block> m_raw_origin;
    const GpuPaintWorkingPageArchive::Block* m_raw_origin_address = nullptr;
    bool m_exact_origin_verified = false;
};

} // namespace Slic3r::GUI
#endif
