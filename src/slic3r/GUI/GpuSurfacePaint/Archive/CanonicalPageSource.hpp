#ifndef slic3r_GUI_CanonicalPageSource_hpp_
#define slic3r_GUI_CanonicalPageSource_hpp_

#include "WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include <array>
#include <atomic>
#include <mutex>

namespace Slic3r::GUI {

class GpuPaintCanonicalRootProjectionCache;
class GpuPaintPageCompatibilityArtifacts;

// Bounded physical-page encoder backed by an immutable CPU validation receipt.
// No full 80-byte/page mirror is retained. A Mixed bit/rank directory indexes
// the canonical node order; source facet / level / child_path remain authority.
class CanonicalPageSource {
public:
    static constexpr uint32_t cached_blocks = 8u;
    static std::shared_ptr<const GpuPaintWorkingPageArchive> create(
        const SurfacePaintSparseStructuralSnapshotReceipt& receipt,
        uint32_t root_count, uint32_t source_page_capacity = 1u,
        const std::atomic<bool>* cancelled = nullptr);
    // Page-only implicit default baseline for the first GPU stroke. It carries
    // no legacy Store receipt/identity and is therefore never exposed to CPU
    // consumers, but it is a complete PageSemanticIdentityV2 baseline.
    static std::shared_ptr<const GpuPaintWorkingPageArchive> create_default(
        uint32_t root_count, SurfacePaintState default_state,
        uint32_t source_page_capacity = 1u,
        const std::atomic<bool>* cancelled = nullptr);
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt() const noexcept { return m_receipt; }
    bool has_compatibility_receipt() const noexcept
    {
        return m_receipt.valid();
    }
    SurfacePaintState default_state() const noexcept
    {
        return static_cast<SurfacePaintState>(m_default_state);
    }
    uint32_t page_count() const noexcept { return m_page_count; }
    // Immutable mixed-page ordinals, independent of physical block boundaries.
    void encode_pages(uint32_t first_page, uint32_t count, GpuPaintArchivePage* output,
        uint64_t* lookup_ns = nullptr) const;
    uint32_t block_count() const noexcept { return m_block_count; }
    const std::shared_ptr<const GpuPaintPageSemanticChunkTree>&
    page_semantic_tree() const noexcept
    {
        return m_page_semantic_tree;
    }
    const GpuPaintPageSemanticIdentityV2&
    page_semantic_identity() const noexcept
    {
        static const GpuPaintPageSemanticIdentityV2 empty;
        return m_page_semantic_tree != nullptr ?
            m_page_semantic_tree->identity : empty;
    }
    // Host-only retained estimate for the Stage-2 shadow-history budget. CPU
    // Store/snapshot ownership inside m_receipt is reported separately by the
    // canonical Store owner and is not counted here.
    uint64_t retained_bytes() const noexcept;
    bool matches_archive(const GpuPaintWorkingPageArchive& archive) const noexcept;
    // Proves that this source was created as the exact implicit-default Page
    // origin. Descendant working archives retain this source pointer, so the
    // proof is intentionally about the immutable origin rather than the
    // descendant archive passed to terminal candidate preparation.
    bool matches_implicit_default(
        uint32_t root_count, SurfacePaintState default_state,
        const GpuPaintPageSemanticIdentityV2& semantic_identity) const noexcept;
    std::shared_ptr<const GpuPaintWorkingPageArchive::Block> load_block(uint32_t block) const;
    // Background-only optional root results. Descendant archives share this
    // source, so cancelling a revision leaves completed roots available.
    // The cache holds only weak source/Page dependencies, never an owner cycle.
    std::shared_ptr<GpuPaintCanonicalRootProjectionCache> root_projection_cache() const noexcept;
    std::shared_ptr<GpuPaintPageCompatibilityArtifacts> compatibility_artifacts() const noexcept;

private:
    friend class GpuPaintArchiveReadCursor;
    friend class GpuPaintArchivePrepareReadCache;
    struct RootRange {
        size_t begin = 0u, end = 0u;
        uint32_t first_page = 0u, page_count = 0u;
    };
    struct CachedBlock {
        uint32_t id = UINT32_MAX;
        std::shared_ptr<GpuPaintWorkingPageArchive::Block> payload;
    };
    uint32_t mixed_rank(size_t node) const;
    size_t select_mixed(uint32_t page) const;
    size_t level_begin(const RootRange& root, uint16_t level) const;
    void encode_block(uint32_t block, GpuPaintWorkingPageArchive::Block& output) const;

    SurfacePaintSparseStructuralSnapshotReceipt m_receipt;
    uint32_t m_source_page_capacity = 0u, m_source_root_count = 0u;
    uint32_t m_default_state = UINT32_MAX;
    uint32_t m_page_count = 0u, m_block_count = 0u;
    bool m_implicit_default = false;
    SurfacePaintHostVector<RootRange, SurfacePaintHostMemoryKind::Archive> m_roots;
    SurfacePaintHostVector<uint64_t, SurfacePaintHostMemoryKind::Archive> m_mixed_bits;
    SurfacePaintHostVector<uint32_t, SurfacePaintHostMemoryKind::Archive> m_mixed_ranks;
    // Shared with the created baseline archive. This is compact chunk evidence,
    // not a model-sized per-root table; descendants clone/patch it per
    // checkpoint while the immutable baseline owner remains stable.
    std::shared_ptr<const GpuPaintPageSemanticChunkTree> m_page_semantic_tree;
    std::weak_ptr<const GpuPaintWorkingPageArchive> m_created_archive;
    std::shared_ptr<const uint8_t> m_origin_token;
    mutable std::mutex m_cache_mutex;
    mutable std::array<CachedBlock, cached_blocks> m_cache;
    mutable uint32_t m_next_cache_slot = 0u;
    mutable std::shared_ptr<GpuPaintCanonicalRootProjectionCache> m_root_projection_cache;
    mutable std::shared_ptr<GpuPaintPageCompatibilityArtifacts> m_compatibility_artifacts;
};

// One optional preparation owns every deferred payload admitted here. Keys
// retain exact immutable providers; aliases share one single-flight load. No
// foreground canonical/cold cache is read or modified by this arena.
// Lifetime contract: create and destroy on the original scope-free owner.
// Every borrowed cursor/worker must finish and join before owner reset. The
// HostAllocator releases against CURRENT TLS scope; destruction inside an
// unrelated later producer scope would mischarge that scope.
class GpuPaintArchivePrepareReadCache {
public:
    static constexpr uint64_t max_prepare_bytes = uint64_t(128u) << 20u;
    struct ReadResult {
        bool success = false, payload_valid = false;
        bool cold = false, fresh = false;
        bool memory_denied = false, allocation_failed = false;
        SurfacePaintHostMemoryRejection memory_rejection;
        uint64_t bytes = 0u, elapsed_us = 0u;
    };
    static std::shared_ptr<GpuPaintArchivePrepareReadCache> try_create(
        const GpuPaintWorkingPageArchive& archive) noexcept;
    uint64_t retained_bytes() const noexcept { return m_retained_bytes; }
    bool can_read(const GpuPaintWorkingPageArchive& archive, uint32_t block) const noexcept;
    bool covers(const GpuPaintWorkingPageArchive& archive) const noexcept;
    ReadResult read_page(const GpuPaintWorkingPageArchive& archive, uint32_t block,
        uint32_t offset, GpuPaintArchivePage& output) noexcept;
private:
    struct Entry;
    Entry* find_entry(const GpuPaintWorkingPageArchive& archive, uint32_t block) const noexcept;
    SurfacePaintHostVector<Entry*, SurfacePaintHostMemoryKind::Directory> m_slots;
    SurfacePaintHostVector<std::shared_ptr<Entry>, SurfacePaintHostMemoryKind::Directory> m_entries;
    uint64_t m_retained_bytes = 0u;
};

// One consumer of one immutable archive. Background compact construction must
// not touch the foreground encoder cache/mutex once per tree node. Only lazy
// blocks get a private bounded LRU; materialized blocks stay zero-copy. The
// archive must outlive this cursor; no pages/pointers escape its read method.
enum class GpuPaintCanonicalCompactStatus { NotApplicable, Complete, Failed };

class GpuPaintArchiveReadCursor {
public:
    static constexpr uint32_t cached_blocks = 8u;
    static constexpr uint32_t compact_cached_blocks = 64u;
    static constexpr uint64_t max_cache_bytes = uint64_t(cached_blocks) *
        (uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage) + 32u);
    static constexpr uint64_t compact_max_cache_bytes = uint64_t(compact_cached_blocks) *
        (uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage) + 32u);
    static constexpr uint64_t max_cold_diagnostic_bytes = 128u << 10u;
    // This is a policy observation, not a reservation. Actual payload growth
    // still passes the allocator, and can fall back to an already admitted slot.
    static uint32_t select_cache_blocks(uint32_t preferred,
        uint64_t additional_required_bytes = 0u) noexcept;
    explicit GpuPaintArchiveReadCursor(const GpuPaintWorkingPageArchive& archive,
        uint32_t cache_blocks = cached_blocks, GpuPaintArchivePrepareReadCache* shared_reads = nullptr)
        : m_archive(archive), m_cache_blocks(cache_blocks == 0u ? 1u :
            (cache_blocks > compact_cached_blocks ? compact_cached_blocks : cache_blocks)),
          m_shared_reads(shared_reads && shared_reads->covers(archive) ? shared_reads : nullptr) {}
    GpuPaintArchiveReadCursor(const GpuPaintArchiveReadCursor&) = delete;
    GpuPaintArchiveReadCursor& operator=(const GpuPaintArchiveReadCursor&) = delete;
    bool read_page(uint32_t slot, GpuPaintArchivePage& output) noexcept;
    // During a depth-first root projection, bound whole-block canonical
    // expansions to one private window. Pass stats().encoded_blocks sampled
    // once at the start of this root. Cold providers always verify full blocks.
    bool read_projection_page(uint32_t slot, GpuPaintArchivePage& output,
        uint64_t encoded_blocks_at_root_start) noexcept;
    // Reserve private lazy-read slots before parallel decoding. With diagnostics
    // disabled and no shared arena, subsequent reads never allocate. The caller
    // must serialize this reservation AND cursor destruction against its ledger.
    void reserve_private_cache();
    // Random-access preview decoder: materialized/cold precedence is identical
    // to read_page. A lazy canonical Page is indexed directly instead of
    // repeatedly expanding an entire block during a deep current-tree walk.
    // No allocation for canonical reads; bounded exact child-key lookup.
    bool read_query_page(uint32_t slot, GpuPaintArchivePage& output) noexcept;
    void enable_cold_read_diagnostics() noexcept;
    // Bool readers keep their existing contract. A required-read caller may
    // recover the exact failed allocation, never an optional cache fallback.
    void rethrow_read_allocation_failure() const {
        if (m_read_memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope)
            throw SurfacePaintHostMemoryScopeExceeded(m_read_memory_rejection);
        if (m_read_memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::HostBudget)
            throw SurfacePaintHostMemoryExceeded(m_read_memory_rejection);
        if (m_read_allocation_failed) throw std::bad_alloc();
    }
    uint32_t cache_blocks() const noexcept { return m_cache_blocks; }
    // Compile an unchanged canonical root directly into the caller's admitted
    // compact reservation. Physical/cold overrides always keep read_page's
    // precedence and return NotApplicable. Tokens retain exactly one four-word
    // group per canonical Mixed node; no folding or authority mutation occurs.
    // Failed and NotApplicable leave words, token and max_material unchanged.
    GpuPaintCanonicalCompactStatus append_canonical_compact_root(
        const GpuPaintArchiveRoot& root, SurfacePaintHostVector<uint32_t>& words,
        size_t word_limit, uint32_t& token, uint32_t& max_material,
        const std::atomic<bool>& cancelled, const char*& failure_reason) noexcept;
    // Parallel readers own disjoint, pre-admitted, unpublished intervals.
    // No allocation or mutation of the frozen source. Discard all intervals on
    // any non-Complete result; physical/cold providers retain precedence.
    GpuPaintCanonicalCompactStatus emit_canonical_compact_root(
        const GpuPaintArchiveRoot& root, std::array<uint32_t,4>* rows,
        uint32_t group_count, uint32_t base_group, uint32_t& token, uint32_t& max_material,
        const std::atomic<bool>& cancelled, const char*& failure_reason) noexcept;
    uint64_t cache_limit_bytes() const noexcept
    {
        return m_shared_reads ? 0u : uint64_t(m_cache_blocks) *
            (uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage) + 32u);
    }
    struct Stats {
        uint64_t materialized_pages = 0u, cached_pages = 0u;
        uint64_t encoded_blocks = 0u, encode_us = 0u, direct_canonical_pages = 0u;
        uint64_t cold_blocks = 0u, cold_read_us = 0u;
        uint64_t cold_read_bytes = 0u, cold_cached_pages = 0u;
        uint64_t cold_unique_blocks = 0u, cold_reload_blocks = 0u;
        uint64_t cold_unique_read_bytes = 0u, cold_reload_read_bytes = 0u;
        uint64_t cold_read_diagnostic_bytes = 0u;
        bool cold_read_diagnostics_complete = false;
        uint64_t cache_misses = 0u, cache_evictions = 0u, cache_peak_bytes = 0u;
        uint32_t cache_allocated_blocks = 0u, cache_admission_fallbacks = 0u;
        uint64_t failed_blocks = 0u;
        // Exact allocation refusal; checksum/I/O failures remain failed_blocks only.
        uint64_t memory_denied_blocks = 0u, allocation_failed_blocks = 0u;
        uint64_t canonical_compact_roots = 0u, canonical_compact_groups = 0u;
        uint64_t canonical_compact_failed_roots = 0u;
    };
    const Stats& stats() const noexcept { return m_stats; }
private:
    struct Entry {
        uint32_t block = UINT32_MAX;
        uint32_t hash_next = 0u;
        uint64_t used = 0u;
        bool cold = false;
        GpuPaintWorkingPageArchive::Block payload;
    };
    static constexpr uint32_t cache_index_slots = 128u;
    static uint32_t cache_bucket(uint32_t block) noexcept
    {
        return (block ^ (block >> 16u)) & (cache_index_slots - 1u);
    }
    const GpuPaintWorkingPageArchive& m_archive;
    const uint32_t m_cache_blocks;
    // Borrowed per-prepare arena; its owner outlives all participating cursors.
    GpuPaintArchivePrepareReadCache* const m_shared_reads;
    // Fixed buckets index private entries; a hit never scans the 64-block
    // window once per tree node. Zero marks the end of an entry+1 chain.
    std::array<uint32_t, cache_index_slots> m_cache_index{};
    std::array<Entry, compact_cached_blocks> m_cache;
    SurfacePaintHostVector<uint64_t, SurfacePaintHostMemoryKind::Directory> m_cold_read_seen;
    bool m_cache_growth_disabled = false;
    uint64_t m_cache_payload_bytes = 0u;
    uint64_t m_clock = 0u;
    Stats m_stats;
    SurfacePaintHostMemoryRejection m_read_memory_rejection;
    bool m_read_allocation_failed = false;
};

} // namespace Slic3r::GUI
#endif
