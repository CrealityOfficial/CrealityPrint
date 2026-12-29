#include "AdaptivePageFixture.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactGroupDedup.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalRootProjectionCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PageRecoveryPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "page_hover/hierarchy/ProductionContourReference.hpp"
#include "PageSourceBatchRegression.hpp"
#include "DirectPageArchiveRegression.hpp"
#include "DirectPageRegionEditRegression.hpp"
#include "PageFillCommitBudgetRegression.hpp"
#include "FillPageLayoutRegression.hpp"
#include "nanosvg/nanosvg.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <chrono>
#include <thread>
#include <iostream>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
using namespace Slic3r::GUI;
using namespace Slic3r;
static void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
namespace {
enum class DigestFaultMode {
    HostMemory, Allocation, PrivateQuota, Invalid,
    HostThenInvalid, HostThenCancelled, HostThenHost, HostAndCancelled,
    HostThenHostAndCancelled, SharedRemapAllocation, DigestMetadataAllocation
};
struct DigestFaultState {
    DigestFaultMode mode;
    uint32_t target_partition = 0u;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::atomic<uint32_t> injected{0u}, failure_bits{0u};
    std::array<std::atomic<uint32_t>, 2u> entries{}, reports{}, joins{};
    std::atomic<bool> valid{true};
    uint64_t stage_limit = 0u, stage_used = 0u, stage_rejections = 0u;
    uint32_t stage_retries = 0u;

    explicit DigestFaultState(DigestFaultMode selected, uint32_t target = 0u)
        : mode(selected), target_partition(target) {
        for (auto& value : entries) value.store(0u);
        for (auto& value : reports) value.store(0u);
        for (auto& value : joins) value.store(0u);
    }

    [[noreturn]] static void deny_real_host_allocation()
    {
        // Entire fixed limit, not sampled headroom: concurrent retirement must
        // not make this intentionally injected allocator request admissible.
        const uint64_t limit = surface_paint_host_memory().stats().limit_bytes;
        check(limit != 0u && limit <= std::numeric_limits<size_t>::max() - 32u,
            "digest fault requires a fixed finite representable test limit");
        SurfacePaintHostAllocator<uint8_t, SurfacePaintHostMemoryKind::Scratch> allocator;
        auto* unexpected = allocator.allocate(static_cast<size_t>(limit));
        allocator.deallocate(unexpected, static_cast<size_t>(limit));
        throw std::runtime_error("digest fault request escaped the unchanged hard ledger");
    }

    void observe(const GpuPaintArchiveDigestTestEvent& event)
    {
        using Point = GpuPaintArchiveDigestTestPoint;
        if (mode == DigestFaultMode::SharedRemapAllocation ||
            mode == DigestFaultMode::DigestMetadataAllocation) {
            const auto selected = mode == DigestFaultMode::SharedRemapAllocation ?
                Point::SharedRemapAllocation : Point::DigestMetadataAllocation;
            if (event.point != selected) return;
            if (event.attempt == 0u) {
                check(injected.fetch_add(1u) == 0u, "stage fault injected twice");
                const auto memory = surface_paint_host_memory().stats();
                stage_limit = memory.limit_bytes;
                stage_used = memory.used_bytes;
                stage_rejections = surface_paint_host_memory_thread_rejections();
                // Do not throw or allocate here. The next production vector
                // allocation must encounter the real unchanged ledger check.
                surface_paint_host_memory().set_limit(stage_used);
            } else {
                check(event.attempt == 1u && ++stage_retries == 1u &&
                    surface_paint_host_memory_thread_rejections() > stage_rejections &&
                    surface_paint_host_memory().stats().used_bytes < stage_used,
                    "stage retry preceded real denial or optional-owner retirement");
                surface_paint_host_memory().set_limit(stage_limit);
            }
            return;
        }
        if (event.attempt > 1u) { valid.store(false); return; }
        if (event.point == Point::PartitionEntered) {
            entries[event.attempt].fetch_add(1u);
            if (event.attempt == 1u && joins[0].load() != 1u) valid.store(false);
            if (event.attempt == 1u && mode == DigestFaultMode::HostThenCancelled)
                cancel->store(true);
            return;
        }
        if (event.point == Point::PartitionReported) {
            reports[event.attempt].fetch_add(1u);
            failure_bits.fetch_or(1u << static_cast<uint32_t>(event.failure));
            return; // Receipt contract: cannot throw or alter budgets/TLS/archive.
        }
        if (event.point == Point::AttemptJoined) {
            joins[event.attempt].fetch_add(1u);
            if (event.entered_partitions != event.reported_partitions ||
                event.entered_partitions != entries[event.attempt].load() ||
                event.reported_partitions != reports[event.attempt].load()) valid.store(false);
            return;
        }
        if (event.point != Point::RootEvidenceReady) return;
        if (event.attempt == 1u) {
            if (mode == DigestFaultMode::HostThenInvalid) {
                ++injected;
                throw std::runtime_error("injected serial invalid archive");
            }
            if (mode == DigestFaultMode::HostThenHost) { ++injected; deny_real_host_allocation(); }
            if (mode == DigestFaultMode::HostThenHostAndCancelled) {
                cancel->store(true); ++injected; deny_real_host_allocation();
            }
            return;
        }
        if (event.partition != target_partition || injected.fetch_add(1u) != 0u) return;
        switch (mode) {
        case DigestFaultMode::Allocation: throw std::bad_alloc();
        case DigestFaultMode::PrivateQuota: throw SurfacePaintHostMemoryScopeExceeded();
        case DigestFaultMode::Invalid: throw std::runtime_error("injected parallel invalid archive");
        case DigestFaultMode::HostAndCancelled: cancel->store(true); break;
        default: break;
        }
        deny_real_host_allocation();
    }
};
// Installed before async launch, removed only after public prepare has joined.
// The fixture does not run concurrent prepare calls or modify this pointer live.
DigestFaultState* active_digest_fault = nullptr;
struct DigestFaultScope {
    const uint64_t prior_rejections = surface_paint_host_memory_thread_rejections();
    explicit DigestFaultScope(DigestFaultState& state) {
        check(active_digest_fault == nullptr, "nested digest fault fixture");
        active_digest_fault = &state;
    }
    ~DigestFaultScope() {
        active_digest_fault = nullptr;
        surface_paint_host_memory_thread_rejections() = prior_rejections;
    }
};
}
namespace Slic3r::GUI {
void gpu_paint_archive_digest_test_point(const GpuPaintArchiveDigestTestEvent& event)
{
    if (active_digest_fault) active_digest_fault->observe(event);
}
}
#endif

static GpuPaintArchiveNode uniform(uint32_t state) { return {state, 1u, UINT32_MAX, 0u}; }
static GpuPaintArchiveNode branch(uint32_t slot) { return {255u, 3u, slot, 7u}; }
static GpuPaintArchivePage page(uint32_t state)
{
    GpuPaintArchivePage p{};
    for (uint32_t c = 0; c < 4; ++c) {
        const auto n = uniform((state + c) % 6);
        std::copy(n.begin(), n.end(), p.begin() + c * 4);
    }
    p[16] = UINT32_MAX; p[17] = 7; p[18] = 3;
    return p;
}
static std::string leaves(const GpuPaintWorkingPageArchive& a, const GpuPaintArchiveNode& n)
{
    if ((n[1] & 7u) == 1u) return std::to_string(n[0]);
    GpuPaintArchivePage packed;
    check(a.read_page(n[2], packed) && packed[17] == n[3], "unrestorable archived reference");
    const auto* p = &packed;
    std::string result = "[";
    for (uint32_t c = 0; c < 4; ++c)
        result += leaves(a, {(*p)[c*4], (*p)[c*4+1], (*p)[c*4+2], (*p)[c*4+3]});
    return result + "]";
}
static void direct_provider_tag_regression()
{
    namespace regression = direct_page_archive_regression;
    const auto valid = GpuPaintWorkingPageArchive::prepare({}, 2u, 17u,
        {{17u, {0u,1u}, {regression::mixed(17u),regression::leaf(0u)}, {regression::payload(4u)}}});
    check(bool(valid), "reserved-tag direct fixture");
    auto hot = std::make_shared<GpuPaintWorkingPageArchive>(*valid);
    auto block = std::make_shared<GpuPaintWorkingPageArchive::Block>(*hot->blocks.front());
    block->front()[5] = 0x41u; // Active child 1 has material 5 and reserved bit 6.
    hot->blocks[0] = block;
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, cold) &&
        cold.size() == 1u && cold.front()->cold_blocks[0] && !cold.front()->blocks[0],
        "malformed direct fixture needs a real cold provider");
    namespace direct = PageFill::cpu_sparse::direct;
    std::atomic<bool> cancelled{false};
    direct::Stats stats;
    regression::QueryInput original(valid);
    auto previous = direct::query(original, {0u,0u,0u,1u}, 4u, cancelled, stats, 1u);
    check(previous.members.size() == 1u, "reserved-tag previous selection fixture");
    const auto previous_member = previous.members[0];
    const auto previous_contours = previous.contours;
    auto rejects_tag = [&](const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive) {
        regression::QueryInput input(archive);
        try { previous = direct::query(input, {0u,1u,0u,1u}, 5u, cancelled, stats, 1u); }
        catch (const direct::Unsupported& e) {
            return std::string(e.what()) == "direct Page invalid child tag" &&
                previous.members.size() == 1u && previous.members[0] == previous_member &&
                previous.contours == previous_contours;
        }
        return false;
    };
    const bool hot_rejected = rejects_tag(hot);
    const bool cold_rejected = rejects_tag(cold.front());
    check(hot_rejected || cold_rejected, "hot and cold direct decoders both accepted a reserved child tag");
    check(hot_rejected && cold_rejected, "direct provider failed to reject the reserved child tag");
    regression::decoded(valid, {4u,5u,6u,7u});
}

static void adaptive_archive_regression()
{
    const auto snapshot = adaptive_page_fixture();
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "adaptive fixture");
    const auto archive = CanonicalPageSource::create(receipt, 1u, 9u);
    check(bool(archive), "adaptive canonical Page source rejected a nested bisect/trisect tree");
    check(archive->root(0)->node == GpuPaintArchiveNode{255u,27u,9u,1u}, "adaptive root descriptor");
    const auto& root = *archive->root(0);
    const auto block = archive->load_block(0);
    check(block && block->size() == 2u && (*block)[0][1] == 43u &&
        gpu_paint_archive_padding_valid((*block)[0], SurfacePaintSubdivision::Bisect2) &&
        gpu_paint_archive_padding_valid((*block)[1], SurfacePaintSubdivision::Trisect1),
        "adaptive canonical block lost its child descriptor or padding");
    std::atomic<bool> cancel{false};
    const char* reason = nullptr;
    uint32_t token = 0u, material = 0u;
    std::array<std::array<uint32_t,4>,2> rows{};
    GpuPaintArchiveReadCursor reader(*archive);
    check(reader.emit_canonical_compact_root(root, rows.data(), 2u, 0u, token, material, cancel, reason) ==
        GpuPaintCanonicalCompactStatus::Complete && material == 7u &&
        rows[0] == std::array<uint32_t,4>{0x80000001u,4u,0u,0x40000003u} &&
        rows[1] == std::array<uint32_t,4>{5u,6u,7u,0x40000005u}, "adaptive direct compact rows");
    SurfacePaintHostVector<uint32_t> words;
    words.reserve(8u);
    check(reader.append_canonical_compact_root(root, words, 8u, token, material, cancel, reason) ==
        GpuPaintCanonicalCompactStatus::Complete && std::equal(rows[0].begin(), rows[0].end(), words.begin()) &&
        std::equal(rows[1].begin(), rows[1].end(), words.begin()+4), "adaptive append compact rows");
    GpuPaintCompactGroupDedup dedup;
    check(dedup.initialize(32u) && dedup.seed_groups(words, cancel) == GpuPaintCompactGroupDedup::Result::Complete &&
        dedup.compact_root(words, 0u, token, cancel) == GpuPaintCompactGroupDedup::Result::Complete,
        "adaptive compact relocation");
    for (auto row : {std::array<uint32_t,4>{1,2,1,0x40000001u},
                     std::array<uint32_t,4>{1,2,0,0x40000007u},
                     std::array<uint32_t,4>{1,2,0,0x40000101u},
                     std::array<uint32_t,4>{1,0x40000001u,0,0x40000001u}}) {
        auto retained = SurfacePaintSubdivision::Trisect1;
        check(!gpu_paint_compact_row_subdivision(row.data(), retained) &&
            retained == SurfacePaintSubdivision::Trisect1, "accepted malformed compact row");
    }
    {
        const auto siblings = adaptive_sibling_fixture();
        SurfacePaintSparseStructuralSnapshotReceipt verified;
        check(SurfacePaintSparseStructuralSnapshotReceipt::validate(siblings, verified), "adaptive siblings fixture");
        const auto grouped = CanonicalPageSource::create(verified, 1u, 9u);
        check(grouped && grouped->canonical_source->page_count() == 5u, "physical sibling census");
        const auto all = grouped->load_block(0u);
        GpuPaintArchiveReadCursor cursor(*grouped);
        for (unsigned index=1; index<=4; ++index) {
            const auto split = siblings.nodes[index].subdivision;
            GpuPaintArchivePage individual;
            check(all && cursor.read_query_page(9u+index, individual) && individual == (*all)[index] &&
                gpu_paint_archive_padding_valid(individual, split), "adaptive mid-level child cursor");
            for (unsigned c=0; c<surface_paint_subdivision_child_count(split); ++c)
                check(individual[4u*c] == index+4u*c, "adaptive sibling ordinal mapping");
        }
    }
    // Build a real checkpoint, scatter its materialized pages to cold storage,
    // then recover through the Page-authority consumer and compare full geometry.
    const auto origin = CanonicalPageSource::create_default(1u, snapshot.default_state, 9u);
    GpuPaintArchiveInput input{9u, {0u}, {root.node}, {(*block)[0], (*block)[1]}};
    const auto hot = GpuPaintWorkingPageArchive::prepare(origin, 1u, 9u, {input});
    check(hot && hot->root(0)->logical_digest == root.logical_digest, "adaptive checkpoint identity");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, cold) && cold.size() == 1u &&
        cold[0]->cold_blocks[0] && !cold[0]->blocks[0], "adaptive cold checkpoint");
    GpuPaintCanonicalPageReceipt page_receipt;
    check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(cold[0],
        {1u,1u,2u,1u}, 1u, snapshot.default_state, 1u, 1u, origin->page_semantic_tree->identity,
        GpuPaintCanonicalPageAuthorityOperation::Brush, page_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
        "adaptive cold receipt");
    SurfacePaintSparseStructuralStore store;
    check(page_receipt.materialize_store(16u, store) && store.snapshot_receipt().snapshot() == snapshot &&
        store.identity() == receipt.identity(), "adaptive cold projection changed geometry");
    auto rotated = input;
    rotated.roots.front()[1] = 11u;
    const auto different = GpuPaintWorkingPageArchive::prepare(origin, 1u, 9u, {rotated});
    check(different && different->root(0)->logical_digest.structure_hash != root.logical_digest.structure_hash &&
        different->root(0)->logical_digest.visible_hash != root.logical_digest.visible_hash,
        "orientation-only change deduplicated");
    for (unsigned fault = 0; fault < 3; ++fault) {
        auto corrupt = input;
        if (fault == 0) corrupt.pages[0][8] = 3u; // nonzero inactive state
        if (fault == 1) corrupt.pages[0][5] |= 8u; // uniform descriptor
        if (fault == 2) corrupt.roots[0][1] = 59u; // descriptor 7
        check(!GpuPaintWorkingPageArchive::prepare(origin, 1u, 9u, {corrupt}) &&
            store.snapshot_receipt().snapshot() == snapshot, "adaptive checkpoint accepted corrupt input");
    }
    auto fold = input;
    fold.pages.resize(1);
    for (unsigned c = 0u; c < 2; ++c) {
        const auto leaf = uniform(7u);
        std::copy(leaf.begin(), leaf.end(), fold.pages[0].begin()+4u*c);
    }
    const auto folded = GpuPaintWorkingPageArchive::prepare(origin, 1u, 9u, {fold});
    auto expected = gpu_paint_begin_canonical_root_digest();
    gpu_paint_append_canonical_root_digest(expected, 0u, 0u, 0u, 1u, 7u);
    check(folded && folded->root(0u)->logical_digest == expected, "inactive padding prevented uniform fold");

    // The same physical page can be referred to with a different parent rotation.
    const SurfacePaintRevision revision{1u,1u,1u,0u};
    auto baseline = std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, receipt, revision,
        receipt.identity(), 1u, snapshot.default_state, *baseline), "adaptive Page baseline");
    GpuPaintCanonicalStoreOwner owner;
    GpuPaintCanonicalStoreShadowReport report;
    check(owner.seed_store_projection(baseline, revision, receipt.identity(), receipt.hierarchy_shared(), 8u, report) ==
        GpuPaintCanonicalStoreShadowStatus::Seeded, "adaptive Page source owner");
    indexed_triangle_set mesh;
    mesh.vertices = {{0.f,0.f,0.f},{1.f,0.f,0.f},{0.f,1.f,0.f}};
    mesh.indices = {{0,1,2}};
    SurfacePaintFacetTopology topology;
    PaintTopologyBuildReport topology_report;
    check(surface_paint_build_facet_topology(mesh, topology, topology_report) == PaintTopologyBuildResult::Success,
        "adaptive Page source topology");
    SurfacePaintHostMemoryScope scope(PageFill::cpu_sparse::PageSource::host_limit_bytes);
    PageFill::cpu_sparse::PageSource source(owner, topology, nullptr, nullptr, nullptr, 32u, 256u, true, 1u, false);
    const auto first = source.root_token(0u);
    const auto second = source.node_token(rotated.roots.front());
    check(first != second && first == source.node_token(root.node) &&
        source.children(first & 0x7fffffffu)[3] == 0x40000003u &&
        source.children(second & 0x7fffffffu)[3] == 0x40000001u, "Page handle discarded parent rotation");

}

static void canonical_source_regression()
{
    // One root spans 22 physical blocks. Block-sized reads must not rescan or
    // flatten this whole tree, and evicting a CPU cache entry must not revoke
    // an already returned shared block owner.
    constexpr uint16_t depth = 9u;
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    uint32_t level_nodes = 1u, mixed_pages = 0u;
    for (uint16_t level = 0u; level <= depth; ++level) {
        for (uint32_t path = 0u; path < level_nodes; ++path) {
            SurfacePaintHierarchyNodeSnapshot node;
            node.key = {0u, level, path};
            node.kind = level == depth ? SurfacePaintHierarchyNodeKind::Uniform : SurfacePaintHierarchyNodeKind::Mixed;
            node.state = level == depth ? SurfacePaintState(1u + ((path >> (2u * (depth - 1u))) & 1u)) : SurfacePaintState::Invalid;
            nodes.push_back(node);
        }
        if (level != depth) mixed_pages += level_nodes;
        level_nodes *= 4u;
    }
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "canonical page receipt");
    auto archive = CanonicalPageSource::create(receipt, 2u);
    check(archive && archive->canonical_source->matches_archive(*archive) && archive->host_bytes == 0u &&
        archive->blocks.size() > CanonicalPageSource::cached_blocks && !archive->blocks[0], "canonical source must stay lazy");
    check(archive->root(0)->blocks->size() == archive->blocks.size(), "large root needs its full exact block dependency set");
    // The direct display compiler uses the same physical group count and
    // canonical child identities, but never encodes a Page block or allocates
    // another node index. A prefix exercises relocation into an existing
    // compact reservation rather than only the first root at group zero.
    SurfacePaintHostVector<uint32_t> compact_words(4u, 64u);
    const size_t compact_limit = size_t(mixed_pages) * 4u + compact_words.size();
    compact_words.reserve(compact_limit);
    std::atomic<bool> compact_cancelled{false};
    uint32_t compact_token = 17u, compact_material = 0u;
    const char* compact_failure = "none";
    GpuPaintArchiveReadCursor direct_reader(*archive);
    const auto before_direct = surface_paint_host_memory().stats().used_bytes;
    check(direct_reader.append_canonical_compact_root(*archive->root(0u), compact_words,
        compact_limit, compact_token, compact_material, compact_cancelled, compact_failure) ==
            GpuPaintCanonicalCompactStatus::Complete &&
        compact_token == (0x80000000u | 1u) && compact_material == 2u &&
        compact_words.size() == compact_limit && compact_words[0] == 64u &&
        direct_reader.stats().canonical_compact_groups == mixed_pages &&
        direct_reader.stats().canonical_compact_roots == 1u &&
        direct_reader.stats().encoded_blocks == 0u && direct_reader.stats().cache_peak_bytes == 0u &&
        surface_paint_host_memory().stats().used_bytes == before_direct,
        "direct canonical compact changed group count or allocated an encoder cache");
    const auto retained = archive->load_block(0u);
    check(retained && retained->size() == kGpuPaintArchivePagesPerBlock, "load first canonical block");
    // For a complete quadtree canonical Mixed pages are breadth-first. Every
    // parent at a level has child ordinal c in the next level's c-sized group.
    for (uint32_t b = static_cast<uint32_t>(archive->blocks.size()); b-- != 0u;) {
        const auto block = archive->load_block(b);
        check(bool(block), "load cold canonical block");
        for (uint32_t i = 0u; i < block->size(); ++i) {
            const uint32_t ordinal = b * kGpuPaintArchivePagesPerBlock + i;
            uint32_t first = 0u, count = 1u;
            uint16_t level = 0u;
            while (ordinal >= first + count) { first += count; count *= 4u; ++level; }
            const uint32_t path = ordinal - first;
            const auto& page = (*block)[i];
            for (uint32_t c = 0u; c < 4u; ++c) {
                const auto expected = level + 1u == depth ? uniform(1u + (c & 1u)) :
                    GpuPaintArchiveNode{255u, 3u, 1u + first + count + c * count + path, 1u};
                check(std::equal(expected.begin(), expected.end(), page.begin() + c * 4u), "canonical page child order or ordinal changed");
                const uint32_t expected_token = (expected[1] & 7u) == 1u ? expected[0] :
                    (0x80000000u | expected[2]); // source capacity and compact prefix are both one group.
                check(compact_words[4u + size_t(ordinal) * 4u + c] == expected_token,
                    "direct canonical compact differs from independently encoded Page children");
            }
            check(page[16] == UINT32_MAX && page[17] == 1u && page[18] == 3u && page[19] == 0u,
                "canonical page pool metadata");
        }
    }
    // A boundary can lower the ledger below retained usage while another
    // consumer still holds a block. Streaming must recycle exclusive slots,
    // including a short tail followed by a full block, without allocating or
    // changing the immutable payload retained by that consumer.
    const std::vector<GpuPaintArchivePage> retained_copy(retained->begin(), retained->end());
    {
        const auto memory = surface_paint_host_memory().stats();
        struct RestoreLimit {
            uint64_t value;
            ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
        } restore{memory.limit_bytes};
        surface_paint_host_memory().set_limit(memory.used_bytes - 1u);
        for (uint32_t pass = 0u; pass < 2u; ++pass)
            for (uint32_t b = 0u; b < archive->blocks.size(); ++b) {
                const auto block = archive->load_block(b);
                check(bool(block), "canonical streaming allocated under a clamped ledger");
                check(surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                    "canonical streaming changed retained payload capacity");
            }
        check(std::equal(retained_copy.begin(), retained_copy.end(), retained->begin()),
            "recycling mutated a block still owned by another consumer");
    }
    check((*retained)[0][0] == 255u, "eviction invalidated a retained block");
    check(archive->page_capacity() >= mixed_pages && !archive->page(1u), "lazy backing escaped through a dangling page pointer");
    GpuPaintWorkingPageArchive copy = *archive;
    check(!archive->canonical_source->matches_archive(copy), "copied directory cannot claim canonical receipt ownership");
    {
        SurfacePaintHostVector<uint32_t> rejected(4u, 19u);
        rejected.reserve(compact_limit);
        uint32_t token = 23u, material = 7u;
        const auto unchanged = [&] {
            return rejected.size() == 4u && rejected[0] == 19u && token == 23u && material == 7u;
        };
        check(direct_reader.append_canonical_compact_root(*archive->root(0u), rejected,
            compact_limit - 1u, token, material, compact_cancelled, compact_failure) ==
                GpuPaintCanonicalCompactStatus::Failed && unchanged(),
            "direct compact exceeded its exact physical reservation");
        compact_cancelled.store(true);
        check(direct_reader.append_canonical_compact_root(*archive->root(0u), rejected,
            compact_limit, token, material, compact_cancelled, compact_failure) ==
                GpuPaintCanonicalCompactStatus::Failed && unchanged(),
            "cancelled direct compact changed output");
        compact_cancelled.store(false);
        auto stale = *archive->root(0u);
        ++stale.node[3];
        check(direct_reader.append_canonical_compact_root(stale, rejected, compact_limit,
            token, material, compact_cancelled, compact_failure) ==
                GpuPaintCanonicalCompactStatus::Failed && unchanged(),
            "direct compact ignored canonical generation");
        copy.blocks[0u] = retained;
        GpuPaintArchiveReadCursor materialized_reader(copy);
        check(materialized_reader.append_canonical_compact_root(*copy.root(0u), rejected,
            compact_limit, token, material, compact_cancelled, compact_failure) ==
                GpuPaintCanonicalCompactStatus::NotApplicable && unchanged(),
            "direct compact bypassed a materialized override");
        copy.blocks[0u].reset();
        copy.canonical_live_blocks[0u] = 0u;
        GpuPaintArchiveReadCursor retired_compact_reader(copy);
        check(retired_compact_reader.append_canonical_compact_root(*copy.root(0u), rejected,
            compact_limit, token, material, compact_cancelled, compact_failure) ==
                GpuPaintCanonicalCompactStatus::NotApplicable && unchanged(),
            "direct compact resurrected a retired canonical block");
    }

    // A background cursor must survive foreground cache churn, keep exact
    // child order/generations, and remain bounded when physical pages are lazy.
    {
        const auto before_private_cache = surface_paint_host_memory().stats().used_bytes;
        GpuPaintArchiveReadCursor reader(*archive);
        GpuPaintArchivePage output{};
        check(reader.read_page(1u, output) && output == (*retained)[0], "private reader first page");
        for (uint32_t b = 1u; b < archive->blocks.size(); ++b)
            check(bool(archive->load_block(b)), "foreground cache churn");
        check(reader.read_page(1u, output) && output == (*retained)[0] &&
            reader.stats().encoded_blocks == 1u && reader.stats().cached_pages == 1u,
            "foreground streaming evicted the private reader block");
        for (uint32_t b = 0u; b < GpuPaintArchiveReadCursor::cached_blocks; ++b)
            check(reader.read_page(1u + b * kGpuPaintArchivePagesPerBlock, output), "warm private cache");
        check(surface_paint_host_memory().stats().used_bytes <= before_private_cache +
            GpuPaintArchiveReadCursor::max_cache_bytes, "private reader exceeded its admitted byte bound");
        const auto memory = surface_paint_host_memory().stats();
        struct RestoreLimit {
            uint64_t value;
            ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
        } restore{memory.limit_bytes};
        surface_paint_host_memory().set_limit(memory.used_bytes - 1u);
        for (uint32_t b = uint32_t(archive->blocks.size()); b-- != 0u;) {
            const auto expected = archive->load_block(b);
            check(expected && reader.read_page(1u + b * kGpuPaintArchivePagesPerBlock, output) &&
                output == expected->front(), "private reader recycling changed Page values");
            check(surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                "private read cache grew under a clamped ledger");
        }
        check(!reader.read_page(0u, output) && !reader.read_page(1u + mixed_pages, output),
            "private reader accepted source range or tail padding");
        GpuPaintArchiveReadCursor denied(*archive);
        check(!denied.read_page(1u, output), "cold private reader ignored host admission");
    }
    // #19295: a DFS visits the same 22 level-ordered blocks over and over.
    // One admitted slot must serve hits and retain the exact tail boundary
    // while scattered misses avoid repeatedly expanding 4096 unused pages.
    {
        GpuPaintArchiveReadCursor reader(*archive, 1u);
        GpuPaintArchivePage output{};
        const auto start = reader.stats().encoded_blocks;
        check(reader.read_projection_page(1u, output, start) && output == retained->front(),
            "projection did not admit the first lazy block");
        const auto tail = archive->load_block(uint32_t(archive->blocks.size() - 1u));
        check(tail && reader.read_projection_page(mixed_pages, output, start) && output == tail->back() &&
            !reader.read_projection_page(1u + mixed_pages, output, start) && output == tail->back(),
            "direct projection changed the canonical tail or accepted padding");
        check(reader.read_projection_page(1u, output, start) && output == retained->front() &&
            reader.stats().cached_pages == 1u && reader.stats().direct_canonical_pages == 1u &&
            reader.stats().encoded_blocks == 1u && reader.stats().cache_evictions == 0u,
            "scattered root projection evicted its admitted block");
        const auto next = reader.stats().encoded_blocks;
        check(reader.read_projection_page(mixed_pages, output, next) && output == tail->back() &&
            reader.stats().encoded_blocks == 2u && reader.stats().cache_evictions == 1u,
            "next root did not get a fresh private window");
    }
    // A scoped projection must neither release old shared-cache allocations nor
    // count private encoded blocks as retained Store capacity.
    {
        GpuPaintCanonicalPageReceipt page_receipt;
        const SurfacePaintRevision revision{1u, 1u, 1u, 1u};
        check(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, receipt,
            revision, receipt.identity(), 2u, SurfacePaintState::Unpainted, page_receipt),
            "lazy Page projection receipt");
        const auto root_cache = archive->canonical_source->root_projection_cache();
        check(bool(root_cache), "scoped root cache admission");
        root_cache->clear();
        const auto cached_before = root_cache->retained_bytes();
        const auto before_projection = surface_paint_host_memory().stats().used_bytes;
        std::optional<SurfacePaintSparseStructuralStore> private_projection;
        uint64_t retained_host_bytes = 0u;
        {
            SurfacePaintHostMemoryScope projection_scope(64u << 20u);
            private_projection.emplace();
            GpuPaintPageMaterializationReport report;
            check(page_receipt.materialize_store(snapshot.nodes.size(), *private_projection,
                nullptr, 512u * 1024u, &report, true) &&
                report.semantic_verified && report.failure == GpuPaintPageMaterializationFailure::None,
                "private lazy projection lost the exact Page proof");
            check(report.private_reader_used && report.reader_encoded_blocks > 0u &&
                report.reader_encoded_blocks <= report.reader_cache_selected_blocks &&
                report.reader_cache_misses > report.reader_encoded_blocks && report.reader_cache_evictions == 0u &&
                report.reader_failed_blocks == 0u &&
                report.reader_cache_limit_bytes == GpuPaintArchiveReadCursor::max_cache_bytes &&
                report.reader_cache_peak_bytes <= report.reader_cache_limit_bytes,
                "private lazy projection lost its bounded reader diagnostics");
            retained_host_bytes = projection_scope.used_bytes;
            check(projection_scope.valid && retained_host_bytes > 0u &&
                surface_paint_host_memory().stats().used_bytes == before_projection + retained_host_bytes +
                    (root_cache->retained_bytes() - cached_before) &&
                projection_scope.peak_bytes >= retained_host_bytes,
                "private lazy reads corrupted scope ownership or retained shared-cache allocations");
            projection_scope.close();
        }
        check(private_projection->revision() == revision &&
            private_projection->identity() == receipt.identity() &&
            private_projection->snapshot_receipt().snapshot() == receipt.snapshot(),
            "private lazy projection changed complete Store identity");
        private_projection.reset();
        page_receipt = {}; // Release its exact immutable full-projection receipt cache.
        root_cache->clear(); // Root fragments have a separate aggregate budget.
        check(surface_paint_host_memory().stats().used_bytes == before_projection &&
            std::equal(retained_copy.begin(), retained_copy.end(), retained->begin()),
            "scoped projection retained a temporary cache or changed a foreground Page lease");
    }
    // Exercise the packed Page Final route independently of Store projection.
    // A small window must produce byte-identical output to one fitting the
    // entire root, without sharing optional artifacts between the two reads.
    {
        GpuPaintCanonicalPageReceipt value;
        check(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, receipt,
            {1u, 1u, 1u, 1u}, receipt.identity(), 2u, SurfacePaintState::Unpainted, value),
            "packed lazy Page projection receipt");
        GpuPaintPageCompatibilityArtifactOptions options;
        options.retain_artifacts = false;
        GpuPaintPageCompatibilityArtifactReport full, limited;
        SurfacePaintSparseStructuralIdentity expected, actual;
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> reference, result;
        const auto budget = SurfacePaintCompatibilityBudget::unlimited();
        check(value.materialize_compatibility_data(budget, reference, expected, full, nullptr, nullptr, options) &&
            expected == receipt.identity() && full.reader_cache_selected_blocks >= archive->blocks.size() &&
            full.reader_cache_misses == archive->blocks.size(), "full-window packed canonical reference");
        options.reader_cache_blocks = 2u;
        check(value.materialize_compatibility_data(budget, result, actual, limited, nullptr, nullptr, options) &&
            reference && result && actual == expected && result->data() == reference->data() &&
            limited.compact_projected_roots == 1u && limited.reader_cache_selected_blocks == 2u &&
            limited.reader_cache_misses > archive->blocks.size() && limited.reader_cache_evictions == 0u &&
            limited.scope_valid && limited.scratch_peak_bytes <= options.scratch_limit_bytes,
            "bounded scattered projection changed packed data or repeatedly evicted whole blocks");
    }
    const auto before_readers = surface_paint_host_memory().stats().used_bytes;
    {
        auto background = std::async(std::launch::async, [archive, depth]() {
            GpuPaintArchiveReadCursor reader(*archive);
            GpuPaintArchivePage output;
            for (uint32_t b = uint32_t(archive->blocks.size()); b-- != 0u;)
                for (uint32_t i : {0u, 1u, 100u}) {
                    const uint32_t ordinal = b * kGpuPaintArchivePagesPerBlock + i;
                    uint32_t first = 0u, count = 1u;
                    uint16_t level = 0u;
                    while (ordinal >= first + count) { first += count; count *= 4u; ++level; }
                    check(reader.read_page(1u + ordinal, output), "concurrent private Page read");
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        const auto expected = level + 1u == depth ? uniform(1u + (c & 1u)) :
                            GpuPaintArchiveNode{255u, 3u, 1u + first + count + c * count + ordinal - first, 1u};
                        check(std::equal(expected.begin(), expected.end(), output.begin() + c * 4u),
                            "concurrent encoder changed child address/state");
                    }
                }
        });
        for (uint32_t pass = 0u; pass < 2u; ++pass)
            for (uint32_t b = 0u; b < archive->blocks.size(); ++b)
                check(bool(archive->load_block(b)), "foreground concurrent Page read");
        background.get();
    }
    check(surface_paint_host_memory().stats().used_bytes == before_readers,
        "private reader cache survived its worker");

    // A single live lazy block can temporarily lose its old root reference
    // while prepare rebuilds the NEW root's dependencies. It remains readable
    // until the new root's exact transitive block set has been established.
    SurfacePaintHierarchySnapshot small;
    nodes.clear();
    auto root = surface_paint_root_cell_key(0u);
    nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (uint32_t c = 0u; c < 4u; ++c) {
        SurfacePaintCellKey child;
        check(surface_paint_child_cell_key(root, SurfacePaintChild(c), child), "small canonical child key");
        nodes.push_back({child, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(c + 1u)});
    }
    small.nodes.assign(nodes.begin(), nodes.end());
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(small, receipt), "small canonical receipt");
    auto base = CanonicalPageSource::create(receipt, 2u);
    check(base && base->canonical_replaced_roots.empty(), "small canonical archive provenance");
    auto untouched = GpuPaintWorkingPageArchive::prepare(base, 2u, 1u,
        {{1u + base->page_capacity(), {1u}, {uniform(2u)}, {}}});
    check(untouched && untouched->canonical_replaced_roots.size() == 1u &&
        untouched->canonical_replaced_roots[0] == untouched->root_offset(1u),
        "unrelated delta lost cached canonical-root provenance");
    GpuPaintArchiveInput delta{1u + base->page_capacity(), {0u}, {}, {page(0u)}};
    delta.roots = {branch(delta.base_page_capacity)};
    std::copy(base->root(0u)->node.begin(), base->root(0u)->node.end(), delta.pages[0].begin());
    auto next = GpuPaintWorkingPageArchive::prepare(base, 2u, 1u, {delta});
    check(next && next->canonical_replaced_roots.size() == 1u &&
        next->canonical_replaced_roots[0] == next->root_offset(0u) && base->canonical_replaced_roots.empty() &&
        next->blocks.size() == 2u && next->has_block(0u) && !next->blocks[0] &&
        leaves(*next, next->root(0u)->node) == "[[1234]123]", "archive mistook live lazy block for reusable storage");
    {
        GpuPaintArchiveReadCursor reader(*next);
        for (uint32_t slot : {base->root(0u)->node[2], next->root(0u)->node[2]}) {
            GpuPaintArchivePage expected, actual;
            check(next->read_page(slot, expected) && reader.read_page(slot, actual) && expected == actual,
                "private cursor lost mixed lazy/materialized successor precedence");
        }
        check(reader.stats().materialized_pages != 0u && reader.stats().encoded_blocks != 0u,
            "successor reader did not cover both storage kinds");
    }
    auto erased = GpuPaintWorkingPageArchive::prepare(next, 2u, 1u,
        {{1u + next->page_capacity(), {0u}, {uniform(0u)}, {}}});
    check(erased && !erased->has_page_payload() && !erased->has_block(0u) && !erased->load_block(0u) &&
        erased->canonical_replaced_roots.size() == 1u &&
        leaves(*base, base->root(0u)->node) == "[1234]", "canonical retirement changed an older publication");
    GpuPaintArchiveReadCursor retired_reader(*erased);
    GpuPaintArchivePage absent;
    check(!retired_reader.read_page(base->root(0u)->node[2], absent),
        "private reader resurrected a retired canonical block");
}
static void irregular_canonical_compact_regression()
{
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    const auto append = [&](const auto& self, SurfacePaintCellKey key) -> void {
        const bool split = key.level == 0u ||
            (key.level < 5u && (key.child_path + key.facet_id) % 3u == 0u);
        nodes.push_back({key, split ? SurfacePaintHierarchyNodeKind::Mixed :
            SurfacePaintHierarchyNodeKind::Uniform,
            split ? SurfacePaintState::Invalid : SurfacePaintState(
                (key.child_path + key.facet_id) % 65u)});
        if (!split) return;
        for (uint32_t child = 0u; child < 4u; ++child) {
            SurfacePaintCellKey next;
            check(surface_paint_child_cell_key(key, SurfacePaintChild(child), next),
                "irregular compact child key");
            self(self, next);
        }
    };
    for (uint32_t facet : {0u, 2u, 7u}) append(append, surface_paint_root_cell_key(facet));
    std::sort(nodes.begin(), nodes.end(), [](const auto& lhs, const auto& rhs) { return lhs.key < rhs.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt),
        "irregular compact snapshot receipt");
    const auto archive = CanonicalPageSource::create(receipt, 8u, 9u);
    check(bool(archive), "irregular compact source");
    const size_t groups = size_t(std::count_if(nodes.begin(), nodes.end(), [](const auto& node) {
        return node.kind == SurfacePaintHierarchyNodeKind::Mixed;
    }));
    SurfacePaintHostVector<uint32_t> words;
    words.reserve(groups * 4u);
    GpuPaintArchiveReadCursor reader(*archive);
    std::atomic<bool> cancelled{false};
    uint32_t material = 0u;
    const char* failure = "none";
    const auto compact_leaves = [&](const auto& self, uint32_t token, uint16_t depth) -> std::string {
        if ((token & 0x80000000u) == 0u) {
            check(token <= 64u, "invalid compact material token");
            return std::to_string(token);
        }
        const size_t index = size_t(token & 0x7fffffffu) * 4u;
        check(depth < kSurfacePaintMaxLevel && index + 4u <= words.size(),
            "compact token escaped compiled tree");
        std::string result = "[";
        for (uint32_t child = 0u; child < 4u; ++child)
            result += self(self, words[index + child], uint16_t(depth + 1u));
        return result + "]";
    };
    for (size_t index = 0u; index < archive->roots.size(); ++index) {
        const auto& root = archive->roots[index];
        const auto begin = uint32_t(words.size()/4u);
        uint32_t token = UINT32_MAX;
        check(reader.append_canonical_compact_root(root, words, groups * 4u, token,
            material, cancelled, failure) == GpuPaintCanonicalCompactStatus::Complete &&
            compact_leaves(compact_leaves, token, 0u) == leaves(*archive, root.node),
            "direct compact changed sparse-level child order or cross-root relocation");
        const auto count = uint32_t(words.size()/4u)-begin;
        SurfacePaintHostVector<std::array<uint32_t,4>> rows(count+1u);
        rows.back()={17u,18u,19u,20u};
        GpuPaintArchiveReadCursor span_reader(*archive);
        uint32_t span_token=0u,span_material=0u;
        check(span_reader.emit_canonical_compact_root(root,rows.data(),count,begin,span_token,
            span_material,cancelled,failure)==GpuPaintCanonicalCompactStatus::Complete && span_token==token,
            "parallel canonical span decoder rejected a valid root");
        for(uint32_t g=0;g<count;++g)for(uint32_t c=0;c<4u;++c)
            check(rows[g][c]==words[(begin+g)*4u+c],"span decode changed canonical token/relocation");
        check(rows.back()==std::array<uint32_t,4>{17u,18u,19u,20u},"span decoder escaped its admitted interval");
        cancelled=true;
        check(span_reader.emit_canonical_compact_root(root,rows.data(),count,begin,span_token,
            span_material,cancelled,failure)!=GpuPaintCanonicalCompactStatus::Complete,
            "span decoder ignored cancellation");
        cancelled=false;
        check(span_reader.emit_canonical_compact_root(root,rows.data(),count-1u,begin,span_token,
            span_material,cancelled,failure)!=GpuPaintCanonicalCompactStatus::Complete,
            "span decoder accepted an incomplete allocation");
    }
    check(words.size() == groups * 4u && reader.stats().canonical_compact_groups == groups &&
        reader.stats().canonical_compact_roots == 3u && reader.stats().encoded_blocks == 0u,
        "irregular compact changed exact physical reservation");
}

static void parallel_stable_window_regression()
{
    constexpr uint32_t count = 6000u, source_pages = 32u, first_count = 3001u;
    auto baseline = CanonicalPageSource::create_default(count, SurfacePaintState(0u), source_pages);
    check(baseline && baseline->page_semantic_tree, "missing semantic baseline");
    const uint32_t base = source_pages + baseline->page_capacity();
    const auto make_input = [&](uint32_t begin, uint32_t end) {
        GpuPaintArchiveInput input;
        input.base_page_capacity = base + begin;
        for (uint32_t i = begin; i < end; ++i) {
            input.facets.push_back(i);
            input.roots.push_back(branch(base + i));
            auto value = page(i % 6u);
            // Exercise canonical uniform-child folding as well as mixed roots.
            if (i % 7u == 0u)
                for (uint32_t c = 0u; c < 4u; ++c) value[c * 4u] = 2u;
            input.pages.push_back(value);
        }
        return input;
    };
    GpuPaintArchivePrepareOptions serial_options;
    serial_options.max_workers = 1u;
    auto reference = GpuPaintWorkingPageArchive::prepare(baseline, count, source_pages,
        {make_input(0u, count)}, serial_options);
    GpuPaintArchivePrepareOptions parallel_options;
    parallel_options.stable_page_addresses = true;
    parallel_options.max_workers = 4u;
    auto prefix = GpuPaintWorkingPageArchive::prepare(baseline, count, source_pages,
        {make_input(0u, first_count)}, parallel_options);
    check(reference && prefix, "serial or parallel archive construction failed");
    const auto retained_block = prefix->blocks[(base - source_pages) / kGpuPaintArchivePagesPerBlock];
    parallel_options.accumulate_changed_roots = true;
    auto joined = GpuPaintWorkingPageArchive::prepare(prefix, count, source_pages,
        {make_input(first_count, count)}, parallel_options);
    check(joined && joined->checkpoint_base.lock() == baseline &&
        joined->checkpoint_changed_root_indices.size() == count &&
        joined->appended_page_count == count &&
        joined->page_semantic_tree->identity == reference->page_semantic_tree->identity,
        "parallel window join lost its GPU ancestor, manifest or semantic identity");
    check(prefix->roots.size() == first_count && prefix->root(first_count) == nullptr &&
        retained_block->size() == first_count && baseline->roots.empty(),
        "partial block append mutated an immutable prefix or baseline");
    for (uint32_t i = 0u; i < count; ++i) {
        check(joined->root(i)->logical_digest == reference->root(i)->logical_digest &&
            leaves(*joined, joined->root(i)->node) == leaves(*reference, reference->root(i)->node),
            "parallel stable archive differs from serial packed reference");
    }
    auto malformed = make_input(first_count, count);
    malformed.roots[1][3] = 999u;
    check(!GpuPaintWorkingPageArchive::prepare(prefix, count, source_pages,
        {std::move(malformed)}, parallel_options), "parallel worker accepted stale generation");
    malformed = make_input(first_count, count);
    std::copy(malformed.roots[0].begin(), malformed.roots[0].end(), malformed.pages[0].begin());
    check(!GpuPaintWorkingPageArchive::prepare(prefix, count, source_pages,
        {std::move(malformed)}, parallel_options), "stable archive accepted a cycle");
    auto cancel = std::make_shared<std::atomic<bool>>(true);
    parallel_options.cancel = cancel;
    check(!GpuPaintWorkingPageArchive::prepare(prefix, count, source_pages,
        {make_input(first_count, count)}, parallel_options) &&
        prefix->roots.size() == first_count && joined->roots.size() == count,
        "cancellation published or damaged an immutable archive");
}

static void few_root_digest_parallel_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t facets = 4u, source = 32u, depth = 8u;
        constexpr uint32_t pages_per_root = (uint32_t(1u) << (2u * depth)) / 3u;
        static_assert(pages_per_root * facets > 65536u);
        const auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source);
        check(bool(origin), "few-root digest origin");
        const auto make_input = [&](uint32_t base, const GpuPaintArchiveNode* inherited = nullptr) {
            GpuPaintArchiveInput input;
            input.base_page_capacity = base;
            input.pages.resize(size_t(pages_per_root) * facets);
            for (uint32_t facet = 0u; facet < facets; ++facet) {
                const uint32_t offset = facet * pages_per_root;
                input.facets.push_back(facet);
                input.roots.push_back(branch(base + offset));
                uint32_t level_begin = 0u, level_count = 1u;
                for (uint32_t level = 0u; level < depth; ++level) {
                    const uint32_t next_begin = level_begin + level_count;
                    for (uint32_t i = 0u; i < level_count; ++i) {
                        auto value = page((facet + i) % 6u);
                        if (level + 1u < depth) {
                            for (uint32_t c = 0u; c < 4u; ++c) {
                                const auto node = branch(base + offset + next_begin + i * 4u + c);
                                std::copy(node.begin(), node.end(), value.begin() + c * 4u);
                            }
                        } else if (i == 0u && inherited) {
                            // Every new root shares one immutable old subtree.
                            std::copy(inherited->begin(), inherited->end(), value.begin());
                        } else if (i % 7u == 0u) {
                            for (uint32_t c = 0u; c < 4u; ++c) value[c * 4u] = 2u;
                        }
                        input.pages[offset + level_begin + i] = value;
                    }
                    level_begin = next_begin; level_count *= 4u;
                }
            }
            return input;
        };
        const auto identical = [](const GpuPaintWorkingPageArchive& a,
                                  const GpuPaintWorkingPageArchive& b) {
            check(a.source_root_count == b.source_root_count &&
                a.source_page_capacity == b.source_page_capacity && a.revision == b.revision &&
                a.stable_page_end == b.stable_page_end && a.roots.size() == b.roots.size() &&
                a.blocks.size() == b.blocks.size() && a.host_bytes == b.host_bytes &&
                a.appended_page_count == b.appended_page_count &&
                a.compacted_inherited_pages == b.compacted_inherited_pages &&
                a.checkpoint_changed_root_indices == b.checkpoint_changed_root_indices &&
                a.canonical_replaced_roots == b.canonical_replaced_roots &&
                a.block_root_references == b.block_root_references &&
                a.block_page_visits == b.block_page_visits &&
                a.page_visit_counts_valid == b.page_visit_counts_valid &&
                a.root_block_reference_histogram == b.root_block_reference_histogram &&
                a.max_root_block_references == b.max_root_block_references &&
                a.growth.changed_page_visits == b.growth.changed_page_visits &&
                a.growth.uniform_fold_candidates == b.growth.uniform_fold_candidates,
                "few-root scheduling changed archive layout or accounting");
            for (size_t i = 0u; i < a.roots.size(); ++i) {
                const auto& x = a.roots[i]; const auto& y = b.roots[i];
                check(x.facet == y.facet && x.node == y.node && x.logical_digest == y.logical_digest &&
                    bool(x.blocks) == bool(y.blocks), "few-root scheduling changed root evidence");
                if (!x.blocks) continue;
                check(x.blocks->size() == y.blocks->size(), "few-root dependency length changed");
                for (size_t r = 0u; r < x.blocks->size(); ++r)
                    check((*x.blocks)[r].block == (*y.blocks)[r].block &&
                        (*x.blocks)[r].page_visits == (*y.blocks)[r].page_visits,
                        "few-root scheduling changed exact dependency visits");
            }
            for (uint32_t block = 0u; block < a.blocks.size(); ++block) {
                check(bool(a.blocks[block]) == bool(b.blocks[block]) &&
                    a.has_block(block) == b.has_block(block), "few-root payload ownership changed");
                if (a.blocks[block]) {
                    check(*a.blocks[block] == *b.blocks[block], "few-root payload bytes or tail changed");
                } else if (a.has_block(block)) {
                    GpuPaintWorkingPageArchive::Block x, y;
                    check(block < a.cold_blocks.size() && block < b.cold_blocks.size() &&
                        a.cold_blocks[block] && b.cold_blocks[block] &&
                        a.cold_blocks[block]->read_block(x) && b.cold_blocks[block]->read_block(y) && x == y,
                        "few-root cold payload bytes or tail changed");
                }
            }
            check(a.page_semantic_tree && b.page_semantic_tree &&
                a.page_semantic_tree->identity == b.page_semantic_tree->identity &&
                a.page_semantic_tree->nodes.size() == b.page_semantic_tree->nodes.size(),
                "few-root scheduling changed PageSemantic identity");
            for (size_t i = 0u; i < a.page_semantic_tree->nodes.size(); ++i) {
                const auto& x = a.page_semantic_tree->nodes[i];
                const auto& y = b.page_semantic_tree->nodes[i];
                check(x.visible_xor == y.visible_xor && x.visible_sum == y.visible_sum &&
                    x.structure_xor == y.structure_xor && x.structure_sum == y.structure_sum &&
                    x.logical_node_count == y.logical_node_count && x.root_count == y.root_count,
                    "few-root scheduling changed PageSemantic chunks");
            }
        };
        const uint32_t expected_workers = std::max(1u, std::min(4u,
            std::max(1u, std::thread::hardware_concurrency() / 2u)));
        GpuPaintArchivePrepareOptions serial_options, parallel_options;
        serial_options.max_workers = 1u; parallel_options.max_workers = 4u;
        auto serial = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
            {make_input(source)}, serial_options);
        auto parallel = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
            {make_input(source)}, parallel_options);
        check(serial && parallel && serial->prepare_worker_count == 1u &&
            parallel->prepare_worker_count == expected_workers,
            "large few-root ordinary prepare did not select bounded digest workers");
        identical(*serial, *parallel);
        check(serial->growth.changed_page_visits == uint64_t(pages_per_root) * facets &&
            serial->growth.uniform_fold_candidates > 0u && origin->roots.empty() && origin->blocks.empty(),
            "few-root fixture lost physical visits, folding or immutable origin");
        {
            auto single = make_input(source);
            // Connect all four captured trees beneath a single changed root.
            const uint32_t first_terminal = pages_per_root / 4u;
            for (uint32_t c = 0u; c < 3u; ++c)
                std::copy(single.roots[c + 1u].begin(), single.roots[c + 1u].end(),
                    single.pages[first_terminal].begin() + c * 4u);
            single.facets.resize(1u); single.roots.resize(1u);
            const auto one = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
                {std::move(single)}, parallel_options);
            check(one && one->prepare_worker_count == 1u && one->growth.copied_input_pages >= 65536u,
                "one huge root expanded digest workers");
            auto small = make_input(source);
            small.facets.resize(2u); small.roots.resize(2u);
            const auto two = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
                {std::move(small)}, parallel_options);
            check(two && two->prepare_worker_count == 1u &&
                two->growth.copied_input_pages == uint64_t(pages_per_root) * 2u,
                "few-root scheduler used uncopied input pages as its workload hint");
        }
        const GpuPaintWorkingPageArchive frozen = *serial;
        const auto unchanged = [&] {
            identical(*serial, frozen);
            check(serial->blocks == frozen.blocks && serial->root_directory == frozen.root_directory &&
                serial->roots.block_owners() == frozen.roots.block_owners() &&
                serial->page_semantic_tree == frozen.page_semantic_tree,
                "few-root preparation changed immutable predecessor owners");
        };
        const auto retain = [](const GpuPaintWorkingPageArchive& value) {
            GpuPaintArchiveInput input;
            input.base_page_capacity = value.source_page_capacity + value.page_capacity();
            for (const auto& root : static_cast<const GpuPaintWorkingPageArchive&>(value).roots.block_owners())
                for (const auto& entry : *root) {
                    input.facets.push_back(entry.facet); input.roots.push_back(entry.node);
                }
            return input;
        };
        auto compact_serial = serial_options, compact_parallel = parallel_options;
        compact_serial.compact_all_input_roots = compact_parallel.compact_all_input_roots = true;
        auto packed_serial = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
            {retain(*serial)}, compact_serial);
        auto packed_parallel = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
            {retain(*serial)}, compact_parallel);
        check(packed_serial && packed_parallel && packed_parallel->prepare_worker_count == expected_workers &&
            packed_parallel->compacted_inherited_pages >= 65536u,
            "few-root inherited copy hint did not select bounded digest workers");
        identical(*packed_serial, *packed_parallel); unchanged();
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
        if (expected_workers > 1u) {
            const auto original_limit = surface_paint_host_memory().stats().limit_bytes;
            struct RestoreFaultLimit {
                uint64_t value;
                ~RestoreFaultLimit() { surface_paint_host_memory().set_limit(value); }
            } restore_fault_limit{original_limit};
            const auto fixed_limit = surface_paint_host_memory().stats().used_bytes + (128u << 20u);
            surface_paint_host_memory().set_limit(fixed_limit);
            for (uint32_t target : {0u, 1u}) {
                const auto before = surface_paint_host_memory().stats().used_bytes;
                DigestFaultState fault(DigestFaultMode::HostMemory, target);
                DigestFaultScope installed(fault);
                // An older caller marker must survive handling this attempt.
                ++surface_paint_host_memory_thread_rejections();
                const auto marker = surface_paint_host_memory_thread_rejections();
                GpuPaintArchivePrepareReport report;
                auto recovered = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                    {retain(*serial)}, compact_parallel, &report);
                check(recovered && report.failure == GpuPaintArchivePrepareFailure::None &&
                    report.digest_initial_workers == expected_workers && report.digest_successful_workers == 1u &&
                    report.digest_retry_count == 1u && report.digest_failed_attempts == 1u &&
                    report.digest_failed_page_visits > 0u && report.digest_failed_host_rejections > 0u &&
                    fault.injected.load() == 1u && fault.valid.load() &&
                    fault.joins[0].load() == 1u && fault.joins[1].load() == 1u &&
                    surface_paint_host_memory_thread_rejections() == marker &&
                    surface_paint_host_memory().stats().limit_bytes == fixed_limit &&
                    surface_paint_host_memory().stats().rejected_bytes > fixed_limit,
                    "digest post-start host refusal did not join/reset/replay exactly once at fixed budget");
                identical(*packed_serial, *recovered); unchanged();
                recovered.reset();
                check(surface_paint_host_memory().stats().used_bytes == before,
                    "digest recovery retained failed evidence or worker scratch");
            }
            for (auto mode : {DigestFaultMode::Allocation, DigestFaultMode::PrivateQuota,
                              DigestFaultMode::Invalid, DigestFaultMode::HostThenInvalid,
                              DigestFaultMode::HostThenCancelled, DigestFaultMode::HostThenHost,
                              DigestFaultMode::HostAndCancelled, DigestFaultMode::HostThenHostAndCancelled}) {
                const auto before = surface_paint_host_memory().stats().used_bytes;
                DigestFaultState fault(mode);
                fault.cancel = std::make_shared<std::atomic<bool>>(false);
                DigestFaultScope installed(fault);
                const auto marker = surface_paint_host_memory_thread_rejections();
                auto options = compact_parallel; options.cancel = fault.cancel;
                GpuPaintArchivePrepareReport report;
                auto rejected = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                    {retain(*serial)}, options, &report);
                const bool retried = mode == DigestFaultMode::HostThenInvalid ||
                    mode == DigestFaultMode::HostThenCancelled || mode == DigestFaultMode::HostThenHost ||
                    mode == DigestFaultMode::HostThenHostAndCancelled;
                const auto expected = mode == DigestFaultMode::Allocation ? GpuPaintArchivePrepareFailure::Allocation :
                    mode == DigestFaultMode::PrivateQuota || mode == DigestFaultMode::HostThenHost ||
                    mode == DigestFaultMode::HostThenHostAndCancelled ?
                        GpuPaintArchivePrepareFailure::HostMemory :
                    mode == DigestFaultMode::HostThenCancelled || mode == DigestFaultMode::HostAndCancelled ?
                        GpuPaintArchivePrepareFailure::Cancelled : GpuPaintArchivePrepareFailure::InvalidArchive;
                check(!rejected && report.failure == expected && report.digest_retry_count == unsigned(retried) &&
                    report.digest_successful_workers == 0u && fault.valid.load() && fault.joins[0].load() == 1u &&
                    fault.joins[1].load() == unsigned(retried) &&
                    surface_paint_host_memory().stats().used_bytes == before &&
                    surface_paint_host_memory().stats().limit_bytes == fixed_limit,
                    "digest replay weakened failure/cancellation classification or retained a candidate");
                check(mode == DigestFaultMode::HostThenHost || mode == DigestFaultMode::HostThenHostAndCancelled ?
                    surface_paint_host_memory_thread_rejections() > marker :
                    surface_paint_host_memory_thread_rejections() == marker,
                    "handled parallel TLS refusal poisoned later failure or hid fresh serial denial");
                unchanged();
            }
            {
                // Actual bad generation in a different partition must beat the
                // caller's real host-allocation denial after completed evidence.
                const auto before = surface_paint_host_memory().stats().used_bytes;
                DigestFaultState fault(DigestFaultMode::HostMemory);
                DigestFaultScope installed(fault);
                const auto marker = surface_paint_host_memory_thread_rejections();
                auto malformed = make_input(source); malformed.roots.back()[3] = 999u;
                auto options = parallel_options; options.stable_page_addresses = true;
                GpuPaintArchivePrepareReport report;
                const auto rejected = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
                    {std::move(malformed)}, options, &report);
                const auto host_bit = 1u << static_cast<uint32_t>(GpuPaintArchiveDigestTestFailure::HostMemory);
                const auto invalid_bit = 1u << static_cast<uint32_t>(GpuPaintArchiveDigestTestFailure::InvalidOrUnknown);
                check(!rejected && report.failure == GpuPaintArchivePrepareFailure::InvalidArchive &&
                    report.digest_retry_count == 0u && fault.injected.load() == 1u && fault.valid.load() &&
                    (fault.failure_bits.load() & (host_bit | invalid_bit)) == (host_bit | invalid_bit) &&
                    surface_paint_host_memory_thread_rejections() == marker &&
                    surface_paint_host_memory().stats().used_bytes == before,
                    "caller memory failure masked joined worker corruption or retried invalid data");
                unchanged();
            }
            {
                DigestFaultState fault(DigestFaultMode::HostMemory);
                DigestFaultScope installed(fault);
                GpuPaintArchivePrepareReport report;
                auto legacy_serial = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                    {retain(*serial)}, compact_serial, &report);
                check(legacy_serial && report.digest_retry_count == 0u && fault.entries[0].load() == 0u,
                    "existing one-worker route entered new digest recovery hooks");
                identical(*packed_serial, *legacy_serial);
                legacy_serial.reset();
                std::shared_ptr<const GpuPaintWorkingPageArchive> scoped;
                {
                    SurfacePaintHostMemoryScope quota(64u << 20u);
                    scoped = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                        {retain(*serial)}, compact_parallel, &report);
                    check(scoped && report.digest_retry_count == 0u && fault.entries[0].load() == 0u &&
                        quota.valid && quota.peak_bytes <= quota.limit_bytes,
                        "producer quota route entered new digest recovery hooks");
                    quota.close();
                }
                identical(*packed_serial, *scoped); unchanged();
            }
        }
#endif
        auto no_copy = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
            {retain(*serial)}, parallel_options);
        check(no_copy && no_copy->prepare_worker_count == 1u && no_copy->compacted_inherited_pages == 0u,
            "retained-root-only hint unexpectedly expanded digest workers");
        // A producer scope is local to this thread and must keep this new route serial.
        {
            const auto before_scope = surface_paint_host_memory().stats().used_bytes;
            std::shared_ptr<const GpuPaintWorkingPageArchive> scoped;
            {
                SurfacePaintHostMemoryScope quota(64u << 20u);
                scoped = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                    {retain(*serial)}, compact_parallel);
                check(scoped && scoped->prepare_worker_count == 1u && quota.valid &&
                    quota.peak_bytes <= quota.limit_bytes, "few-root digest bypassed producer scope");
                quota.close();
            }
            identical(*packed_serial, *scoped); scoped.reset();
            check(surface_paint_host_memory().stats().used_bytes == before_scope,
                "few-root producer retained private owners");
        }
        {
            const auto before = surface_paint_host_memory().stats().used_bytes;
            SurfacePaintHostMemoryScope quota(1u);
            GpuPaintArchivePrepareReport report;
            const auto denied = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                {}, compact_parallel, &report);
            check(!denied && report.failure == GpuPaintArchivePrepareFailure::HostMemory &&
                quota.valid && quota.used_bytes == 0u && quota.rejected_bytes > 0u &&
                surface_paint_host_memory().stats().used_bytes == before,
                "few-root private quota denial retained preparation");
            quota.close();
        }
        for (uint32_t workers : {1u, 4u}) {
            auto cancelled = compact_parallel; cancelled.max_workers = workers;
            cancelled.cancel = std::make_shared<std::atomic<bool>>(true);
            const auto before = surface_paint_host_memory().stats().used_bytes;
            GpuPaintArchivePrepareReport report;
            const auto rejected = GpuPaintWorkingPageArchive::prepare(serial, facets, source,
                {retain(*serial)}, cancelled, &report);
            check(!rejected && report.failure == GpuPaintArchivePrepareFailure::Cancelled &&
                surface_paint_host_memory().stats().used_bytes == before,
                "few-root cancellation retained a candidate or changed rejection");
            unchanged();
        }
        {
            auto malformed = make_input(source);
            malformed.roots.back()[3] = 999u;
            auto stable = parallel_options; stable.stable_page_addresses = true;
            const auto before = surface_paint_host_memory().stats().used_bytes;
            GpuPaintArchivePrepareReport report;
            const auto rejected = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
                {malformed}, stable, &report);
            check(!rejected && report.failure == GpuPaintArchivePrepareFailure::InvalidArchive &&
                surface_paint_host_memory().stats().used_bytes == before,
                "few-root dependency worker accepted stale generation or survived failure");
            unchanged();
        }
        // A large sparse physical directory makes extra per-worker scratch material.
        {
            constexpr uint32_t high_block = 50000u;
            auto stable = serial_options; stable.stable_page_addresses = true;
            stable.addressing = GpuPaintArchiveAddressing::BlockPaged;
            auto sparse = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
                {make_input(source + high_block * kGpuPaintArchivePagesPerBlock)}, stable);
            check(bool(sparse), "few-root scratch pressure origin");
            const GpuPaintWorkingPageArchive sparse_frozen = *sparse;
            auto options = compact_parallel; options.addressing = GpuPaintArchiveAddressing::BlockPaged;
            uint64_t serial_peak = 0u;
            std::shared_ptr<const GpuPaintWorkingPageArchive> reference;
            {
                SurfacePaintHostMemoryScope quota(64u << 20u);
                reference = GpuPaintWorkingPageArchive::prepare(sparse, facets, source,
                    {retain(*sparse)}, options);
                check(reference && reference->prepare_worker_count == 1u && quota.valid,
                    "few-root pressure reference bypassed producer scope");
                serial_peak = quota.peak_bytes; quota.close();
            }
            const auto memory = surface_paint_host_memory().stats();
            struct RestoreLimit {
                uint64_t value;
                ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
            } restore{memory.limit_bytes};
            surface_paint_host_memory().set_limit(memory.used_bytes + serial_peak + 65536u);
            auto bounded = GpuPaintWorkingPageArchive::prepare(sparse, facets, source,
                {retain(*sparse)}, options);
            check(bounded && bounded->prepare_worker_count == 1u,
                "few-root digest ignored observed scratch pressure");
            identical(*reference, *bounded);
            bounded.reset();
            const auto before_denial = surface_paint_host_memory().stats().used_bytes;
            surface_paint_host_memory().set_limit(before_denial);
            GpuPaintArchivePrepareReport report;
            const auto denied = GpuPaintWorkingPageArchive::prepare(sparse, facets, source,
                {}, options, &report);
            check(!denied && report.failure == GpuPaintArchivePrepareFailure::HostMemory &&
                surface_paint_host_memory().stats().used_bytes == before_denial,
                "few-root hard host denial retained failed preparation");
            identical(*sparse, sparse_frozen);
            check(sparse->blocks == sparse_frozen.blocks &&
                sparse->roots.block_owners() == sparse_frozen.roots.block_owners() &&
                sparse->page_semantic_tree == sparse_frozen.page_semantic_tree,
                "few-root pressure or denial changed the sparse predecessor");
            unchanged();
        }
        {
            std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> migrated;
            check(GpuPaintWorkingPageArchive::prepare_cold_history({serial}, {}, migrated),
                "few-root cold predecessor migration");
            const auto cold = migrated.front();
            const GpuPaintWorkingPageArchive frozen_cold = *cold;
            const auto cold_identity = cold->page_semantic_tree->identity;
            const auto old_root = cold->root(0u)->node;
            const uint32_t base = source + cold->page_capacity();
            const auto before = surface_paint_host_memory().stats().used_bytes;
            {
                auto a = GpuPaintWorkingPageArchive::prepare(cold, facets, source,
                    {make_input(base, &old_root)}, serial_options);
                auto b = GpuPaintWorkingPageArchive::prepare(cold, facets, source,
                    {make_input(base, &old_root)}, parallel_options);
                check(a && b && b->prepare_worker_count == expected_workers,
                    "SHARED_DEFERRED_READ_RED: admitted cold prepare must share physical reads across digest workers");
                // Only old root zero is inherited: its 21845 pages occupy six
                // 4096-page cold blocks. Serial remap/digest readers reload one;
                // the shared arena must load these six physical payloads once.
                static_assert(pages_per_root == 21845u && kGpuPaintArchivePagesPerBlock == 4096u);
                constexpr uint64_t unique_cold_blocks = 6u;
                check(b->growth.reads.cold_blocks == unique_cold_blocks &&
                    b->growth.reads.cold_unique_blocks == unique_cold_blocks &&
                    b->growth.reads.cold_read_bytes == unique_cold_blocks *
                        kGpuPaintArchivePagesPerBlock * sizeof(GpuPaintArchivePage) &&
                    b->growth.reads.cold_unique_read_bytes == b->growth.reads.cold_read_bytes &&
                    b->growth.reads.cold_reload_blocks == 0u,
                    "shared deferred digest duplicated physical cold I/O across immutable aliases");
                identical(*a, *b);
#ifdef GPU_PAINT_ARCHIVE_TEST_HOOKS
                if (expected_workers > 1u) {
                    const auto memory = surface_paint_host_memory().stats();
                    struct RestoreColdFaultLimit {
                        uint64_t value;
                        ~RestoreColdFaultLimit() { surface_paint_host_memory().set_limit(value); }
                    } restore{memory.limit_bytes};
                    const uint64_t fixed_limit = memory.used_bytes + (128u << 20u);
                    surface_paint_host_memory().set_limit(fixed_limit);
                    // Child workers must not escape a caller's producer quota.
                    // Keeping this path serial also preserves the original cold guard.
                    SurfacePaintHostMemoryScope producer_quota(128u << 20u);
                    DigestFaultState fault(DigestFaultMode::HostMemory);
                    DigestFaultScope installed(fault);
                    GpuPaintArchivePrepareReport report;
                    auto guarded = GpuPaintWorkingPageArchive::prepare(cold, facets, source,
                        {make_input(base, &old_root)}, parallel_options, &report);
                    check(guarded && report.digest_initial_workers == 1u && report.digest_retry_count == 0u &&
                        report.digest_successful_workers == 1u && report.digest_failed_attempts == 0u &&
                        report.digest_failed_reads.readers == 0u && report.digest_failed_reads.cold_read_bytes == 0u &&
                        guarded->growth.reads.readers > 0u && guarded->growth.reads.cold_read_bytes > 0u &&
                        guarded->growth.reads.cache_limit_bytes <= GpuPaintArchiveReadCursor::compact_max_cache_bytes &&
                        guarded->growth.reads.cache_peak_upper_bytes <= guarded->growth.reads.cache_limit_bytes &&
                        guarded->growth.reads.diagnostic_peak_upper_bytes <=
                            GpuPaintArchiveReadCursor::max_cold_diagnostic_bytes && fault.valid.load() &&
                        fault.injected.load() == 0u && fault.entries[0].load() == 0u && fault.entries[1].load() == 0u &&
                        surface_paint_host_memory().stats().limit_bytes == fixed_limit,
                        "few-root deferred guard entered speculative digest work or lost bounded cold accounting");
                    identical(*a, *guarded);
                    guarded.reset();
                    check(producer_quota.valid && producer_quota.used_bytes == 0u,
                        "serial deferred fallback escaped or retained the caller producer quota");
                    producer_quota.close();
                }
                if (expected_workers > 1u) {
                    const auto memory = surface_paint_host_memory().stats();
                    struct RestoreSharedFaultLimit {
                        uint64_t value;
                        ~RestoreSharedFaultLimit() { surface_paint_host_memory().set_limit(value); }
                    } restore{memory.limit_bytes};
                    surface_paint_host_memory().set_limit(memory.used_bytes + (128u << 20u));
                    DigestFaultState fault(DigestFaultMode::HostMemory);
                    DigestFaultScope installed(fault);
                    GpuPaintArchivePrepareReport report;
                    auto retried = GpuPaintWorkingPageArchive::prepare(cold, facets, source,
                        {make_input(base, &old_root)}, parallel_options, &report);
                    check(retried && report.digest_initial_workers == expected_workers &&
                        report.digest_retry_count == 1u && report.digest_successful_workers == 1u &&
                        report.digest_failed_attempts == 1u && report.digest_failed_host_rejections > 0u &&
                        fault.valid.load() && fault.injected.load() == 1u,
                        "shared deferred arena did not join, release and retry serially after host refusal");
                    identical(*a, *retried);
                    retried.reset();
                    check(surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                        "shared deferred retry retained arena, readers or failed evidence");
                }
                if (expected_workers > 1u) {
                    for (auto mode : {DigestFaultMode::SharedRemapAllocation,
                                      DigestFaultMode::DigestMetadataAllocation}) {
                        const auto memory = surface_paint_host_memory().stats();
                        struct RestoreStageLimit {
                            uint64_t value;
                            ~RestoreStageLimit() { surface_paint_host_memory().set_limit(value); }
                        } restore{memory.limit_bytes};
                        const uint64_t fixed_limit = memory.used_bytes + (128u << 20u);
                        surface_paint_host_memory().set_limit(fixed_limit);
                        DigestFaultState fault(mode);
                        DigestFaultScope installed(fault);
                        GpuPaintArchivePrepareReport report;
                        auto retried = GpuPaintWorkingPageArchive::prepare(cold, facets, source,
                            {make_input(base, &old_root)}, parallel_options, &report);
                        check(retried && retried->prepare_worker_count == 1u &&
                            report.failure == GpuPaintArchivePrepareFailure::None &&
                            report.digest_initial_workers == 1u && report.digest_successful_workers == 1u &&
                            report.digest_retry_count == 0u && report.digest_failed_attempts == 0u &&
                            fault.injected.load() == 1u && fault.stage_retries == 1u &&
                            surface_paint_host_memory_thread_rejections() == installed.prior_rejections &&
                            surface_paint_host_memory().stats().limit_bytes == fixed_limit,
                            "real remap/metadata host refusal failed exact bounded serial recovery");
                        identical(*a, *retried);
                        retried.reset();
                        check(surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                            "stage retry retained optional arena, original packet or failed metadata");
                    }
                }
#endif
                check(b->growth.changed_page_visits == uint64_t(pages_per_root) * facets * 2u &&
                    b->growth.reads.cold_read_bytes > 0u && b->growth.reads.failed_blocks == 0u &&
                    b->growth.reads.cache_limit_bytes <= GpuPaintArchiveReadCursor::compact_max_cache_bytes &&
                    b->growth.reads.cache_peak_upper_bytes <= b->growth.reads.cache_limit_bytes &&
                    b->growth.reads.diagnostic_peak_upper_bytes <=
                        uint64_t(expected_workers) * GpuPaintArchiveReadCursor::max_cold_diagnostic_bytes,
                    "few-root digest escaped aggregate cold window or alias visit accounting");
            }
            check(surface_paint_host_memory().stats().used_bytes == before &&
                cold->page_semantic_tree->identity == cold_identity && cold->root(0u)->node == old_root,
                "few-root serial cold readers retained owners or changed history");
            identical(*cold, frozen_cold);
            check(cold->blocks == frozen_cold.blocks && cold->cold_blocks == frozen_cold.cold_blocks &&
                cold->root_directory == frozen_cold.root_directory &&
                cold->roots.block_owners() == frozen_cold.roots.block_owners() &&
                cold->page_semantic_tree == frozen_cold.page_semantic_tree,
                "few-root deferred guard changed immutable predecessor owners");
            unchanged();
        }
        if (expected_workers == 1u)
            std::cout << "SKIP few-root parallel scheduling coverage: one permitted hardware worker\n";
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "few-root digest differential retained archive or scratch owners");
}

static void inherited_locality_regression()
{
    const uint64_t before_bytes = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t source_pages = 32u, source_roots = 3u;
        auto baseline = CanonicalPageSource::create_default(source_roots, SurfacePaintState(0u), source_pages);
        check(bool(baseline), "locality baseline");
        const uint32_t base = source_pages + baseline->page_capacity();
        const auto address = [&](uint32_t index) { return base + index * kGpuPaintArchivePagesPerBlock; };
        std::vector<GpuPaintArchiveInput> inputs;
        // A fixed-depth tree whose 85 pages each occupy a different block.
        // Children precede parents, as in valid accumulated GPU windows.
        for (uint32_t i = 0u; i < 85u; ++i) {
            GpuPaintArchiveInput input;
            input.base_page_capacity = address(i);
            input.pages.push_back(page(i % 6u));
            if (i >= 64u) {
                for (uint32_t c = 0u; c < 4u; ++c) {
                    const uint32_t child = i == 84u ? 80u + c :
                        i >= 80u ? 64u + (i - 80u) * 4u + c : (i - 64u) * 4u + c;
                    const auto node = branch(address(child));
                    std::copy(node.begin(), node.end(), input.pages[0].begin() + c * 4u);
                }
            }
            if (i == 0u) { input.facets = {1u}; input.roots = {uniform(6u)}; }
            if (i == 84u) { input.facets = {0u}; input.roots = {branch(address(i))}; }
            inputs.push_back(std::move(input));
        }
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto scattered = GpuPaintWorkingPageArchive::prepare(baseline, source_roots, source_pages, std::move(inputs), stable);
        check(scattered && scattered->root(0u)->blocks->size() == 85u, "fragmented root fixture");
        const auto original_leaves = leaves(*scattered, scattered->root(0u)->node);
        const auto original_identity = scattered->page_semantic_tree->identity;
        const auto untouched_node = scattered->root(1u)->node;
        auto current = scattered;
        GpuPaintArchivePrepareOptions compact;
        compact.compact_inherited_pages = true;
        uint32_t repacked_revisions = 0u;
        for (uint32_t revision = 0u; revision < 40u; ++revision) {
            GpuPaintArchiveInput delta;
            delta.base_page_capacity = source_pages + current->page_capacity();
            delta.facets = {0u}; delta.roots = {branch(delta.base_page_capacity)};
            GpuPaintArchivePage root_page, upper_page, middle_page;
            check(current->read_page(current->root(0u)->node[2], root_page), "read root for next stroke");
            const uint32_t upper = revision % 4u, middle = (revision / 4u) % 4u, lower = (revision / 16u) % 4u;
            check(current->read_page(root_page[upper * 4u + 2u], upper_page) &&
                current->read_page(upper_page[middle * 4u + 2u], middle_page), "read inherited subtree");
            const auto new_upper = branch(delta.base_page_capacity + 1u);
            const auto new_middle = branch(delta.base_page_capacity + 2u);
            const auto new_leaf = branch(delta.base_page_capacity + 3u);
            std::copy(new_upper.begin(), new_upper.end(), root_page.begin() + upper * 4u);
            std::copy(new_middle.begin(), new_middle.end(), upper_page.begin() + middle * 4u);
            std::copy(new_leaf.begin(), new_leaf.end(), middle_page.begin() + lower * 4u);
            root_page[17] = upper_page[17] = middle_page[17] = 7u;
            delta.pages = {root_page, upper_page, middle_page, page(revision % 6u)};
            auto reference = GpuPaintWorkingPageArchive::prepare(current, source_roots, source_pages, {delta});
            auto next = GpuPaintWorkingPageArchive::prepare(current, source_roots, source_pages, {delta}, compact);
            check(reference && next && next->page_semantic_tree->identity == reference->page_semantic_tree->identity &&
                next->root(0u)->logical_digest == reference->root(0u)->logical_digest &&
                leaves(*next, next->root(0u)->node) == leaves(*reference, reference->root(0u)->node),
                "inherited relocation changed paint semantics");
            check(next->root(1u)->node == untouched_node && next->checkpoint_base.lock() == current &&
                next->checkpoint_changed_root_indices.size() == 1u,
                "locality repair changed an untouched root or checkpoint lineage");
            if (current->root(0u)->blocks->size() > kGpuPaintArchiveRootLocalityTarget) {
                ++repacked_revisions;
                check(next->compacted_inherited_pages == 81u && next->root(0u)->blocks->size() == 1u,
                    "fragmented inherited pages were not repacked with the new path");
            }
            if (revision == 0u) {
                auto malformed = delta;
                // Untouched middle child belongs to the inherited archive.
                malformed.pages[0][4u + 3u] = 999u;
                check(!GpuPaintWorkingPageArchive::prepare(current, source_roots, source_pages, {malformed}, compact),
                    "inherited compaction accepted stale generation");
                auto broken = std::make_shared<GpuPaintWorkingPageArchive>(*current);
                const auto old_root = current->root(0u)->node;
                const uint32_t local = old_root[2] - source_pages;
                auto cycle_block = std::make_shared<GpuPaintWorkingPageArchive::Block>(
                    *current->blocks[local / kGpuPaintArchivePagesPerBlock]);
                std::copy(old_root.begin(), old_root.end(),
                    (*cycle_block)[local % kGpuPaintArchivePagesPerBlock].begin());
                broken->blocks[local / kGpuPaintArchivePagesPerBlock] = cycle_block;
                GpuPaintArchiveInput retain{source_pages + broken->page_capacity(), {0u}, {old_root}, {}};
                check(!GpuPaintWorkingPageArchive::prepare(broken, source_roots, source_pages, {retain}, compact),
                    "inherited compaction accepted a cycle");
                const auto memory_before = surface_paint_host_memory().stats();
                std::vector<GpuPaintArchiveInput> restricted{delta};
                surface_paint_host_memory().set_limit(surface_paint_host_memory().stats().used_bytes);
                auto rejected = GpuPaintWorkingPageArchive::prepare(current, source_roots, source_pages,
                    std::move(restricted), compact);
                surface_paint_host_memory().set_limit(memory_before.limit_bytes);
                check(!rejected && surface_paint_host_memory().stats().used_bytes == memory_before.used_bytes,
                    "budget rejection leaked private relocation storage");
            }
            check(leaves(*scattered, scattered->root(0u)->node) == original_leaves &&
                scattered->page_semantic_tree->identity == original_identity,
                "later strokes changed an older immutable authority");
            current = std::move(next);
        }
        check(repacked_revisions >= 2u, "multi-stroke fixture did not exercise recurrent fragmentation");
        auto cancel = std::make_shared<std::atomic<bool>>(true);
        compact.cancel = cancel;
        check(!GpuPaintWorkingPageArchive::prepare(current, source_roots, source_pages, {}, compact),
            "cancelled locality work was published");
    }
    check(surface_paint_host_memory().stats().used_bytes == before_bytes, "retired archive owners or scratch leaked");
}

static void capacity_and_growth_regression()
{
    const uint64_t before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t count = kGpuPaintArchivePagesPerBlock + 1u;
        constexpr uint32_t roots = count + 1u, source = 1u;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t i = 0; i < count; ++i) {
            input.facets.push_back(i); input.roots.push_back(branch(source + i));
            input.pages.push_back(page(i % 6u));
        }
        input.pages.push_back(page(5u)); // Deliberately unreachable input.
        auto first = GpuPaintWorkingPageArchive::prepare({}, roots, source, {input});
        check(first && first->blocks.size() == 2u, "growth fixture archive");
        check(first->blocks[0]->size() == kGpuPaintArchivePagesPerBlock &&
            first->blocks[0]->capacity() == kGpuPaintArchivePagesPerBlock,
            "full Page block retains geometric excess capacity");
        check(first->blocks[1]->capacity() == 1u, "small tail reserved an entire Page block");
        check(first->growth.input_pages == count + 1u && first->growth.copied_input_pages == count &&
            first->growth.changed_page_visits == count && first->growth.uniform_fold_candidates == 0u &&
            first->growth.capacity_bytes >= first->host_bytes, "growth counters confuse input, visits, or payload");

        const uint32_t next_base = source + first->page_capacity();
        auto same = GpuPaintWorkingPageArchive::prepare(first, roots, source,
            {{next_base, {0u}, {branch(next_base)}, {page(0u)}}});
        check(same && same->growth.semantic_unchanged_roots == 1u &&
            same->growth.shared_payload_bytes == first->host_bytes &&
            same->root(0u)->logical_digest == first->root(0u)->logical_digest,
            "identical result or shared block accounting changed");
        auto erased = GpuPaintWorkingPageArchive::prepare(same, roots, source,
            {{source + same->page_capacity(), {0u}, {uniform(2u)}, {}}});
        check(erased && erased->growth.retired_blocks == 1u &&
            erased->growth.retired_payload_bytes == sizeof(GpuPaintArchivePage) &&
            leaves(*same, same->root(0u)->node) == "[0123]",
            "retiring current pages invalidated history or retirement accounting");

        auto folded_page = page(2u);
        for (uint32_t c = 0; c < 4u; ++c) folded_page[c * 4u] = 2u;
        const uint32_t folded_base = source + erased->page_capacity();
        auto folded = GpuPaintWorkingPageArchive::prepare(erased, roots, source,
            {{folded_base, {0u}, {branch(folded_base)}, {folded_page}}});
        check(folded && folded->growth.uniform_fold_candidates == 1u &&
            folded->growth.semantic_unchanged_roots == 1u &&
            (folded->root(0u)->node[1] & 7u) == 3u,
            "observation must not mutate physical hierarchy or coverage");
        uint64_t folded_page_visits = 0u;
        for (const auto visits : folded->block_page_visits)
            folded_page_visits += visits;
        check(folded->page_visit_counts_valid && folded_page_visits == count &&
            folded->growth.changed_page_visits == 1u &&
            folded->root(0u)->logical_digest.explicit_node_count == 1u &&
            folded->root(0u)->blocks && folded->root(0u)->blocks->size() == 1u &&
            folded->root(0u)->blocks->front().page_visits == 1u,
            "semantic folding discarded the physical root's four child visits");
    }
    check(surface_paint_host_memory().stats().used_bytes == before,
        "capacity/growth regression retained archive or scratch allocations");
}

static void checkpoint_manifest_capacity_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t count = 3072u, root_limit = count + 1u, source = 1u;
        auto origin = CanonicalPageSource::create_default(
            root_limit, SurfacePaintState::Unpainted, source);
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t i = 0u; i < count; ++i) {
            input.facets.push_back(i);
            input.roots.push_back(uniform(1u));
        }
        auto first = GpuPaintWorkingPageArchive::prepare(
            origin, root_limit, source, {input});
        check(first && first->checkpoint_changed_root_indices.size() == count &&
            first->checkpoint_changed_root_indices.capacity() == count,
            "initial manifest capacity exceeds its exact root union");
        GpuPaintArchivePrepareOptions accumulate;
        accumulate.accumulate_changed_roots = true;
        auto repeated = GpuPaintWorkingPageArchive::prepare(first, root_limit, source,
            {{source, {17u}, {uniform(2u)}, {}}}, accumulate);
        check(repeated && repeated->checkpoint_base.lock() == origin &&
            repeated->checkpoint_changed_root_indices == first->checkpoint_changed_root_indices &&
            repeated->checkpoint_changed_root_indices.capacity() == count &&
            repeated->canonical_replaced_roots == first->canonical_replaced_roots &&
            repeated->growth.changed_roots == 1u &&
            first->root(17u)->node == uniform(1u),
            "repeated roots doubled manifest capacity or modified the ancestor");
        auto extended = GpuPaintWorkingPageArchive::prepare(repeated, root_limit, source,
            {{source, {count, 17u}, {uniform(3u), uniform(4u)}, {}}}, accumulate);
        check(extended && extended->checkpoint_changed_root_indices.size() == root_limit &&
            extended->checkpoint_changed_root_indices.capacity() == root_limit &&
            extended->checkpoint_changed_root_indices.front() == 0u &&
            extended->checkpoint_changed_root_indices.back() == count &&
            std::is_sorted(extended->checkpoint_changed_root_indices.begin(),
                extended->checkpoint_changed_root_indices.end()) &&
            extended->canonical_replaced_roots == extended->checkpoint_changed_root_indices &&
            extended->growth.changed_roots == 2u,
            "manifest union omitted or duplicated existing/new root indices");
        auto replacement = GpuPaintWorkingPageArchive::prepare(extended, root_limit, source,
            {{source, {17u}, {uniform(5u)}, {}}});
        check(replacement && replacement->checkpoint_base.lock() == extended &&
            replacement->checkpoint_changed_root_indices.size() == 1u &&
            replacement->checkpoint_changed_root_indices.capacity() == 1u &&
            replacement->checkpoint_changed_root_indices[0] == 17u &&
            replacement->canonical_replaced_roots == extended->canonical_replaced_roots &&
            replacement->page_semantic_tree->identity != extended->page_semantic_tree->identity,
            "new checkpoint copied stale manifest capacity or lost semantic provenance");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "manifest capacity regression retained checkpoint scratch");
}

static void density_and_host_repair_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t source = 1u, roots = 128u;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t i = 0; i < roots; ++i) {
            input.facets.push_back(i); input.roots.push_back(branch(source + i));
            input.pages.push_back(page(i % 6u));
        }
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        auto full = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        check(full && full->page_visit_counts_valid && full->block_page_visits[0] == roots,
            "page reference counts must cover a full block");
        GpuPaintArchiveInput erase;
        erase.base_page_capacity = source + full->page_capacity();
        for (uint32_t i = 1; i + 1u < roots; ++i) {
            erase.facets.push_back(i); erase.roots.push_back(uniform(0u));
        }
        auto sparse = GpuPaintWorkingPageArchive::prepare(full, roots, source, {erase});
        check(sparse && sparse->growth.dead_page_lower_bound == roots - 2u &&
            sparse->growth.sparse_blocks == 1u && sparse->block_page_visits[0] == 2u,
            "dead-page density was confused with vector capacity");
        const auto current_leaves = leaves(*sparse, sparse->root(0u)->node);
        GpuPaintArchivePrepareOptions options;
        options.compact_sparse_pages = true;
        options.sparse_repack_budget_bytes = 0u;
        GpuPaintArchiveInput retain{source + sparse->page_capacity(), {0u}, {sparse->root(0u)->node}, {}};
        auto bounded = GpuPaintWorkingPageArchive::prepare(sparse, roots, source, {retain}, options);
        check(bounded && bounded->compacted_inherited_pages == 0u &&
            bounded->root(0u)->node == sparse->root(0u)->node, "zero maintenance budget was ignored");
        options.sparse_repack_budget_bytes = 32u << 20u;
        GpuPaintArchiveSparseMaintenanceReport report;
        check(GpuPaintWorkingPageArchive::repair_prefetched_layout(bounded, options, &report) == bounded &&
            report.enabled && report.source_exclusive && !report.applied &&
            report.candidate_blocks == 1u && report.shared_blocks_skipped == 1u &&
            report.source_exclusive_capacity_bytes == 0u && report.scanned_roots == 0u &&
            report.source_capacity_bytes == report.shared_capacity_bytes_skipped &&
            report.candidate_dead_page_lower_bound == roots - 2u &&
            report.shared_dead_page_lower_bound_skipped == roots - 2u &&
            report.result_capacity_bytes == report.source_capacity_bytes &&
            leaves(*bounded, bounded->root(0u)->node) == current_leaves,
            "shared history payload was copied merely to shrink the current archive");

        // A private fixture allows retiring the raw owner. Reserve padding to
        // distinguish physical allocation capacity from logical Page bytes.
        const auto make_private = [&] {
            auto base = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
            auto thin = GpuPaintWorkingPageArchive::prepare(base, roots, source, {erase});
            check(bool(thin), "private sparse fixture");
            auto result = std::make_shared<GpuPaintWorkingPageArchive>(*thin);
            auto block = std::make_shared<GpuPaintWorkingPageArchive::Block>();
            block->reserve(kGpuPaintArchivePagesPerBlock);
            block->assign(thin->blocks[0]->begin(), thin->blocks[0]->end());
            result->blocks[0] = std::move(block);
            return std::shared_ptr<const GpuPaintWorkingPageArchive>(std::move(result));
        };
        auto private_value = make_private();
        check(private_value.use_count() == 1u && private_value->blocks[0].use_count() == 1u,
            "sparse fixture still has an external payload owner");
        options.sparse_scan_root_limit = 1u;
        check(GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report) == private_value &&
            report.scanned_roots == 1u && report.incomplete_owner_blocks == 1u && !report.applied,
            "incomplete owner scan must not evacuate part of a selected block");
        options.sparse_scan_root_limit = 262144u;
        options.sparse_repack_budget_bytes = sizeof(GpuPaintArchivePage);
        check(GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report) == private_value &&
            report.copy_budget_blocks_skipped == 1u && !report.applied,
            "whole-block evacuation exceeded the complete-owner copy budget");
        options.sparse_repack_budget_bytes = 512u;
        const auto quota_memory = surface_paint_host_memory().stats().used_bytes;
        check(GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report) == private_value &&
            report.rejected && !report.applied && report.admitted_copy_bytes == 2u * sizeof(GpuPaintArchivePage) &&
            report.prepare_peak_host_bytes <= options.sparse_repack_budget_bytes &&
            surface_paint_host_memory().stats().used_bytes == quota_memory,
            "sparse quota admitted Page bytes but ignored metadata COW or retained failed scratch");
        options.sparse_repack_budget_bytes = 32u << 20u;
        {
            auto archive_alias = private_value;
            check(archive_alias == private_value && private_value->blocks[0].use_count() == 1u &&
                GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report) == private_value &&
                !report.source_exclusive && report.shared_blocks_skipped == 1u && !report.applied,
                "archive aliases bypassed private-payload admission");
        }
        {
            const auto read_lease = private_value->load_block(0u);
            const auto original_page = read_lease->front();
            check(GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report) == private_value &&
                report.source_exclusive && report.shared_blocks_skipped == 1u && !report.applied &&
                read_lease->front() == original_page,
                "read lease was ignored or its raw bytes were altered");
        }
        const auto memory = surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(memory.used_bytes);
        auto rejected_sparse = GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report);
        surface_paint_host_memory().set_limit(memory.limit_bytes);
        check(rejected_sparse == private_value && report.rejected && !report.applied &&
            report.result_capacity_bytes == report.source_capacity_bytes &&
            surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
            "optional sparse allocation failure changed the archive or retained scratch");
        rejected_sparse.reset();
        std::vector<uint32_t> expected_repair_manifest(private_value->checkpoint_changed_root_indices.begin(),
            private_value->checkpoint_changed_root_indices.end());
        expected_repair_manifest.push_back(0u);
        expected_repair_manifest.push_back(roots - 1u);
        std::sort(expected_repair_manifest.begin(), expected_repair_manifest.end());
        expected_repair_manifest.erase(std::unique(expected_repair_manifest.begin(),
            expected_repair_manifest.end()), expected_repair_manifest.end());
        auto complete_owners = GpuPaintWorkingPageArchive::repair_prefetched_layout(private_value, options, &report);
        check(complete_owners && report.applied && report.selected_blocks == 1u && report.selected_roots == 2u &&
            report.source_capacity_bytes == kGpuPaintArchivePagesPerBlock * sizeof(GpuPaintArchivePage) &&
            report.source_exclusive_capacity_bytes == report.source_capacity_bytes &&
            report.retired_exclusive_capacity_bytes == report.source_capacity_bytes &&
            report.new_capacity_bytes == 2u * sizeof(GpuPaintArchivePage) &&
            report.result_capacity_bytes == report.new_capacity_bytes &&
            report.new_retained_host_bytes >= report.new_capacity_bytes &&
            report.metadata_growth_upper_bytes == report.new_retained_host_bytes - report.new_capacity_bytes &&
            report.new_retained_host_bytes < report.retired_exclusive_capacity_bytes &&
            report.prepare_peak_host_bytes <= options.sparse_repack_budget_bytes &&
            complete_owners->host_bytes == 2u * sizeof(GpuPaintArchivePage) &&
            complete_owners->page_semantic_tree->identity == private_value->page_semantic_tree->identity &&
            !complete_owners->has_block(0u) &&
            // Repack selects two roots (0,127); preserve the enclosing
            // checkpoint's 126 erased roots too, plus those physical remaps.
            complete_owners->checkpoint_changed_root_indices.size() == expected_repair_manifest.size() &&
            std::equal(expected_repair_manifest.begin(), expected_repair_manifest.end(),
                complete_owners->checkpoint_changed_root_indices.begin()) &&
            complete_owners->root(roots - 1u)->logical_digest == private_value->root(roots - 1u)->logical_digest &&
            leaves(*complete_owners, complete_owners->root(roots - 1u)->node) ==
                leaves(*private_value, private_value->root(roots - 1u)->node) &&
            private_value->root(0u)->node == bounded->root(0u)->node,
            "private whole-block evacuation changed coverage or used logical size as capacity");
        {
            auto mutable_metadata_alias = std::make_shared<GpuPaintWorkingPageArchive>(*private_value);
            auto small_raw = std::make_shared<GpuPaintWorkingPageArchive::Block>();
            small_raw->assign(private_value->blocks[0]->begin(), private_value->blocks[0]->end());
            mutable_metadata_alias->blocks[0] = std::move(small_raw);
            std::shared_ptr<const GpuPaintWorkingPageArchive> metadata_alias = std::move(mutable_metadata_alias);
            const auto alias_memory = surface_paint_host_memory().stats().used_bytes;
            check(GpuPaintWorkingPageArchive::repair_prefetched_layout(metadata_alias, options, &report) == metadata_alias &&
                report.source_exclusive && report.source_exclusive_capacity_bytes == report.source_capacity_bytes &&
                report.capacity_rejected && !report.applied &&
                report.new_retained_host_bytes > report.source_capacity_bytes &&
                surface_paint_host_memory().stats().used_bytes == alias_memory,
                "exclusive raw payload hid retained metadata COW growth");
        }
        {
            auto metadata_heavy = std::make_shared<GpuPaintWorkingPageArchive>(*private_value);
            auto small_raw = std::make_shared<GpuPaintWorkingPageArchive::Block>();
            small_raw->assign(private_value->blocks[0]->begin(), private_value->blocks[0]->end());
            metadata_heavy->blocks[0] = std::move(small_raw);
            metadata_heavy->checkpoint_changed_root_indices.reserve(65536u);
            std::shared_ptr<const GpuPaintWorkingPageArchive> exclusive = std::move(metadata_heavy);
            const auto before_repair = surface_paint_host_memory().stats().used_bytes;
            auto repacked = GpuPaintWorkingPageArchive::repair_prefetched_layout(exclusive, options, &report);
            check(repacked && repacked != exclusive && report.applied &&
                report.new_retained_host_bytes > report.retired_exclusive_capacity_bytes &&
                report.retired_exclusive_metadata_lower_bytes >= 65536u * sizeof(uint32_t) &&
                report.new_retained_host_bytes < report.retired_exclusive_capacity_bytes +
                    report.retired_exclusive_metadata_lower_bytes &&
                report.result_capacity_bytes < report.source_capacity_bytes &&
                report.prepare_peak_host_bytes <= options.sparse_repack_budget_bytes &&
                repacked->page_semantic_tree->identity == exclusive->page_semantic_tree->identity,
                "exclusive intrinsic metadata retirement was omitted from physical net benefit");
            exclusive.reset();
            check(surface_paint_host_memory().stats().used_bytes < before_repair &&
                leaves(*repacked, repacked->root(0u)->node) == current_leaves &&
                leaves(*private_value, private_value->root(0u)->node) == current_leaves,
                "accepted sparse repair did not physically reduce retained host allocations");
        }
        GpuPaintArchiveInput both{source + sparse->page_capacity(), {0u, roots - 1u},
            {sparse->root(0u)->node, sparse->root(roots - 1u)->node}, {}};
        auto touched = GpuPaintWorkingPageArchive::prepare(sparse, roots, source, {both}, options);
        check(touched && touched->compacted_inherited_pages == 0u &&
            GpuPaintWorkingPageArchive::repair_prefetched_layout(touched, options, &report) == touched &&
            report.shared_blocks_skipped == 1u && leaves(*touched, touched->root(0u)->node) == current_leaves,
            "touching all owners incorrectly made history payload private");
        auto first = GpuPaintWorkingPageArchive::prepare(sparse, roots, source, {retain}, options);
        check(first && first->growth.sparse_repacked_roots == 0u && first->compacted_inherited_pages == 0u &&
            first->root(0u)->node == sparse->root(0u)->node &&
            leaves(*first, first->root(0u)->node) == current_leaves,
            "one touched root copied shared payload without complete block ownership");
        retain = {source + first->page_capacity(), {roots - 1u}, {first->root(roots - 1u)->node}, {}};
        auto second = GpuPaintWorkingPageArchive::prepare(first, roots, source, {retain}, options);
        check(second && second->growth.retired_payload_bytes == 0u &&
            second->host_bytes == roots * sizeof(GpuPaintArchivePage) &&
            second->root(0u)->logical_digest == sparse->root(0u)->logical_digest &&
            leaves(*sparse, sparse->root(0u)->node) == current_leaves && full->host_bytes == roots * 80u,
            "successive touched-root maintenance copied shared payload or mutated history");
        auto alias = GpuPaintWorkingPageArchive::prepare({}, 2u, source,
            {{source, {0u, 1u}, {branch(source), branch(source)}, {page(2u)}}});
        check(alias && alias->page_visit_counts_valid && alias->blocks[0]->size() == 1u &&
            alias->block_page_visits[0] == 2u && alias->growth.dead_page_lower_bound == 0u &&
            alias->root(0u)->blocks->front().page_visits == 1u &&
            alias->root(1u)->blocks->front().page_visits == 1u &&
            uint64_t(alias->source_root_count) + 4u * alias->block_page_visits[0] == 10u,
            "aliased live references must not be reported as dead pages");
    }
    {
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.nodes.push_back({surface_paint_root_cell_key(0u),
            SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint32_t c = 0u; c < 4u; ++c)
            snapshot.nodes.push_back({{0u, 1u, c},
                SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(c)});
        SurfacePaintSparseStructuralSnapshotReceipt receipt;
        check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "lazy sparse dependency fixture");
        auto baseline = CanonicalPageSource::create(receipt, 1u);
        const uint32_t source = baseline->source_page_capacity;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source + baseline->page_capacity();
        input.facets = {0u}; input.roots = {branch(input.base_page_capacity)};
        input.pages.resize(128u, page(2u));
        const auto canonical_child = baseline->root(0u)->node;
        std::copy(canonical_child.begin(), canonical_child.end(), input.pages[0].begin());
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto value = GpuPaintWorkingPageArchive::prepare(baseline, 1u, source, {input}, stable);
        check(value && value->growth.sparse_blocks == 1u && value->root(0u)->blocks->size() == 2u,
            "sparse raw block must retain its lazy transitive dependency");
        GpuPaintArchivePrepareOptions options;
        options.compact_sparse_pages = true;
        GpuPaintArchiveSparseMaintenanceReport report;
        const auto memory = surface_paint_host_memory().stats().used_bytes;
        check(GpuPaintWorkingPageArchive::repair_prefetched_layout(value, options, &report) == value &&
            report.candidate_blocks == 1u && report.lazy_dependency_blocks_skipped == 1u && !report.applied &&
            surface_paint_host_memory().stats().used_bytes == memory,
            "optional raw maintenance changed shared lazy-cache ownership");
    }
    {
        constexpr uint32_t source = 1u, depth = 20u;
        auto baseline = CanonicalPageSource::create_default(2u, SurfacePaintState::Unpainted);
        check(bool(baseline), "default baseline for prefetch repair");
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        input.facets = {0u}; input.roots = {branch(source)};
        input.pages.resize((depth - 1u) * kGpuPaintArchivePagesPerBlock + 1u, page(0u));
        for (uint32_t i = 0; i + 1u < depth; ++i) {
            const auto next = branch(source + (i + 1u) * kGpuPaintArchivePagesPerBlock);
            std::copy(next.begin(), next.end(), input.pages[i * kGpuPaintArchivePagesPerBlock].begin());
        }
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto captured = GpuPaintWorkingPageArchive::prepare(baseline, 2u, source, {input}, stable);
        check(captured && captured->max_root_block_references == depth, "prefetch fragmentation fixture");
        auto repaired = GpuPaintWorkingPageArchive::repair_prefetched_layout(captured, {});
        check(repaired && repaired->max_root_block_references == 1u && repaired->host_bytes == depth * 80u &&
            repaired->checkpoint_base.lock() == baseline &&
            repaired->checkpoint_changed_root_indices == captured->checkpoint_changed_root_indices &&
            repaired->page_semantic_tree->identity == captured->page_semantic_tree->identity &&
            leaves(*repaired, repaired->root(0u)->node) == leaves(*captured, captured->root(0u)->node),
            "host-only prefetch repair changed lineage, coverage or semantic identity");
        stable.cancel = std::make_shared<std::atomic<bool>>(true);
        check(!GpuPaintWorkingPageArchive::repair_prefetched_layout(captured, stable) &&
            captured->max_root_block_references == depth, "cancelled repair damaged captured input");
        const auto memory = surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(memory.used_bytes);
        auto rejected = GpuPaintWorkingPageArchive::repair_prefetched_layout(captured, {});
        surface_paint_host_memory().set_limit(memory.limit_bytes);
        check(!rejected && surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
            "host repair exceeded its budget or retained failed scratch");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "density/repair retained dead owners");
}

static std::shared_ptr<const GpuPaintWorkingPageArchive> cold_history_fixture(
    uint32_t block_count, uint32_t tail_pages)
{
    check(block_count > GpuPaintArchiveReadCursor::cached_blocks &&
        tail_pages != 0u && tail_pages < kGpuPaintArchivePagesPerBlock,
        "cold fixture requires more than one read window and a partial tail");
    auto origin = CanonicalPageSource::create_default(3u, SurfacePaintState::Unpainted);
    check(bool(origin), "cold fixture origin");
    GpuPaintArchiveInput input;
    input.base_page_capacity = origin->source_page_capacity;
    input.facets = {0u};
    input.roots = {branch(input.base_page_capacity)};
    input.pages.resize((block_count - 1u) * kGpuPaintArchivePagesPerBlock + tail_pages,
        page(2u));
    for (uint32_t b = 0u; b + 1u < block_count; ++b) {
        const auto child = branch(input.base_page_capacity +
            (b + 1u) * kGpuPaintArchivePagesPerBlock);
        std::copy(child.begin(), child.end(),
            input.pages[b * kGpuPaintArchivePagesPerBlock].begin());
    }
    GpuPaintArchivePrepareOptions stable;
    stable.stable_page_addresses = true;
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, 3u,
        origin->source_page_capacity, {input}, stable);
    check(archive && archive->blocks.size() == block_count &&
        archive->max_root_block_references == block_count &&
        archive->blocks.back()->size() == tail_pages,
        "cold fixture lost its fragmented block chain");
    return archive;
}

static void cold_history_roundtrip_and_window_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t block_count = 12u, tail_pages = 3u;
        auto hot = cold_history_fixture(block_count, tail_pages);
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto shared = GpuPaintWorkingPageArchive::prepare(hot, 3u,
            hot->source_page_capacity,
            {{hot->stable_page_end, {1u}, {uniform(4u)}, {}}}, stable);
        check(shared && shared->blocks.front() == hot->blocks.front(),
            "cold dedup fixture did not share raw ownership");
        std::vector<std::vector<GpuPaintArchivePage>> expected;
        std::vector<std::weak_ptr<const GpuPaintWorkingPageArchive::Block>> raw_owners;
        for (const auto& block : hot->blocks) {
            check(bool(block), "cold fixture contains a missing raw block");
            expected.emplace_back(block->begin(), block->end());
            raw_owners.emplace_back(block);
        }
        const auto semantic_identity = hot->page_semantic_tree->identity;
        const std::string original_leaves = leaves(*hot, hot->root(0u)->node);
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_values;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({hot, shared}, {}, cold_values) &&
            cold_values.size() == 2u, "cold history preparation failed");
        auto cold = cold_values.front();
        check(cold && cold != hot && cold->has_deferred_blocks() &&
            cold->cold_canonical_origin_token == hot->canonical_origin_token &&
            cold->source_page_capacity == hot->source_page_capacity &&
            cold->source_root_count == hot->source_root_count &&
            cold->revision == hot->revision && cold->stable_page_end == hot->stable_page_end &&
            cold->canonical_source == hot->canonical_source &&
            cold->page_semantic_tree == hot->page_semantic_tree &&
            cold->block_root_references == hot->block_root_references &&
            hot->page_visit_counts_valid && cold->page_visit_counts_valid &&
            cold->block_page_visits == hot->block_page_visits &&
            cold->checkpoint_changed_root_indices == hot->checkpoint_changed_root_indices &&
            cold->root(0u)->node == hot->root(0u)->node &&
            *cold->root(0u)->blocks == *hot->root(0u)->blocks,
            "cold history changed immutable source, address or semantic evidence");
        for (uint32_t b = 0u; b < block_count; ++b) {
            check(!cold->blocks[b] && cold->cold_blocks[b] && cold->has_block(b) &&
                cold->cold_blocks[b] == cold_values[1u]->cold_blocks[b] &&
                cold->cold_blocks[b]->page_count() == expected[b].size() &&
                cold->cold_blocks[b]->retained_bytes() > 0u,
                "cold history copied a raw alias or duplicated a shared descriptor");
            GpuPaintWorkingPageArchive::Block restored;
            check(cold->cold_blocks[b]->read_block(restored) &&
                restored.size() == expected[b].size() &&
                std::equal(expected[b].begin(), expected[b].end(), restored.begin()),
                "cold storage lost raw Page words or tail size");
        }
        check(!cold->page(cold->source_page_capacity),
            "cold storage escaped through an unowned Page pointer");
        const auto before_raw_release = surface_paint_host_memory().stats().used_bytes;
        hot.reset();
        shared.reset();
        for (const auto& raw : raw_owners)
            check(raw.expired(), "cold history retained raw block ownership");
        check(surface_paint_host_memory().stats().used_bytes < before_raw_release,
            "cold history did not retire raw ledger capacity");
        check(cold->page_semantic_tree->identity == semantic_identity &&
            !cold->canonical_source->matches_archive(*cold) &&
            leaves(*cold, cold->root(0u)->node) == original_leaves,
            "cold history did not survive the last raw owner");
        auto held = cold->load_block(0u);
        check(held && held->size() == expected.front().size(), "cold held block load");
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive::Block>> held_cache;
        held_cache.reserve(GpuPaintArchiveReadCursor::cached_blocks);
        for (uint32_t b = 0u; b < GpuPaintArchiveReadCursor::cached_blocks; ++b) {
            auto cached = cold->load_block(b);
            check(cached && cached->size() == expected[b].size(),
                "cold bounded cache warmup");
            held_cache.push_back(std::move(cached));
        }
        const auto before_full_cache = surface_paint_host_memory().stats().used_bytes;
        check(!cold->load_block(GpuPaintArchiveReadCursor::cached_blocks) &&
            surface_paint_host_memory().stats().used_bytes == before_full_cache,
            "cold cache allocated beyond its eight held slots");
        held_cache.clear();
        const auto before_reader = surface_paint_host_memory().stats().used_bytes;
        {
            GpuPaintArchiveReadCursor reader(*cold);
            GpuPaintArchivePage output{};
            for (uint32_t pass = 0u; pass < 3u; ++pass) {
                for (uint32_t step = 0u; step < block_count; ++step) {
                    const uint32_t b = pass % 2u == 0u ? step : block_count - 1u - step;
                    const uint32_t slot = cold->source_page_capacity +
                        b * kGpuPaintArchivePagesPerBlock;
                    check(reader.read_page(slot, output) && output == expected[b].front(),
                        "private cold reader changed Page bytes after eviction");
                    check(surface_paint_host_memory().stats().used_bytes <= before_reader +
                        GpuPaintArchiveReadCursor::max_cache_bytes,
                        "private cold reader exceeded its fixed read window");
                }
            }
            const uint32_t tail = cold->source_page_capacity +
                (block_count - 1u) * kGpuPaintArchivePagesPerBlock;
            check(reader.read_page(tail + tail_pages - 1u, output) &&
                output == expected.back().back() && !reader.read_page(tail + tail_pages, output),
                "private cold reader accepted tail padding or lost the final page");
            check(std::equal(expected.front().begin(), expected.front().end(), held->begin()),
                "cold cache recycling mutated a separately held block");
        }
        check(surface_paint_host_memory().stats().used_bytes == before_reader,
            "private cold read window survived reader retirement");
        {
            GpuPaintArchiveReadCursor reader(*cold,
                GpuPaintArchiveReadCursor::compact_cached_blocks);
            GpuPaintArchivePage output{};
            uint64_t payload_bytes = 0u;
            for (const auto& block : expected)
                payload_bytes += uint64_t(block.size()) * sizeof(GpuPaintArchivePage);
            for (uint32_t pass = 0u; pass < 3u; ++pass)
                for (uint32_t b = 0u; b < block_count; ++b)
                    check(reader.read_page(cold->source_page_capacity +
                        b * kGpuPaintArchivePagesPerBlock, output) &&
                        output == expected[b].front(), "compact cold read changed Page words");
            check(reader.stats().cold_blocks == block_count &&
                reader.stats().cold_read_bytes == payload_bytes &&
                reader.stats().cold_cached_pages == 2u * block_count &&
                reader.stats().cache_evictions == 0u &&
                reader.stats().cache_peak_bytes <= reader.cache_limit_bytes() &&
                surface_paint_host_memory().stats().used_bytes <= before_reader +
                    reader.cache_limit_bytes(),
                "compact read window re-read retained blocks or misstated its bound");
        }
        check(surface_paint_host_memory().stats().used_bytes == before_reader,
            "compact cold read window survived reader retirement");

        const uint32_t append_slot = cold->stable_page_end;
        auto added = page(4u);
        const auto previous_root = cold->root(0u)->node;
        std::copy(previous_root.begin(), previous_root.end(), added.begin());
        auto appended = GpuPaintWorkingPageArchive::prepare(cold, 3u,
            cold->source_page_capacity,
            {{append_slot, {2u}, {branch(append_slot)}, {added}}}, stable);
        check(appended && appended->blocks.back() &&
            appended->blocks.back()->size() == tail_pages + 1u &&
            appended->cold_blocks.front() == cold->cold_blocks.front() &&
            !appended->cold_blocks.back() &&
            appended->growth.stable_cloned_pages == tail_pages,
            "stable append did not preserve a deferred partial tail");
        for (uint32_t i = 0u; i < tail_pages; ++i)
            check((*appended->blocks.back())[i] == expected.back()[i],
                "stable append overwrote an earlier cold tail page");
        check(leaves(*cold, cold->root(0u)->node) == original_leaves &&
            leaves(*appended, appended->root(0u)->node) == original_leaves &&
            appended->root(2u)->node[2] == append_slot,
            "editing a cold archive changed its history predecessor");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "cold history or its read windows leaked ledger owners");
}

static void checkpoint_cold_reuse_and_bounded_read_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t block_count = 12u, tail_pages = 3u;
        auto hot = cold_history_fixture(block_count, tail_pages);
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_values;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, cold_values),
            "checkpoint cold fixture migration");
        const auto cold = cold_values.front();
        hot.reset();
        const auto original_identity = cold->page_semantic_tree->identity;
        const auto original_leaves = leaves(*cold, cold->root(0u)->node);
        const uint32_t source = cold->source_page_capacity;
        const uint32_t padded_end = source + cold->page_capacity();
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto checkpoint = GpuPaintWorkingPageArchive::prepare(cold, 3u, source,
            {{padded_end, {1u}, {uniform(4u)}, {}}}, stable);
        check(checkpoint && checkpoint->checkpoint_base.lock() == cold,
            "cold checkpoint did not retain its exact weak layout ancestor");
        GpuPaintArchivePrepareOptions reuse;
        reuse.compact_all_input_roots = true;
        reuse.reuse_checkpoint_base_pages = true;
        reuse.accumulate_changed_roots = true;
        GpuPaintArchiveInput retain{padded_end, {0u}, {checkpoint->root(0u)->node}, {}};
        auto same = GpuPaintWorkingPageArchive::prepare(checkpoint, 3u, source, {retain}, reuse);
        check(same && same->compacted_inherited_pages == 0u &&
            same->growth.cold_reused_subtrees == 1u &&
            same->growth.cold_reuse_graph_shared_roots == 1u &&
            same->growth.cold_reuse_proof_blocks == block_count &&
            same->root(0u)->node == checkpoint->root(0u)->node &&
            same->cold_blocks == checkpoint->cold_blocks &&
            same->page_semantic_tree->identity == checkpoint->page_semantic_tree->identity,
            "complete shared cold subtree was repacked or lost exact identity");

        auto malformed = retain;
        ++malformed.roots.front()[3];
        const auto before_failure = surface_paint_host_memory().stats().used_bytes;
        // Complete the call before reading the ledger: the initializer-list
        // copy of HostVectors otherwise survives through the outer check.
        const auto malformed_result = GpuPaintWorkingPageArchive::prepare(checkpoint, 3u, source, {malformed}, reuse);
        check(!malformed_result &&
            surface_paint_host_memory().stats().used_bytes == before_failure &&
            cold->page_semantic_tree->identity == original_identity,
            "cold reuse accepted stale generation or kept failed candidate owners");

        GpuPaintArchivePage edited;
        check(cold->read_page(cold->root(0u)->node[2], edited), "cold edit source page");
        edited[12u] = 0u;
        GpuPaintArchiveInput changed{padded_end, {0u}, {branch(padded_end)}, {edited}};
        auto partial = GpuPaintWorkingPageArchive::prepare(checkpoint, 3u, source, {changed}, reuse);
        check(partial && partial->growth.cold_reused_subtrees == 1u &&
            partial->compacted_inherited_pages == 0u &&
            partial->growth.copied_input_pages == 1u &&
            partial->cold_blocks[1u] == cold->cold_blocks[1u] &&
            partial->root(0u)->logical_digest != checkpoint->root(0u)->logical_digest &&
            leaves(*cold, cold->root(0u)->node) == original_leaves,
            "path-matched old cold child was copied or changed its Undo predecessor");

        // A valid but unreachable page in the SAME cold block has no subtree
        // proof at this logical path. It must take exact remapping instead.
        const auto unrelated = branch(source + 1u);
        std::copy(unrelated.begin(), unrelated.end(), edited.begin());
        changed.pages.front() = edited;
        auto different_path = GpuPaintWorkingPageArchive::prepare(checkpoint, 3u, source, {changed}, reuse);
        check(different_path && different_path->growth.cold_reused_subtrees == 0u &&
            different_path->compacted_inherited_pages == 1u,
            "same cold descriptor falsely proved a different or dead subtree");

        // Appending to the partial tail materializes that block without
        // changing its old prefix. A matching root-page descriptor alone is
        // insufficient: the whole transitive dependency set must match.
        auto append_page = page(4u);
        const auto old_root = cold->root(0u)->node;
        std::copy(old_root.begin(), old_root.end(), append_page.begin());
        auto tail_override = GpuPaintWorkingPageArchive::prepare(cold, 3u, source,
            {{cold->stable_page_end, {2u}, {branch(cold->stable_page_end)}, {append_page}}}, stable);
        check(tail_override && tail_override->cold_blocks.front() == cold->cold_blocks.front() &&
            tail_override->blocks.back() && !tail_override->cold_blocks.back(),
            "cold descendant-override fixture");
        retain.base_page_capacity = source + tail_override->page_capacity();
        retain.roots.front() = tail_override->root(0u)->node;
        auto repacked = GpuPaintWorkingPageArchive::prepare(tail_override, 3u, source, {retain}, reuse);
        check(repacked && repacked->growth.cold_reused_subtrees == 0u &&
            repacked->growth.cold_reuse_graph_shared_roots == 0u &&
            repacked->compacted_inherited_pages == block_count &&
            repacked->page_semantic_tree->identity == tail_override->page_semantic_tree->identity &&
            leaves(*repacked, repacked->root(0u)->node) == original_leaves,
            "shared cold parent hid a different descendant backing");

        auto missing_base = surface_paint_host_shared<GpuPaintWorkingPageArchive>(*checkpoint);
        missing_base->checkpoint_base.reset();
        retain.base_page_capacity = padded_end;
        retain.roots.front() = checkpoint->root(0u)->node;
        auto no_ancestor = GpuPaintWorkingPageArchive::prepare(missing_base, 3u, source, {retain}, reuse);
        check(no_ancestor && no_ancestor->growth.cold_reused_subtrees == 0u &&
            no_ancestor->compacted_inherited_pages == block_count &&
            no_ancestor->page_semantic_tree->identity == checkpoint->page_semantic_tree->identity,
            "expired checkpoint ancestor bypassed exact cold repacking");
        auto wrong_domain = surface_paint_host_shared<GpuPaintWorkingPageArchive>(*cold);
        ++wrong_domain->source_page_capacity;
        missing_base->checkpoint_base = wrong_domain;
        auto no_domain = GpuPaintWorkingPageArchive::prepare(missing_base, 3u, source, {retain}, reuse);
        check(no_domain && no_domain->growth.cold_reused_subtrees == 0u &&
            no_domain->compacted_inherited_pages == block_count &&
            no_domain->page_semantic_tree->identity == checkpoint->page_semantic_tree->identity,
            "same descriptor in a different address domain passed cold reuse proof");

        GpuPaintArchiveInput repeated{padded_end, {0u, 1u, 2u},
            {old_root, old_root, old_root}, {}};
        GpuPaintArchivePrepareOptions reader_options;
        reader_options.max_workers = 1u;
        auto repeated_value = GpuPaintWorkingPageArchive::prepare(cold, 3u, source, {repeated}, reader_options);
        check(repeated_value && repeated_value->growth.reads.cold_blocks == block_count + 1u &&
            repeated_value->growth.reads.cold_reload_blocks == 0u &&
            repeated_value->growth.reads.cold_cached_pages >= 2u * block_count &&
            repeated_value->growth.reads.cold_read_diagnostics_complete &&
            repeated_value->growth.reads.failed_blocks == 0u &&
            repeated_value->growth.reads.cache_limit_bytes <= GpuPaintArchiveReadCursor::compact_max_cache_bytes &&
            repeated_value->growth.reads.cache_peak_upper_bytes <= repeated_value->growth.reads.cache_limit_bytes,
            "checkpoint private reader reloaded a fitting cold working set or exceeded its window");
        {
            SurfacePaintHostMemoryScope scope(1u << 20u);
            auto bounded = GpuPaintWorkingPageArchive::prepare(cold, 3u, source, {repeated}, reader_options);
            check(bounded && bounded->page_semantic_tree->identity == repeated_value->page_semantic_tree->identity &&
                bounded->growth.reads.cache_limit_bytes < GpuPaintArchiveReadCursor::compact_max_cache_bytes &&
                bounded->growth.reads.cold_reload_blocks > 0u && bounded->growth.reads.failed_blocks == 0u &&
                scope.valid && scope.peak_bytes <= scope.limit_bytes,
                "checkpoint did not shrink its private read window under actual producer pressure");
            scope.close();
        }
        check(cold->page_semantic_tree->identity == original_identity &&
            leaves(*cold, cold->root(0u)->node) == original_leaves,
            "bounded reads or cold reuse changed retained history");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "checkpoint private readers or proof scratch leaked ledger owners");
}

static void compact_cold_window_capacity_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t count = GpuPaintArchiveReadCursor::compact_cached_blocks + 1u;
        constexpr uint32_t block_stride = 128u;
        auto origin = CanonicalPageSource::create_default(count, SurfacePaintState::Unpainted);
        check(bool(origin), "compact cold window source");
        std::vector<GpuPaintArchiveInput> inputs;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t slot = origin->source_page_capacity +
                i * block_stride * kGpuPaintArchivePagesPerBlock;
            inputs.push_back({slot, {i}, {branch(slot)}, {page(i % 6u)}});
        }
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, count,
            origin->source_page_capacity, std::move(inputs), stable);
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> values;
        check(hot && GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, values) &&
            values.size() == 1u, "compact collision fixture cold conversion");
        const auto cold = values.front();
        hot.reset();
        const auto before_reader = surface_paint_host_memory().stats().used_bytes;
        {
            GpuPaintArchiveReadCursor reader(*cold, UINT32_MAX);
            check(reader.cache_limit_bytes() == GpuPaintArchiveReadCursor::compact_max_cache_bytes,
                "compact window ignored its absolute slot cap");
            GpuPaintArchivePage output{};
            const auto read = [&](uint32_t i) {
                return reader.read_page(cold->source_page_capacity +
                    i * block_stride * kGpuPaintArchivePagesPerBlock, output) &&
                    output == page(i % 6u);
            };
            for (uint32_t i = 0u; i + 1u < count; ++i)
                check(read(i), "compact colliding bucket warmup");
            check(reader.stats().cold_blocks == count - 1u &&
                reader.stats().cold_read_bytes == (count - 1u) * sizeof(GpuPaintArchivePage) &&
                reader.stats().cache_peak_bytes == reader.cache_limit_bytes() &&
                surface_paint_host_memory().stats().used_bytes == before_reader +
                    reader.cache_limit_bytes(),
                "compact window allocation or short-block telemetry changed");
            const auto memory = surface_paint_host_memory().stats();
            struct RestoreLimit {
                uint64_t value;
                ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
            } restore{memory.limit_bytes};
            surface_paint_host_memory().set_limit(memory.used_bytes - 1u);
            check(read(0u) && read(count - 1u) && read(0u) &&
                reader.stats().cold_blocks == count && reader.stats().cache_evictions == 1u,
                "compact LRU evicted the recently used colliding block");
            check(read(1u) && reader.stats().cold_blocks == count + 1u &&
                reader.stats().cache_evictions == 2u &&
                surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                "compact LRU did not recycle its bounded payload allocation");
            const uint32_t slot = cold->source_page_capacity + block_stride * kGpuPaintArchivePagesPerBlock;
            check(!reader.read_page(slot + 1u, output), "compact reader accepted short-block padding");
            GpuPaintArchiveReadCursor denied(*cold, GpuPaintArchiveReadCursor::compact_cached_blocks);
            check(!denied.read_page(slot, output) && denied.stats().failed_blocks == 1u &&
                denied.stats().cache_peak_bytes == 0u &&
                surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                "compact reader ignored actual host admission");
        }
        check(surface_paint_host_memory().stats().used_bytes == before_reader,
            "compact collision window retained dead allocations");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "compact cold window fixture leaked owners");
}

static void mixed_cold_history_and_failure_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.nodes.push_back({surface_paint_root_cell_key(0u),
            SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint32_t c = 0u; c < 4u; ++c)
            snapshot.nodes.push_back({{0u, 1u, c},
                SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(c)});
        SurfacePaintSparseStructuralSnapshotReceipt receipt;
        check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt),
            "mixed cold origin receipt");
        auto origin = CanonicalPageSource::create(receipt, 3u);
        check(bool(origin), "mixed cold origin archive");
        const uint32_t source = origin->source_page_capacity;
        const uint32_t first_raw = source +
            ((origin->page_capacity() + kGpuPaintArchivePagesPerBlock - 1u) /
                kGpuPaintArchivePagesPerBlock) * kGpuPaintArchivePagesPerBlock;
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, 3u, source,
            {{first_raw, {1u}, {branch(first_raw)}, {page(2u)}}}, stable);
        check(hot && !hot->blocks.front() && hot->blocks.back(), "mixed lazy/raw fixture");
        const std::string lazy_leaves = leaves(*hot, hot->root(0u)->node);
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> converted;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, converted) &&
            converted.size() == 1u, "mixed cold history preparation");
        const auto cold = converted.front();
        const uint32_t added_slot = source + cold->page_capacity();
        auto mixed = GpuPaintWorkingPageArchive::prepare(cold, 3u, source,
            {{added_slot, {2u}, {branch(added_slot)}, {page(4u)}}});
        check(mixed && !mixed->blocks.front() && !mixed->cold_blocks.front() &&
            mixed->cold_blocks[1u] == cold->cold_blocks[1u] && mixed->blocks.back() &&
            leaves(*mixed, mixed->root(0u)->node) == lazy_leaves &&
            leaves(*mixed, mixed->root(1u)->node) == "[2345]" &&
            leaves(*mixed, mixed->root(2u)->node) == "[4501]",
            "checkpoint lost coexistence of canonical, cold and raw blocks");
        {
            GpuPaintArchiveReadCursor reader(*mixed);
            GpuPaintArchivePage output{};
            for (uint32_t facet = 0u; facet < 3u; ++facet) {
                const auto* root = mixed->root(facet);
                GpuPaintArchivePage expected{};
                check(root && mixed->read_page(root->node[2], expected) &&
                    reader.read_page(root->node[2], output) && output == expected,
                    "private reader changed a mixed backing source");
            }
            SurfacePaintHostVector<uint32_t> direct;
            direct.reserve(4u);
            std::atomic<bool> cancelled{false};
            uint32_t token = UINT32_MAX, material = 0u;
            const char* failure = "none";
            check(reader.append_canonical_compact_root(*mixed->root(0u), direct, 4u,
                token, material, cancelled, failure) == GpuPaintCanonicalCompactStatus::Complete &&
                direct.size() == 4u && direct[0] == 0u && direct[3] == 3u,
                "mixed archive lost unchanged canonical direct compilation");
            GpuPaintWorkingPageArchive shadow = *mixed;
            shadow.cold_blocks[0u] = mixed->cold_blocks[1u];
            direct.clear();
            token = 19u;
            GpuPaintArchiveReadCursor cold_precedence(shadow);
            check(cold_precedence.append_canonical_compact_root(*shadow.root(0u), direct, 4u,
                token, material, cancelled, failure) == GpuPaintCanonicalCompactStatus::NotApplicable &&
                direct.empty() && token == 19u,
                "direct compact bypassed cold backing at a canonical address");
            std::array<uint32_t,4> row{17u,18u,19u,20u};
            check(cold_precedence.emit_canonical_compact_root(*shadow.root(0u), &row, 1u, 0u,
                token, material, cancelled, failure) == GpuPaintCanonicalCompactStatus::NotApplicable &&
                row == std::array<uint32_t,4>{17u,18u,19u,20u} && token == 19u,
                "parallel span decoder bypassed a newer cold provider");
            shadow.cold_blocks[0u].reset();
            shadow.blocks[0u] = mixed->blocks[2u];
            GpuPaintArchiveReadCursor raw_precedence(shadow);
            check(raw_precedence.emit_canonical_compact_root(*shadow.root(0u), &row, 1u, 0u,
                token, material, cancelled, failure) == GpuPaintCanonicalCompactStatus::NotApplicable &&
                row == std::array<uint32_t,4>{17u,18u,19u,20u} && token == 19u,
                "parallel span decoder bypassed a newer physical provider");
        }
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> sentinel{origin};
        const auto before_cancel = surface_paint_host_memory().stats().used_bytes;
        const auto cancelled = std::make_shared<std::atomic<bool>>(true);
        check(!GpuPaintWorkingPageArchive::prepare_cold_history({hot}, cancelled, sentinel) &&
            sentinel.size() == 1u && sentinel.front() == origin &&
            surface_paint_host_memory().stats().used_bytes == before_cancel,
            "cancelled cold preparation changed output or retained private owners");
        const auto memory = surface_paint_host_memory().stats();
        struct RestoreLimit {
            uint64_t value;
            ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
        } restore{memory.limit_bytes};
        surface_paint_host_memory().set_limit(memory.used_bytes);
        check(!GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, sentinel) &&
            sentinel.size() == 1u && sentinel.front() == origin &&
            surface_paint_host_memory().stats().used_bytes == memory.used_bytes &&
            leaves(*hot, hot->root(1u)->node) == "[2345]",
            "denied cold preparation mutated live input or output");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "mixed or rejected cold preparation leaked ledger owners");
}

static void clear_all_receipt_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    for (auto state : {SurfacePaintState::Unpainted, SurfacePaintState::Inherited}) {
        auto origin = CanonicalPageSource::create_default(4u, state);
        auto painted = GpuPaintWorkingPageArchive::prepare(origin, 4u, 1u,
            {{1u, {0u}, {branch(1u)}, {page(2u)}}});
        check(bool(painted), "clear fixture");
        const auto predecessor = painted->page_semantic_tree->identity;
        GpuPaintCanonicalPageReceipt reset;
        const SurfacePaintRevision target{1u, 1u, 8u, 5u};
        check(GpuPaintCanonicalPageReceipt::prepare_clear_all(target, predecessor, reset) ==
            GpuPaintTerminalPageCandidateStatus::Prepared && reset.valid() && reset.authority_eligible(),
            "clear receipt must accept painted and Inherited predecessors");
        check(reset.provenance() == GpuPaintCanonicalPageReceiptProvenance::UniformReset &&
            reset.base_commit_revision() == 7u && reset.predecessor_page_semantic_identity() == predecessor &&
            reset.default_state() == SurfacePaintState::Unpainted && reset.archive()->roots.empty() &&
            reset.archive()->blocks.empty() && !reset.archive()->root(0u),
            "clear must create an empty target without retaining discarded pages");
        check(leaves(*painted, painted->root(0u)->node) == "[2345]",
            "clear mutated its immutable Undo predecessor");
        SurfacePaintSparseStructuralStore store;
        check(reset.materialize_store(1u, store) && store.revision() == target &&
            store.hierarchy().default_state() == SurfacePaintState::Unpainted &&
            store.identity().explicit_node_count == 0u, "clear consumer must publish empty data");
        GpuPaintCanonicalPageReceipt unchanged = reset;
        check(GpuPaintCanonicalPageReceipt::prepare_clear_all({1u, 1u, 9u, 6u},
            reset.page_semantic_identity(), unchanged) == GpuPaintTerminalPageCandidateStatus::NoChange &&
            unchanged.revision() == target, "repeated clear must not manufacture an Undo revision");
        check(GpuPaintCanonicalPageReceipt::prepare_clear_all({1u, 1u, 0u, 6u}, predecessor, unchanged) ==
            GpuPaintTerminalPageCandidateStatus::Rejected && unchanged.revision() == target,
            "invalid clear revision changed output");
        auto next = GpuPaintWorkingPageArchive::prepare(reset.archive(), 4u, 1u,
            {{1u, {2u}, {uniform(3u)}, {}}});
        GpuPaintCanonicalPageReceipt next_receipt;
        check(next && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            next, {1u, 1u, 9u, 6u}, 4u, SurfacePaintState::Unpainted, 8u, 1u,
            reset.page_semantic_identity(), GpuPaintCanonicalPageAuthorityOperation::Brush, next_receipt) ==
                GpuPaintTerminalPageCandidateStatus::Prepared && next_receipt.materialize_store(2u, store) &&
            store.identity().explicit_node_count == 1u &&
            store.snapshot_receipt().snapshot().nodes.front().key.facet_id == 2u,
            "next stroke restored discarded paint after clear");
        const auto memory = surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(memory.used_bytes);
        const auto rejected = GpuPaintCanonicalPageReceipt::prepare_clear_all(target, predecessor, unchanged);
        surface_paint_host_memory().set_limit(memory.limit_bytes);
        check(rejected == GpuPaintTerminalPageCandidateStatus::Rejected && unchanged.revision() == target,
            "clear ignored host admission or replaced output on failure");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "clear receipt leaked owners");
}

static void page_recovery_current_value_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    for (bool imported_store : {false, true}) {
        constexpr uint32_t roots = 4u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        if (imported_store) {
            // Represents an exact painted 3MF B0, not an Inherited overlay.
            SurfacePaintHierarchySnapshot snapshot;
            snapshot.nodes.push_back({surface_paint_root_cell_key(3u),
                SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(4u)});
            SurfacePaintSparseStructuralSnapshotReceipt store_receipt;
            check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, store_receipt),
                "painted import Store fixture");
            origin = CanonicalPageSource::create(store_receipt, roots);
        }
        check(bool(origin), "recovery origin fixture");
        const uint32_t source = origin->source_page_capacity;
        const auto first_archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source,
            {{source, {0u}, {branch(source)}, {page(2u)}}});
        auto first_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        const SurfacePaintRevision first_revision{1u, 1u, 2u, 1u};
        check(first_archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            first_archive, first_revision, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *first_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
            "recovery first committed brush fixture");
        const auto first = GpuPaintCanonicalPageBaseline::from_receipt(first_receipt, first_revision);
        check(first.valid() && !first.canonical_source->matches_archive(*first.archive) &&
            gpu_paint_page_recovery_matches_current(first, first, 1u, 1u, roots),
            "valid terminal Page recovery incorrectly requires the initial archive");
        const auto second_archive = GpuPaintWorkingPageArchive::prepare(first_archive, roots, source,
            {{source + first_archive->page_capacity(), {1u}, {uniform(3u)}, {}}});
        auto second_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        const SurfacePaintRevision second_revision{1u, 1u, 3u, 2u};
        check(second_archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            second_archive, second_revision, roots, SurfacePaintState::Unpainted, 2u, 2u,
            first.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *second_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
            "recovery second committed brush fixture");
        const auto second = GpuPaintCanonicalPageBaseline::from_receipt(second_receipt, second_revision);
        check(gpu_paint_page_recovery_matches_current(second, second, 1u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(first, second, 1u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(second, first, 1u, 1u, roots),
            "new stroke or history navigation admitted stale display residency");
        // History reuses immutable receipt data under a fresh logical revision.
        const SurfacePaintRevision undo_revision{1u, 1u, 4u, 3u};
        const auto undo = GpuPaintCanonicalPageBaseline::from_receipt(first_receipt, undo_revision);
        const auto redo = GpuPaintCanonicalPageBaseline::from_receipt(second_receipt, {1u, 1u, 5u, 4u});
        check(undo.valid() && redo.valid() &&
            gpu_paint_page_recovery_matches_current(undo, undo, 1u, 1u, roots) &&
            gpu_paint_page_recovery_matches_current(redo, redo, 1u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(first, undo, 1u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(second, redo, 1u, 1u, roots),
            "history relabelling lost exact recovery or reused an old revision");
        auto altered = second;
        altered.archive = first.archive;
        check(!gpu_paint_page_recovery_matches_current(altered, altered, 1u, 1u, roots),
            "equal but invalid tuples bypassed receipt/archive ownership");
        altered = second;
        altered.receipt.reset();
        check(!gpu_paint_page_recovery_matches_current(altered, altered, 1u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(second, second, 2u, 1u, roots) &&
            !gpu_paint_page_recovery_matches_current(second, second, 1u, 2u, roots) &&
            !gpu_paint_page_recovery_matches_current(second, second, 1u, 1u, roots + 1u),
            "unproved or different-mesh Page recovery admitted");
        check(leaves(*first_archive, first_archive->root(0u)->node) == "[2345]" &&
            second_archive->root(1u)->node == uniform(3u),
            "display validation mutated immutable paint");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "recovery validation retained a Page/history owner");
}

static void page_consumer_materialization_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 4u, source = 1u;
        auto baseline = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        GpuPaintArchiveInput input{source, {0u, 2u}, {uniform(2u), branch(source)}, {page(2u)}};
        auto archive = GpuPaintWorkingPageArchive::prepare(baseline, roots, source, {input});
        check(bool(archive), "Page consumer fixture");
        GpuPaintCanonicalPageReceipt receipt;
        const SurfacePaintRevision revision{1u, 1u, 2u, 1u};
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, revision, roots, SurfacePaintState::Unpainted, 1u, 1u,
            baseline->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::HeightRange,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "Page consumer receipt");
        SurfacePaintSparseStructuralStore store;
        GpuPaintCanonicalPageReceipt brush_receipt;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, revision, roots, SurfacePaintState::Unpainted, 1u, 1u,
            baseline->page_semantic_tree->identity,
            GpuPaintCanonicalPageAuthorityOperation::Brush, brush_receipt) ==
                GpuPaintTerminalPageCandidateStatus::Prepared &&
            brush_receipt.authority_eligible(),
            "drag brush Page receipt was not authority eligible");
        check(receipt.materialize_store(1024u, store) && store.revision() == revision &&
            store.identity().explicit_node_count == 6u, "Page consumer lost uniform/default/mixed roots");
        const auto before = store.snapshot_receipt();
        check(before.valid() && before.snapshot().nodes.front().key.facet_id == 0u &&
            before.snapshot().nodes.front().state == static_cast<SurfacePaintState>(2u), "Page consumer state mismatch");
        using Failure = GpuPaintPageMaterializationFailure;
        GpuPaintPageMaterializationReport report;
        constexpr size_t unlimited_scratch = std::numeric_limits<size_t>::max();
        const auto fresh_consumer = [&]() {
            GpuPaintCanonicalPageReceipt fresh;
            check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, revision, roots, SurfacePaintState::Unpainted, 1u, 1u,
                baseline->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::HeightRange,
                fresh) == GpuPaintTerminalPageCandidateStatus::Prepared, "fresh consumer receipt");
            return fresh;
        };
        {
            auto optional_consumer = fresh_consumer();
            const auto before_optional = surface_paint_host_memory().stats().used_bytes;
            {
                SurfacePaintSparseStructuralStore optional_store;
                check(optional_consumer.materialize_store(1024u, optional_store, nullptr, 1024u,
                    &report, true, nullptr, false) && !report.projection_cache_reused &&
                    report.root_cache_reused_roots == 1u && optional_store.identity() == before.identity(),
                    "optional complete projection lost its root cache or exact identity");
            }
            check(surface_paint_host_memory().stats().used_bytes == before_optional,
                "optional receipt retained a complete CPU hierarchy after its sole Store was destroyed");
            SurfacePaintSparseStructuralStore another_optional;
            check(optional_consumer.materialize_store(1024u, another_optional, nullptr, 1024u,
                &report, true, nullptr, false) && !report.projection_cache_reused &&
                report.root_cache_reused_roots == 1u,
                "optional receipt retained a full CPU result across consumers");
        }
        check(receipt.materialize_store(1024u, store, nullptr, 1u, &report) &&
            report.projection_cache_reused && store.identity() == before.identity(),
            "proved immutable projection did not bypass redundant root scratch");
        std::atomic<bool> cancelled{true};
        check(!receipt.materialize_store(1024u, store, &cancelled, unlimited_scratch, &report) &&
            report.failure == Failure::Cancelled && !report.semantic_verified &&
            report.host_rejections == 0u && store.identity() == before.identity(),
            "cancelled Page consumer changed the output Store or reported corruption");
        check(!fresh_consumer().materialize_store(1024u, store, nullptr, 1u, &report) &&
                report.failure == Failure::RootScratchLimit && report.facet == 2u &&
                store.identity() == before.identity() && store.revision() == revision,
            "speculative root scratch rejection modified the consumer Store or lost its cause");
        check(receipt.materialize_store(1024u, store, nullptr, 1024u) &&
                store.identity() == before.identity(),
            "bounded speculative projection changed the exact consumer value");
        check(!receipt.materialize_store(1u, store, nullptr, unlimited_scratch, &report) &&
            report.failure == Failure::NodeBudget && store.identity() == before.identity(),
            "Page consumer ignored node budget or changed output on failure");
        GpuPaintCanonicalPageReceipt empty_receipt;
        check(!empty_receipt.materialize_store(1024u, store, nullptr, unlimited_scratch, &report) &&
            report.failure == Failure::InvalidReceipt && store.identity() == before.identity(),
            "empty receipt diagnostic changed the Store");
        {
            // Deliberately corrupt only this private fixture's reference after
            // its semantic tree was sealed. The consumer must independently
            // reject the generation and preserve both original Page and Store.
            auto invalid_archive = std::make_shared<GpuPaintWorkingPageArchive>(*archive);
            ++invalid_archive->roots[invalid_archive->root_offset(2u)].node[3];
            GpuPaintCanonicalPageReceipt invalid_receipt;
            check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                invalid_archive, revision, roots, SurfacePaintState::Unpainted, 1u, 1u,
                baseline->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::HeightRange,
                invalid_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
                "malformed reference diagnostic fixture");
            check(!invalid_receipt.materialize_store(1024u, store, nullptr, unlimited_scratch, &report) &&
                report.failure == Failure::PageGeneration && report.detail == Failure::PageGeneration &&
                report.facet == 2u && report.page != UINT32_MAX && report.host_rejections == 0u &&
                store.identity() == before.identity(), "Page generation failure was confused with memory pressure");
        }
        check(fresh_consumer().materialize_store(1024u, store, nullptr, unlimited_scratch, &report) &&
            report.failure == Failure::None && report.semantic_verified && report.completed_nodes == 6u &&
            store.identity() == before.identity(), "failure diagnostics contaminated the next exact projection");
        check(gpu_paint_page_projection_minimum_bytes(109946860u, 8461756u) ==
                uint64_t(109946860u - 8461756u) * sizeof(SurfacePaintHierarchyNodeSnapshot) &&
            gpu_paint_page_projection_minimum_bytes(roots, roots) == 0u &&
            gpu_paint_page_projection_minimum_bytes(UINT64_MAX, 0u) == UINT64_MAX,
            "Page projection lower bound omitted roots incorrectly or overflowed");
        auto memory_limited_consumer = fresh_consumer();
        const auto memory = surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(memory.used_bytes);
        const bool prepared = memory_limited_consumer.materialize_store(1024u, store, nullptr, unlimited_scratch, &report);
        surface_paint_host_memory().set_limit(memory.limit_bytes);
        check(!prepared && report.failure == Failure::HostMemory && report.host_rejections > 0u &&
            store.identity() == before.identity() &&
            surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
            "Page consumer leaked rejected scratch, ignored host admission or reported data corruption");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "Page consumer leaked owners");
}

static void root_projection_fragment_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        using namespace PageHoverTest::large_oracle;
        const std::array<uint64_t, 4> gui07_nodes{6549u, 9u, 21u, 1u};
        check(admit_contour_patch_nodes(gui07_nodes.data(), gui07_nodes.size()) == 6580u,
            "unbalanced GUI07 root must borrow unused patch node quota");
        const std::array<uint64_t, 4> over_limit{16382u, 1u, 1u, 1u};
        bool rejected = false;
        try { admit_contour_patch_nodes(over_limit.data(), over_limit.size()); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected, "unbalanced admission must retain the total 16384-node limit");
        TriangleMesh mesh;
        mesh.its.vertices = {Vec3f(0,0,0), Vec3f(1,0,0), Vec3f(0,1,0), Vec3f(0,0,1)};
        mesh.its.indices = {Vec3i32(0,1,2), Vec3i32(0,3,1), Vec3i32(1,3,2), Vec3i32(0,2,3)};
        SurfacePaintFacetTopology topology; PaintTopologyBuildReport topology_report;
        check(surface_paint_build_facet_topology(mesh.its, topology, topology_report) == PaintTopologyBuildResult::Success,
            "unbalanced endpoint source topology");
        for (uint32_t depth : {6u, 7u}) {
            const auto origin = CanonicalPageSource::create_default(4u, SurfacePaintState::Unpainted);
            const auto base = origin->source_page_capacity;
            const uint32_t pages = (uint32_t(1u) << (2u * depth)) / 3u;
            GpuPaintArchiveInput input; input.base_page_capacity = base;
            input.facets = {0u, 1u, 2u};
            input.roots = {branch(base), branch(base + pages), branch(base + pages + 1u)};
            input.pages.resize(pages + 3u);
            uint32_t level_begin = 0u, level_count = 1u;
            for (uint32_t level = 0u; level < depth; ++level) {
                const uint32_t next_begin = level_begin + level_count;
                for (uint32_t i = 0u; i < level_count; ++i) {
                    auto value = page(i % 6u);
                    if (level + 1u < depth) for (uint32_t child = 0u; child < 4u; ++child) {
                        const auto node = branch(base + next_begin + i * 4u + child);
                        std::copy(node.begin(), node.end(), value.begin() + child * 4u);
                    }
                    input.pages[level_begin + i] = value;
                }
                level_begin = next_begin; level_count *= 4u;
            }
            input.pages[pages] = page(1u); input.pages[pages + 1u] = page(2u); input.pages[pages + 2u] = page(3u);
            const auto child = branch(base + pages + 2u);
            std::copy(child.begin(), child.end(), input.pages[pages + 1u].begin());
            const auto archive = GpuPaintWorkingPageArchive::prepare(origin, 4u, base, {input});
            GpuPaintCanonicalPageReceipt receipt;
            check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, {1u,1u,2u,1u}, 4u, SurfacePaintState::Unpainted, 1u, 1u,
                origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush, receipt) ==
                    GpuPaintTerminalPageCandidateStatus::Prepared, "unbalanced endpoint Page receipt");
            check(archive->root(0u)->logical_digest.explicit_node_count == (depth == 6u ? 5461u : 21845u),
                "unbalanced endpoint fixture must contain the actual large mixed root");
            production_contour_detail::Controls controls;
            SurfacePaintHostMemoryScope scratch(production_contour_detail::scratch_bytes);
            rejected = false;
            try {
                production_contour_detail::Patch patch(mesh, topology, receipt, 2u, []{});
                check(patch.endpoint({0,0}) == mesh.its.vertices[1], "independently decoded endpoint differs");
            } catch (const std::runtime_error& error) {
                rejected = true;
                check(depth == 7u && std::string(error.what()).find("patch metadata node budget") != std::string::npos,
                    "in-budget unbalanced patch rejected or over-budget refusal lost its cause");
            }
            check(rejected == (depth == 7u) && scratch.valid && scratch.peak_bytes <= production_contour_detail::scratch_bytes,
                "endpoint patch admission must retain its shared node and scratch limits");
        }
    }
    {
        constexpr uint32_t roots = 4u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        auto first = GpuPaintWorkingPageArchive::prepare(origin, roots, source,
            {{source, {0u, 1u}, {branch(source), branch(source + 1u)}, {page(2u), page(3u)}}});
        GpuPaintCanonicalPageReceipt receipt;
        check(first && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            first, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "fragment first receipt");
        std::atomic<bool> cancel{false};
        GpuPaintPageMaterializationReport report;
        size_t callbacks = 0u;
        check(!receipt.prewarm_root_fragments(0u, 64u, &cancel, 1024u, &report, nullptr,
            [&](const SurfacePaintHierarchySnapshot& fragment) {
                check(surface_paint_hierarchy_snapshot_is_valid(fragment) &&
                    fragment.nodes.front().key.facet_id == 0u, "fragment callback received an incomplete root");
                ++callbacks; cancel.store(true); return true;
            }) && report.failure == GpuPaintPageMaterializationFailure::Cancelled &&
            report.root_fragment_visited == 1u && report.root_fragment_cursor == 1u &&
            report.root_cache_stored_roots == 1u && callbacks == 1u,
            "cancel discarded a completed fragment or continued the cancelled root queue");
        auto second = GpuPaintWorkingPageArchive::prepare(first, roots, source,
            {{source + first->page_capacity(), {1u}, {branch(source + first->page_capacity())}, {page(4u)}}});
        GpuPaintCanonicalPageReceipt next;
        check(second && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            second, {1u, 1u, 3u, 2u}, roots, SurfacePaintState::Unpainted, 2u, 2u,
            first->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            next) == GpuPaintTerminalPageCandidateStatus::Prepared, "fragment second receipt");
        cancel.store(false);
        check(next.prewarm_root_fragments(0u, 64u, &cancel, 1024u, &report) &&
            report.root_cache_reused_roots >= 1u && report.root_cache_stored_roots >= 1u &&
            report.root_fragment_cursor == report.root_fragment_total && report.root_fragment_visited == 3u,
            "new revision failed to reuse a cancelled predecessor's completed root");
        {
            std::vector<SurfacePaintHierarchySnapshot> expected, actual;
            check(next.prewarm_root_fragments(0u, 64u, nullptr, 1024u, &report, nullptr,
                [&](const auto& fragment) { expected.push_back(fragment); return true; }), "reference cached roots");
            const auto retained_before = GpuPaintCanonicalRootProjectionCache::globally_retained_bytes();
            GpuPaintRootFragmentPrewarmOptions diagnostic;
            diagnostic.retain_folded_projection = false;
            GpuPaintRootFragmentWorkerOptions worker;
            worker.reader_cache_blocks = 1u;
            SurfacePaintHostMemoryScope bounded_diagnostic(8u << 20u);
            check(next.prewarm_root_fragments_continuous(0u, nullptr, 1024u, worker, &report, nullptr,
                [&](const auto& fragment) { actual.push_back(fragment); return true; }, diagnostic) && actual == expected &&
                report.root_cache_stored_roots == 0u && report.root_cache_reused_roots == 0u &&
                report.reader_cache_selected_blocks <= 1u && bounded_diagnostic.valid &&
                GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() == retained_before,
                "diagnostic root projection changed roots, used shared cache or exceeded one reader block");
            check(next.prewarm_root_fragments_continuous(0u, nullptr, 1u, worker, &report, nullptr, {}, diagnostic) &&
                report.root_fragment_projected == 0u && report.root_fragment_root_scratch_skipped == 3u &&
                GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() == retained_before,
                "diagnostic projection bypassed root scratch or modified the shared cache");
            const auto memory = surface_paint_host_memory().stats();
            surface_paint_host_memory().set_limit(memory.used_bytes);
            const bool denied = next.prewarm_root_fragments_continuous(0u, nullptr, 1024u, worker, &report, nullptr, {}, diagnostic);
            surface_paint_host_memory().set_limit(memory.limit_bytes);
            check(denied && report.root_fragment_projected == 0u && report.root_fragment_host_memory_skipped == 3u &&
                report.host_rejections > 0u && surface_paint_host_memory().stats().used_bytes == memory.used_bytes &&
                GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() == retained_before,
                "diagnostic projection bypassed low-memory admission or changed retained owners");
            const std::array<uint32_t, 2> requested_roots{0u, 1u};
            auto resident_diagnostic = diagnostic;
            resident_diagnostic.resident_facets = requested_roots.data();
            resident_diagnostic.resident_facet_count = requested_roots.size();
            size_t delivered = 0u;
            resident_diagnostic.current_root_consumer = [&](const auto&, uint32_t, bool resident) {
                check(resident, "diagnostic callback must remain resident-only"); ++delivered; return true;
            };
            check(next.prewarm_root_fragments_continuous(SIZE_MAX, nullptr, 1u, worker, &report, nullptr, {}, resident_diagnostic) &&
                delivered == 0u && report.root_fragment_consumer_calls == 0u && report.root_fragment_consumer_skipped == 0u &&
                report.root_fragment_root_scratch_skipped == requested_roots.size() &&
                report.root_fragment_last_skipped_failure == GpuPaintPageMaterializationFailure::RootScratchLimit &&
                report.root_fragment_last_skipped_facet == requested_roots.back() &&
                report.root_fragment_resident_cursor == requested_roots.size(),
                "completed optional root schedule must retain its missing-callback scratch refusal evidence");
            resident_diagnostic.current_root_consumer = [&](const auto&, uint32_t, bool) { ++delivered; return false; };
            check(next.prewarm_root_fragments_continuous(SIZE_MAX, nullptr, 1024u, worker, &report, nullptr, {}, resident_diagnostic) &&
                delivered == requested_roots.size() && report.root_fragment_consumer_calls == requested_roots.size() &&
                report.root_fragment_consumer_skipped == requested_roots.size() && report.root_fragment_root_scratch_skipped == 0u &&
                GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() == retained_before,
                "consumer refusal must remain distinct from a skipped Page root projection");
            std::atomic<bool> stopped{true};
            check(!next.prewarm_root_fragments_continuous(0u, &stopped, 1024u, worker, &report, nullptr, {}, diagnostic) &&
                report.failure == GpuPaintPageMaterializationFailure::Cancelled,
                "diagnostic projection bypassed cancellation");
        }
        {
            SurfacePaintHostMemoryScope bounded_warm(24u << 20u);
            check(next.prewarm_root_fragments(0u, 64u, nullptr, 32u * 1024u, &report, nullptr,
                    [](const SurfacePaintHierarchySnapshot&) { return false; }) &&
                report.failure == GpuPaintPageMaterializationFailure::None &&
                report.root_fragment_skipped == 3u && report.root_fragment_consumer_skipped == 3u &&
                report.root_fragment_projected == 3u && report.root_cache_reused_roots == 3u &&
                bounded_warm.valid && bounded_warm.peak_bytes <= (24u << 20u) &&
                report.reader_cache_limit_bytes <= GpuPaintArchiveReadCursor::max_cache_bytes,
                "optional compatibility refusal invalidated Page fragments or exceeded its bounded worker quota");
        }
        SurfacePaintSparseStructuralStore projected;
        check(next.materialize_store(1024u, projected, nullptr, 1024u, &report, true) &&
            report.root_cache_reused_roots == 2u && report.root_cache_reused_nodes == 10u &&
            projected.revision().commit_revision == 3u && report.semantic_verified,
            "final projection failed to consume exact warmed root fragments");
        const auto preserved = projected.identity();
        // Same root words/digest, a different immutable Page owner: hashing
        // alone would wrongly reuse the old colors. Exact dependency proof misses.
        auto corrupted = std::make_shared<GpuPaintWorkingPageArchive>(*second);
        const auto* root = corrupted->root(1u);
        const uint32_t block = (root->node[2] - source) / kGpuPaintArchivePagesPerBlock;
        auto altered = std::make_shared<GpuPaintWorkingPageArchive::Block>(*corrupted->blocks[block]);
        const uint32_t offset = (root->node[2] - source) % kGpuPaintArchivePagesPerBlock;
        (*altered)[offset][0] = 5u;
        corrupted->blocks[block] = altered;
        GpuPaintCanonicalPageReceipt bad;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            corrupted, {1u, 1u, 4u, 3u}, roots, SurfacePaintState::Unpainted, 3u, 3u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            bad) == GpuPaintTerminalPageCandidateStatus::Prepared, "fragment corruption fixture");
        check(!bad.materialize_store(1024u, projected, nullptr, 1024u, &report, true) &&
            report.failure == GpuPaintPageMaterializationFailure::RootDigest &&
            projected.identity() == preserved, "root fragment hash bypassed changed Page payload ownership");
        const auto cache = origin->canonical_source->root_projection_cache();
        cache->clear();
        check(next.prewarm_root_fragments(0u, 64u, nullptr, 1u, &report) &&
            report.root_fragment_skipped == 3u && report.root_fragment_root_scratch_skipped == 3u &&
            report.root_fragment_attempted == 3u && report.root_fragment_projected == 0u &&
            report.root_fragment_cursor == 3u &&
            report.root_cache_stored_roots == 0u,
            "oversize roots blocked bounded fragment progress");
        SurfacePaintBackgroundWorkControl work;
        work.pause_for_ms(1000u);
        cancel.store(true);
        check(!next.prewarm_root_fragments(0u, 64u, &cancel, 1024u, &report, &work) &&
            report.failure == GpuPaintPageMaterializationFailure::Cancelled,
            "paused fragment work failed to observe cancellation");
        check(GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() <=
            GpuPaintCanonicalRootProjectionCache::budget_bytes, "fragment aggregate budget exceeded");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "source-owned fragments retained a source/Page cycle or leaked ledger charges");
}

static void root_projection_cold_rewarm_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 3u, changed_roots = 2u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, roots, source,
            {{source, {0u, 1u}, {branch(source), branch(source + 1u)}, {page(2u), page(3u)}}});
        GpuPaintCanonicalPageReceipt hot_receipt;
        check(hot && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            hot, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            hot_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
            "cold rewarm hot receipt");
        const auto identity = hot_receipt.page_semantic_identity();
        const auto cache = origin->canonical_source->root_projection_cache();
        GpuPaintPageMaterializationReport report;
        {
            SurfacePaintHostMemoryScope bounded_warm(24u << 20u);
            check(hot_receipt.prewarm_root_fragments(0u, changed_roots, nullptr, 32u * 1024u, &report) &&
                report.root_fragment_visited == changed_roots && report.root_cache_stored_roots == changed_roots &&
                report.root_cache_reused_roots == 0u && bounded_warm.valid &&
                bounded_warm.peak_bytes <= (24u << 20u), "hot root fragments were not warmed within quota");
        }
        const auto hot_cache_bytes = cache->retained_bytes();
        check(hot_cache_bytes > 0u && GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() <=
            GpuPaintCanonicalRootProjectionCache::budget_bytes, "hot fragment cache exceeded aggregate budget");
        std::vector<std::weak_ptr<const GpuPaintWorkingPageArchive::Block>> raw_owners;
        for (const auto& block : hot->blocks)
            if (block) raw_owners.emplace_back(block);
        check(!raw_owners.empty(), "cold rewarm fixture has no raw payload");

        // Exercise the public owner path: only a proved physical migration
        // may invoke the receipt's private cold rebind and publish its owner.
        GpuPaintCanonicalStoreOwner owner;
        GpuPaintCanonicalStoreShadowReport shadow;
        check(owner.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
                origin, {1u, 1u, 1u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "cold rewarm initial Page owner");
        {
            auto published = std::make_shared<GpuPaintCanonicalPageReceipt>(hot_receipt);
            const auto retention = owner.preflight_page_publication(published, published->revision(), identity);
            GpuPaintCanonicalStorePublicationToken transaction;
            check(owner.publish_terminal_page_transaction(published, published->revision(), identity,
                    8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
                owner.commit_page_publication(transaction), "cold rewarm hot Page publication");
        }
        auto hot_checkpoint = owner.current();
        GpuPaintCanonicalStoreHistoryPreflight before_cold;
        GpuPaintCanonicalPageBaseline history_target;
        check(owner.prepare_page_history_transition_to_value(hot_checkpoint, before_cold, history_target, shadow) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && before_cold.armed(),
            "exact hot checkpoint preflight");
        auto completed = std::make_shared<std::promise<void>>();
        auto completion = completed->get_future();
        GpuPaintCanonicalStoreColdHistoryReport cold_report;
        auto preparation = owner.prepare_cold_history(cold_report, [completed] { completed->set_value(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        check(preparation && completion.wait_until(deadline) == std::future_status::ready &&
            owner.poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
            "cold rewarm physical migration worker failed");
        {
            GpuPaintCanonicalStorePublicationToken transaction;
            check(owner.adopt_cold_history(preparation, transaction, cold_report) &&
                owner.commit_page_publication(transaction), "cold rewarm physical adoption failed");
        }
        const auto cold_baseline = owner.current_page_baseline();
        const auto cold = cold_baseline.archive;
        check(cold_baseline.valid() && cold_baseline.receipt && cold != hot &&
            cold->cold_origin.lock() == hot && cold->canonical_source == hot->canonical_source &&
            std::none_of(cold->blocks.begin(), cold->blocks.end(), [](const auto& block) { return bool(block); }) &&
            cold_baseline.revision == hot_receipt.revision() && cold_baseline.semantic_identity == identity &&
            owner.history_size() == 1u && owner.history_cursor() == 1u &&
            cache == cold->canonical_source->root_projection_cache(),
            "cold migration did not preserve the exact receipt/source/history lineage");
        check(owner.commit_history_transition(before_cold, shadow) == GpuPaintCanonicalStoreShadowStatus::Stale &&
            owner.current_page_baseline().archive == cold && owner.history_cursor() == 1u,
            "physical cold migration did not invalidate an older history preflight epoch");
        GpuPaintCanonicalStoreHistoryPreflight to_cold;
        check(owner.prepare_page_history_transition_to_value(hot_checkpoint, to_cold, history_target, shadow) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && to_cold.armed() &&
            history_target.archive == cold && history_target.receipt == cold_baseline.receipt &&
            owner.commit_history_transition(to_cold, shadow) == GpuPaintCanonicalStoreShadowStatus::NoChange &&
            owner.current_page_baseline().archive == cold && owner.history_cursor() == 1u,
            "external hot checkpoint did not resolve the exact retained verified cold value");
        hot_checkpoint.reset(); // No raw owner may survive the weak-cache regression below.
        GpuPaintCanonicalPageReceipt cold_receipt = *cold_baseline.receipt;

        // The cache survives the owner switch, but its weak raw dependencies
        // must neither keep the old payload alive nor authorize a cold hit.
        const auto before_raw_release = surface_paint_host_memory().stats().used_bytes;
        hot_receipt = {};
        hot.reset();
        preparation.reset(); // Signals retirement of the worker's frozen hot graph.
        while (std::any_of(raw_owners.begin(), raw_owners.end(), [](const auto& raw) { return !raw.expired(); }) &&
            std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (const auto& raw : raw_owners)
            check(raw.expired(), "hot fragment cache retained a migrated raw Page owner");
        check(cache->retained_bytes() == hot_cache_bytes &&
            surface_paint_host_memory().stats().used_bytes < before_raw_release,
            "cold migration retained raw ledger capacity or discarded completed fragments");
        // Drop the observation weak owners too: cache eviction now owns the
        // last weak control block left by the retired raw archive allocator.
        raw_owners.clear();
        {
            SurfacePaintHostMemoryScope bounded_warm(24u << 20u);
            const bool warmed = cold_receipt.prewarm_root_fragments(0u, changed_roots, nullptr,
                32u * 1024u, &report);
            check(warmed &&
                report.root_fragment_visited == changed_roots && report.root_cache_reused_roots == 0u &&
                report.root_cache_stored_roots == changed_roots && report.reader_cold_blocks > 0u &&
                bounded_warm.valid && bounded_warm.used_bytes == 0u && bounded_warm.rejected_bytes == 0u &&
                bounded_warm.peak_bytes <= (24u << 20u) && cache->retained_bytes() == hot_cache_bytes,
                "cold rewarm reused stale raw proof or released old weak-control ledger charges into the new quota");
        }
        {
            SurfacePaintHostMemoryScope bounded_warm(24u << 20u);
            check(cold_receipt.prewarm_root_fragments(0u, changed_roots, nullptr, 32u * 1024u, &report) &&
                report.root_cache_reused_roots == changed_roots && report.root_cache_reused_nodes == 10u &&
                report.root_cache_stored_roots == 0u && report.reader_cold_blocks == 0u &&
                bounded_warm.valid && bounded_warm.peak_bytes <= (24u << 20u),
                "completed cold fragments were not consumed by exact owner hits");
        }
        SurfacePaintSparseStructuralStore projected;
        check(cold_receipt.materialize_store(1024u, projected, nullptr, 1024u, &report, true, nullptr, false) &&
            report.root_cache_reused_roots == changed_roots && report.root_cache_reused_nodes == 10u &&
            report.reader_cold_blocks == 0u && !report.projection_cache_reused && report.semantic_verified &&
            report.completed_nodes == 10u && projected.revision().commit_revision == 2u &&
            cold_receipt.page_semantic_identity() == identity &&
            GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() <=
                GpuPaintCanonicalRootProjectionCache::budget_bytes,
            "final CPU projection did not consume exact cold fragments and verify the complete Page identity");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "cold fragment rewarm retained a source/raw/cold owner or leaked ledger charges");
}

static void root_projection_rotated_prewarm_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 8u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < roots; ++facet) {
            input.facets.push_back(facet);
            if (facet < 5u) input.roots.push_back(uniform(1u));
            else {
                input.roots.push_back(branch(source + uint32_t(input.pages.size())));
                input.pages.push_back(page(facet % 6u));
            }
        }
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        GpuPaintCanonicalPageReceipt receipt;
        check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "rotated fragment receipt");
        GpuPaintRootFragmentPrewarmOptions options;
        options.max_metadata_visits = 4u;
        options.skip_uniform_roots = options.skip_checkpoint_duplicates = true;
        GpuPaintPageMaterializationReport report;
        {
            SurfacePaintHostMemoryScope bounded_warm(24u << 20u);
            check(receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
                report.root_fragment_cursor == 4u && report.root_fragment_visited == 4u &&
                report.root_fragment_attempted == 0u && report.root_fragment_projected == 0u &&
                report.root_fragment_uniform_skipped == 4u &&
                report.root_fragment_checkpoint_next_index == 4u && report.root_fragment_canonical_next_index == 0u &&
                report.root_cache_stored_roots == 0u && bounded_warm.valid && bounded_warm.peak_bytes == 0u,
                "uniform metadata consumed mixed-root budget or allocated a CPU fragment");
        }
        check(receipt.prewarm_root_fragments(4u, 1u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.root_fragment_visited == 2u && report.root_fragment_projected == 1u &&
            report.root_fragment_uniform_skipped == 1u && report.root_fragment_cursor == 6u &&
            report.facet == 5u && report.root_fragment_checkpoint_next_index == 6u,
            "root limit failed to count actual folds independently of metadata visits");
        // A new request starts from the numeric hint; it holds no old receipt,
        // and rotation changes order only. Cursor then continues that fixed plan.
        options.checkpoint_start_index = report.root_fragment_checkpoint_next_index;
        options.canonical_start_index = 3u;
        check(receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.facet == 6u && report.root_fragment_cursor == 1u && report.root_fragment_projected == 1u &&
            report.root_fragment_checkpoint_next_index == 7u && report.root_fragment_canonical_next_index == 3u,
            "next request rescanned the checkpoint prefix instead of its rotation hint");
        check(receipt.prewarm_root_fragments(1u, 8u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.root_fragment_cursor == 5u && report.root_fragment_visited == 4u &&
            report.root_fragment_projected == 1u && report.root_fragment_uniform_skipped == 3u &&
            report.root_fragment_checkpoint_next_index == 3u,
            "checkpoint rotation failed to wrap or respect the metadata cap");
        check(receipt.prewarm_root_fragments(roots, 8u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.root_fragment_visited == 4u && report.root_fragment_canonical_visited == 4u &&
            report.root_fragment_projected == 0u && report.root_fragment_duplicate_skipped == 4u &&
            report.root_fragment_canonical_next_index == 7u && report.root_fragment_checkpoint_next_index == 6u,
            "canonical rotation folded checkpoint duplicates or ignored its independent hint");
        check(receipt.prewarm_root_fragments(roots + 4u, 8u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.root_fragment_cursor == report.root_fragment_total && report.root_fragment_duplicate_skipped == 4u &&
            report.root_fragment_canonical_next_index == 3u && report.root_fragment_projected == 0u,
            "canonical rotation failed to wrap and finish its immutable manifest");
        // A count change normalizes hints. It grants no cache reuse proof.
        auto next = GpuPaintWorkingPageArchive::prepare(archive, roots, source,
            {{source + archive->page_capacity(), {7u}, {uniform(2u)}, {}}});
        GpuPaintCanonicalPageReceipt next_receipt;
        check(next && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            next, {1u, 1u, 3u, 2u}, roots, SurfacePaintState::Unpainted, 2u, 2u,
            archive->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            next_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared &&
            next_receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.root_fragment_checkpoint_total == 1u && report.root_fragment_checkpoint_visited == 1u &&
            report.root_fragment_checkpoint_next_index == 0u && report.root_fragment_canonical_visited == 3u &&
            report.root_fragment_uniform_skipped == 3u && report.root_fragment_projected == 1u && report.facet == 5u,
            "new-revision rotation hints did not normalize to the current manifests");
        SurfacePaintSparseStructuralStore projected;
        check(next_receipt.materialize_store(1024u, projected, nullptr, 1024u, &report, true, nullptr, false) &&
            report.semantic_verified && projected.revision().commit_revision == 3u,
            "rotated optional schedule changed final Page identity/projection");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "rotated metadata scheduler retained a Page/fragment owner");
}

static void root_projection_recoverable_budget_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        auto origin = CanonicalPageSource::create_default(2u, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, 2u, source,
            {{source, {0u, 1u}, {branch(source), uniform(2u)}, {page(3u)}}});
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> migrated;
        check(hot && GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, migrated) && migrated.size() == 1u,
            "budget skip cold fixture");
        const auto cold = migrated.front();
        GpuPaintCanonicalPageReceipt receipt;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            cold, {1u, 1u, 2u, 1u}, 2u, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "budget skip receipt");
        GpuPaintPageMaterializationReport report;
        {
            SurfacePaintHostMemoryScope tiny_scope(256u);
            check(receipt.prewarm_root_fragments(0u, 2u, nullptr, 32u * 1024u, &report) &&
                report.failure == GpuPaintPageMaterializationFailure::None &&
                report.root_fragment_host_memory_skipped == 1u && report.root_fragment_attempted == 2u &&
                report.root_fragment_projected == 1u &&
                report.root_fragment_visited == 2u && report.root_fragment_cursor == 2u &&
                report.reader_memory_denied_blocks == 1u && report.reader_failed_blocks == 1u &&
                report.root_fragment_last_skipped_failure == GpuPaintPageMaterializationFailure::HostMemory &&
                report.root_fragment_last_skipped_facet == 0u && report.root_fragment_last_skipped_page != UINT32_MAX &&
                tiny_scope.valid && tiny_scope.used_bytes == 0u && tiny_scope.rejected_bytes > 0u &&
                tiny_scope.peak_bytes <= 256u,
                "typed cold-reader quota refusal rejected all following roots or escaped scratch accounting");
        }
        // A generous retry must verify the root and may then consume its exact
        // cache fragment. Cache output copying remains charged to worker TLS.
        check(receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report) &&
            report.root_fragment_projected == 1u && report.reader_cold_blocks > 0u && report.root_cache_stored_roots == 1u,
            "budget-skipped root could not be retried and verified");
        {
            SurfacePaintHostMemoryScope tiny_scope(64u);
            check(receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report) &&
                report.root_fragment_host_memory_skipped == 1u && report.root_fragment_attempted == 1u &&
                report.root_fragment_projected == 0u &&
                report.root_cache_reused_roots == 0u && report.reader_failed_blocks == 0u &&
                tiny_scope.valid && tiny_scope.used_bytes == 0u && tiny_scope.rejected_bytes > 0u,
                "cache hit copied its CPU fragment outside the worker scratch quota");
        }
        // A real structural failure must not be swallowed after a previous
        // optional allocation refusal on the same thread.
        auto damaged = std::make_shared<GpuPaintWorkingPageArchive>(*hot);
        const auto* root = damaged->root(0u);
        const uint32_t block = (root->node[2] - source) / kGpuPaintArchivePagesPerBlock;
        auto payload = std::make_shared<GpuPaintWorkingPageArchive::Block>(*damaged->blocks[block]);
        (*payload)[(root->node[2] - source) % kGpuPaintArchivePagesPerBlock][17] += 1u;
        damaged->blocks[block] = payload;
        GpuPaintCanonicalPageReceipt bad;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            damaged, {1u, 1u, 2u, 2u}, 2u, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            bad) == GpuPaintTerminalPageCandidateStatus::Prepared &&
            !bad.prewarm_root_fragments(0u, 2u, nullptr, 32u * 1024u, &report) &&
            report.failure == GpuPaintPageMaterializationFailure::PageGeneration &&
            report.detail == GpuPaintPageMaterializationFailure::PageGeneration &&
            report.root_fragment_cursor == 0u && report.root_fragment_host_memory_skipped == 0u,
            "stale rejection counters downgraded corrupt Page generation to an optional skip");
        (*payload)[(root->node[2] - source) % kGpuPaintArchivePagesPerBlock][17] -= 1u;
        (*payload)[(root->node[2] - source) % kGpuPaintArchivePagesPerBlock][18] = 1u;
        check(!bad.prewarm_root_fragments(0u, 2u, nullptr, 32u * 1024u, &report) &&
            report.failure == GpuPaintPageMaterializationFailure::PageFormat && report.root_fragment_cursor == 0u &&
            report.root_fragment_host_memory_skipped == 0u, "Page format corruption was downgraded to an optional skip");
        payload->clear();
        check(!bad.prewarm_root_fragments(0u, 2u, nullptr, 32u * 1024u, &report) &&
            report.failure == GpuPaintPageMaterializationFailure::ArchiveRead && report.root_fragment_cursor == 0u &&
            report.reader_memory_denied_blocks == 0u && report.root_fragment_host_memory_skipped == 0u,
            "missing archive data was classified as an optional memory refusal");
        GpuPaintRootFragmentPrewarmOptions options;
        options.skip_uniform_roots = true;
        auto corrupt_uniform = std::make_shared<GpuPaintWorkingPageArchive>(*hot);
        corrupt_uniform->roots[1u].node[0] = 3u; // Keep the old logical digest.
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            corrupt_uniform, {1u, 1u, 2u, 2u}, 2u, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            bad) == GpuPaintTerminalPageCandidateStatus::Prepared &&
            !bad.prewarm_root_fragments(1u, 2u, nullptr, 32u * 1024u, &report, nullptr, {}, options) &&
            report.failure == GpuPaintPageMaterializationFailure::RootDigest && report.root_fragment_cursor == 1u &&
            report.root_fragment_uniform_skipped == 0u,
            "uniform metadata optimization hid a root digest corruption");
        // Within one call, an earlier private-reader budget refusal leaves
        // cumulative statistics nonzero. A later corruption must still reject.
        auto split_origin = CanonicalPageSource::create_default(2u, SurfacePaintState::Unpainted);
        const auto split_source = split_origin->source_page_capacity;
        const auto second_slot = split_source + kGpuPaintArchivePagesPerBlock;
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto split_hot = GpuPaintWorkingPageArchive::prepare(split_origin, 2u, split_source,
            {{split_source, {0u}, {branch(split_source)}, {page(2u)}},
             {second_slot, {1u}, {branch(second_slot)}, {page(4u)}}}, stable);
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> split_migrated;
        check(split_hot && GpuPaintWorkingPageArchive::prepare_cold_history({split_hot}, {}, split_migrated) &&
            split_migrated.size() == 1u, "same-call denial/corruption fixture migration");
        auto split_bad = std::make_shared<GpuPaintWorkingPageArchive>(*split_migrated.front());
        const auto* split_root = split_bad->root(1u);
        const uint32_t split_block = (split_root->node[2] - split_source) / kGpuPaintArchivePagesPerBlock;
        auto split_payload = std::make_shared<GpuPaintWorkingPageArchive::Block>(*split_hot->blocks[split_block]);
        (*split_payload)[(split_root->node[2] - split_source) % kGpuPaintArchivePagesPerBlock][17] += 1u;
        split_bad->blocks[split_block] = split_payload;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            split_bad, {1u, 1u, 2u, 1u}, 2u, SurfacePaintState::Unpainted, 1u, 1u,
            split_origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            bad) == GpuPaintTerminalPageCandidateStatus::Prepared, "same-call denial/corruption receipt");
        {
            SurfacePaintHostMemoryScope tiny_scope(256u);
            check(!bad.prewarm_root_fragments(0u, 2u, nullptr, 32u * 1024u, &report) &&
                report.failure == GpuPaintPageMaterializationFailure::PageGeneration &&
                report.detail == GpuPaintPageMaterializationFailure::PageGeneration && report.facet == 1u &&
                report.root_fragment_host_memory_skipped == 1u && report.root_fragment_attempted == 2u &&
                report.root_fragment_visited == 1u &&
                report.root_fragment_cursor == 1u && report.reader_memory_denied_blocks == 1u &&
                report.reader_failed_blocks == 1u && tiny_scope.rejected_bytes > 0u &&
                tiny_scope.valid && tiny_scope.used_bytes == 0u,
                "prior same-call budget refusal swallowed subsequent corrupt Page generation");
        }
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "recoverable budget skips retained tracked scratch or cache owners");
}

static void root_projection_continuous_worker_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 8u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < roots; ++facet) {
            input.facets.push_back(facet); input.roots.push_back(branch(source + facet));
            input.pages.push_back(page(facet % 6u));
        }
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> migrated;
        check(hot && GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, migrated), "continuous cold fixture");
        GpuPaintCanonicalPageReceipt receipt;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            migrated.front(), {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "continuous receipt");
        const auto identity = receipt.page_semantic_identity();
        const auto cache = origin->canonical_source->root_projection_cache();
        GpuPaintRootFragmentWorkerOptions worker;
        worker.root_limit = 1u; worker.slice_time_us = 1u; worker.progress_interval_us = 1u;
        GpuPaintRootFragmentPrewarmOptions scheduling;
        scheduling.max_metadata_visits = 1u;
        GpuPaintPageMaterializationReport report;
        size_t consumed = 0u, published = 0u, last_cursor = 0u;
        const auto calling_thread = std::this_thread::get_id();
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, [&](const SurfacePaintHierarchySnapshot& fragment) {
                    check(std::this_thread::get_id() == calling_thread &&
                        surface_paint_hierarchy_snapshot_is_valid(fragment), "continuous worker escaped its thread/root proof");
                    ++consumed;
                    // Force decoder work across slice boundaries: only the
                    // persistent private reader may satisfy later Page reads.
                    cache->clear();
                    return true;
                }, scheduling, [&](const GpuPaintPageMaterializationReport& progress) {
                    check(progress.root_fragment_cursor > last_cursor &&
                        progress.root_fragment_visited == progress.root_fragment_cursor &&
                        progress.root_fragment_projected == progress.root_fragment_cursor &&
                        progress.root_fragment_worker_slices == progress.root_fragment_cursor &&
                        progress.root_fragment_progress_publications == published + 1u,
                        "continuous progress reset or double-counted a slice");
                    last_cursor = size_t(progress.root_fragment_cursor); ++published;
                }) && report.root_fragment_cursor == roots * 2u && consumed == roots * 2u &&
                report.root_fragment_attempted == roots * 2u && report.root_fragment_projected == roots * 2u &&
                report.root_fragment_worker_slices == roots * 2u && report.root_fragment_progress_publications == published &&
                report.completed_nodes == roots * 10u && report.reader_cold_blocks == 1u &&
                report.reader_cold_cached_pages == roots * 2u - 1u && report.reader_cache_allocated_blocks == 1u &&
                report.reader_cache_selected_blocks == 2u && report.reader_cache_limit_bytes ==
                    2u * (uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage) + 32u) &&
                scope.valid && scope.used_bytes == 0u && scope.peak_bytes <= (24u << 20u),
                "continuous worker rebuilt its reader, double-counted counters, or leaked quota ownership");
        }
        {
            SurfacePaintHostMemoryScope scope(256u);
            check(receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling) && report.root_fragment_cursor == roots * 2u &&
                report.root_fragment_host_memory_skipped == roots * 2u &&
                report.root_fragment_attempted == roots * 2u && report.root_fragment_projected == 0u &&
                report.reader_memory_denied_blocks == roots * 2u && scope.rejected_bytes > 0u &&
                scope.valid && scope.used_bytes == 0u && scope.peak_bytes <= 256u,
                "continuous per-root budget skips lost progress or invalidated the one worker scope");
        }
        auto damaged = std::make_shared<GpuPaintWorkingPageArchive>(*migrated.front());
        damaged->roots[1u].node[3] += 1u;
        GpuPaintCanonicalPageReceipt bad;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            damaged, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            bad) == GpuPaintTerminalPageCandidateStatus::Prepared, "continuous structural failure fixture");
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(!bad.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling) && report.failure == GpuPaintPageMaterializationFailure::PageGeneration &&
                report.root_fragment_cursor == 1u && report.root_fragment_visited == 1u &&
                report.root_fragment_projected == 1u && report.root_fragment_worker_slices == 2u &&
                report.root_fragment_checkpoint_next_index == 1u && report.root_fragment_total == roots * 2u &&
                report.root_cache_retained_bytes == cache->retained_bytes() &&
                scope.valid && scope.used_bytes == 0u, "continuous structural failure discarded completed progress/cache evidence");
        }
        check(receipt.page_semantic_identity() == identity && receipt.revision().commit_revision == 2u,
            "continuous fragments changed Page authority");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "continuous worker retained an archive/source or tracked private reader");
}

static void add_resident_archive_tree(GpuPaintArchiveInput& input, uint32_t source, uint32_t facet, uint32_t depth)
{
    uint32_t leaf_count = 1u;
    for (uint32_t level = 0u; level < depth; ++level) leaf_count *= 4u;
    const uint32_t mixed_pages = (leaf_count - 1u) / 3u;
    const uint32_t begin = uint32_t(input.pages.size());
    input.facets.push_back(facet); input.roots.push_back(branch(source + begin));
    input.pages.resize(begin + mixed_pages, page(1u));
    uint32_t level_begin = 0u, level_count = 1u;
    for (uint32_t level = 0u; level < depth; ++level) {
        const uint32_t next_begin = level_begin + level_count;
        for (uint32_t path = 0u; path < level_count; ++path) {
            auto& packed = input.pages[begin + level_begin + path];
            for (uint32_t child = 0u; child < 4u; ++child) {
                const auto node = level + 1u == depth ? uniform(1u + (child & 1u)) :
                    branch(source + begin + next_begin + path * 4u + child);
                std::copy(node.begin(), node.end(), packed.begin() + child * 4u);
            }
        }
        level_begin = next_begin; level_count *= 4u;
    }
}

static void root_projection_resident_first_regression()
{
    using Result = SurfacePaintCompatibilityResult;
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 8192u;
        const uint32_t resident_facets[] {5000u, 5001u, 5002u, 5003u, 8000u};
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput old_input;
        old_input.base_page_capacity = source;
        for (const auto facet : resident_facets) add_resident_archive_tree(old_input, source, facet, 1u);
        auto old_archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {old_input});
        GpuPaintCanonicalPageReceipt old_receipt;
        check(old_archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            old_archive, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            old_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "resident old receipt");
        SurfacePaintCompatibilityFragmentCache compatibility;
        auto budget = SurfacePaintCompatibilityBudget::unlimited();
        budget.max_accounted_bytes = 16u << 20u;
        GpuPaintPageMaterializationReport report;
        SurfacePaintCompatibilityBuildReport compatibility_report;
        check(old_receipt.prewarm_root_fragments(0u, 5u, nullptr, 32u * 1024u, &report, nullptr,
            [&](const SurfacePaintHierarchySnapshot& snapshot) {
                return surface_paint_warm_compatibility_root_cache(snapshot, roots, budget,
                    compatibility, compatibility_report) == Result::Success;
            }) && report.root_fragment_consumer_succeeded == 5u && compatibility.stats().retained_roots == 5u,
            "resident old roots did not retain real compatibility proofs");

        // A new value after reset/Undo changes every old resident, then a final
        // one-root checkpoint changes only facet0. All residents lie well past
        // the canonical rotated prefix, including a currently absent default.
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < roots; ++facet) {
            if (facet == 8000u) continue;
            if (facet == 5000u) add_resident_archive_tree(input, source, facet, 2u);
            else if (facet == 5003u) {
                const auto offset = uint32_t(input.pages.size());
                input.facets.push_back(facet); input.roots.push_back(branch(source + offset));
                auto folded_default = page(0u);
                for (uint32_t child = 0u; child < 4u; ++child) folded_default[child * 4u] = 0u;
                input.pages.push_back(folded_default);
            } else {
                input.facets.push_back(facet); input.roots.push_back(uniform(facet == 5002u ? 0u : facet == 5001u ? 2u : 1u));
            }
        }
        auto before_checkpoint = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        check(bool(before_checkpoint), "resident base archive fixture");
        GpuPaintArchiveInput checkpoint{source + before_checkpoint->page_capacity(), {0u}, {uniform(2u)}, {}};
        auto archive = GpuPaintWorkingPageArchive::prepare(before_checkpoint, roots, source, {checkpoint});
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_current;
        check(archive && GpuPaintWorkingPageArchive::prepare_cold_history({archive}, {}, cold_current),
            "resident current cold archive fixture");
        archive = cold_current.front();
        GpuPaintCanonicalPageReceipt receipt;
        check(archive && archive->checkpoint_changed_root_indices.size() == 1u &&
            archive->roots[archive->checkpoint_changed_root_indices.front()].facet == 0u &&
            !archive->root(8000u) && (archive->root(5003u)->node[1] & 7u) == 3u &&
            archive->root(5003u)->logical_digest.explicit_node_count == 1u &&
            GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, {1u, 1u, 3u, 2u}, roots, SurfacePaintState::Unpainted, 2u, 2u,
                before_checkpoint->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
                receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "resident current receipt/checkpoint fixture");
        const auto identity = receipt.page_semantic_identity();
        SurfacePaintCompatibilityResidentFacetHintRequest request;
        request.facet_count = roots;
        GpuPaintRootFragmentWorkerOptions worker;
        worker.root_limit = 1u; worker.slice_time_us = worker.progress_interval_us = 1u;
        GpuPaintRootFragmentPrewarmOptions scheduling;
        scheduling.skip_uniform_roots = scheduling.skip_checkpoint_duplicates = true;
        scheduling.max_metadata_visits = 1u; scheduling.canonical_start_index = 123u;
        std::atomic<bool> cancel{false};
        uint64_t retired = 0u;
        bool first_mixed_warm = true, cleanup_preceded_warm = false, envelopes_valid = true;
        scheduling.current_root_metadata_consumer = [&](uint32_t facet, uint64_t count) {
            const auto audit = surface_paint_refresh_compatibility_root_count_fragments(request, facet, count, compatibility);
            retired += audit.retired.roots;
            return audit.valid_input && audit.completed && !audit.cancelled;
        };
        scheduling.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet, bool resident) {
            envelopes_valid &= resident && surface_paint_hierarchy_snapshot_is_valid(snapshot) &&
                snapshot.snapshot_version == request.snapshot_version && snapshot.default_state == request.default_state &&
                (snapshot.nodes.empty() || snapshot.nodes.front().key.facet_id == facet);
            if (snapshot.nodes.empty() || snapshot.nodes.front().kind == SurfacePaintHierarchyNodeKind::Uniform) {
                const auto state = snapshot.nodes.empty() ? snapshot.default_state : snapshot.nodes.front().state;
                const auto audit = surface_paint_refresh_compatibility_uniform_root_fragments(request, facet, state, compatibility);
                retired += audit.retired.roots;
                const bool accepted = audit.valid_input && audit.completed && !audit.cancelled;
                if (accepted && facet == 5003u) cancel.store(true);
                return accepted;
            }
            if (first_mixed_warm) {
                cleanup_preceded_warm = retired == 5u && compatibility.stats().retained_roots == 0u;
                first_mixed_warm = false;
            }
            return surface_paint_warm_compatibility_root_cache(snapshot, roots, budget,
                compatibility, compatibility_report) == Result::Success;
        };
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            auto hints = surface_paint_collect_compatibility_resident_facet_hints(request, compatibility);
            check(hints.completed && hints.facets.size() == 5u &&
                std::equal(hints.facets.begin(), hints.facets.end(), std::begin(resident_facets)) &&
                hints.accounted_bytes <= 4096u * sizeof(uint32_t), "resident hints retained an owner or wrong scope/order");
            scheduling.resident_facets = hints.facets.data(); scheduling.resident_facet_count = hints.facets.size();
            const auto hint_bytes = scope.used_bytes;
            const bool warm_ready = receipt.prewarm_root_fragments_continuous(0u, &cancel, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling, [&](const GpuPaintPageMaterializationReport& progress) {
                    check(progress.root_fragment_resident_metadata_cursor <= 5u &&
                        progress.root_fragment_resident_cursor <= 4u && !progress.root_fragment_cursor,
                        "resident cancel progress advanced an uncompleted phase");
                });
            std::cout << "resident_metrics ready=" << warm_ready << " failure=" << unsigned(report.failure)
                << " meta=" << report.root_fragment_resident_metadata_cursor << "/" << report.root_fragment_resident_metadata_visited
                << " uniform=" << report.root_fragment_resident_metadata_uniform << " mixed=" << report.root_fragment_resident_metadata_mixed
                << " metacalls=" << report.root_fragment_resident_metadata_calls << "/" << report.root_fragment_resident_metadata_succeeded
                << " res=" << report.root_fragment_resident_cursor << "/" << report.root_fragment_resident_visited
                << " project=" << report.root_fragment_resident_projected << "/" << report.root_fragment_projected
                << " calls=" << report.root_fragment_resident_consumer_calls << "/" << report.root_fragment_consumer_calls
                << " success=" << report.root_fragment_resident_consumer_succeeded << "/" << report.root_fragment_consumer_succeeded
                << " manifest=" << report.root_fragment_cursor << " cpnext=" << report.root_fragment_checkpoint_next_index
                << " cannext=" << report.root_fragment_canonical_next_index << " order=" << cleanup_preceded_warm
                << " validinputs=" << envelopes_valid << " cached=" << compatibility.stats().retained_roots
                << " scopevalid=" << scope.valid << " used=" << scope.used_bytes << " hints=" << hint_bytes
                << " peak=" << scope.peak_bytes << " retired=" << retired << " coldbytes=" << report.reader_cold_read_bytes << '\n';
            check(!warm_ready && report.failure == GpuPaintPageMaterializationFailure::Cancelled &&
                report.root_fragment_resident_metadata_cursor == 5u && report.root_fragment_resident_metadata_visited == 5u &&
                report.root_fragment_resident_metadata_uniform == 3u && report.root_fragment_resident_metadata_mixed == 2u &&
                report.root_fragment_resident_metadata_calls == 2u && report.root_fragment_resident_metadata_succeeded == 2u &&
                report.root_fragment_resident_cursor == 4u && report.root_fragment_resident_visited == 4u &&
                report.root_fragment_resident_projected == 2u && report.root_fragment_projected == 2u &&
                report.root_fragment_resident_consumer_calls == 5u && report.root_fragment_resident_consumer_succeeded == 5u &&
                report.root_fragment_consumer_calls == 5u && report.root_fragment_consumer_succeeded == 5u &&
                !report.root_fragment_cursor && report.root_fragment_checkpoint_next_index == 0u &&
                report.root_fragment_canonical_next_index == 123u && cleanup_preceded_warm && envelopes_valid &&
                compatibility.stats().retained_roots == 1u && report.reader_cold_read_bytes > 0u &&
                scope.valid && scope.used_bytes == hint_bytes &&
                scope.peak_bytes <= (24u << 20u), "resident sweep/fold/cancel did not preserve exact input, ordering, cursors or quota");
            scheduling.resident_facets = nullptr; scheduling.resident_facet_count = 0u;
        }
        // The freshly warmed current Mixed root is a genuine v7 exact hit,
        // while the prewarm manifest cursor is still zero.
        SurfacePaintSparseStructuralStore projected;
        check(receipt.materialize_store(20000u, projected, nullptr, 32u * 1024u, &report, true, nullptr, false),
            "resident exact final CPU projection");
        SurfacePaintCompatibilityTopology topology;
        topology.facet_count = roots;
        for (uint32_t facet = 0u; facet < roots; ++facet)
            for (uint8_t edge = 0u; edge < 3u; ++edge) {
                SurfacePaintCompatibilityFacetAdjacency boundary;
                boundary.facet_id = facet; boundary.source_edge = edge; topology.facet_edges.push_back(boundary);
            }
        SurfacePaintCanonicalCompatibilityTopology canonical;
        check(surface_paint_build_canonical_compatibility_topology(topology, canonical, compatibility_report) == Result::Success,
            "resident exact compatibility topology");
        const auto snapshot = projected.snapshot_receipt();
        SurfacePaintCompatibilityMaterializationPlan plan;
        const auto final_audit = surface_paint_audit_compatibility_fragment_cache(snapshot, roots, compatibility);
        auto final_budget = SurfacePaintCompatibilityBudget::unlimited();
        final_budget.max_accounted_bytes = 512u << 20u; // Whole conversion includes its256MiB workspace reservation.
        const auto build_result = surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, final_budget,
            plan, compatibility_report, nullptr, 1u, &compatibility);
        std::cout << "resident_v7 result=" << unsigned(build_result) << " version=" << plan.plan_version
            << " reusedroots=" << compatibility_report.streamed_cache_reused_batches
            << " reusednodes=" << compatibility_report.streamed_cache_reused_nodes
            << " cache_nodes=" << compatibility.stats().retained_nodes << " requiredbytes=" << compatibility_report.required.total_accounted_bytes
            << " auditexact=" << final_audit.exact_match.roots << " countchanged=" << final_audit.node_count_changed.roots << '\n';
        check(build_result == Result::Success && plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion &&
            compatibility_report.streamed_cache_reused_batches == 1u && compatibility_report.streamed_cache_reused_nodes == 21u &&
            surface_paint_validate_compatibility_materialization(snapshot.snapshot(), canonical, plan,
                compatibility_report) == Result::Success, "resident warmed input did not become a real independently validated v7 hit");

        // A successful resident refresh suppresses only its later manifest
        // duplicates. A refusal must allow the same current facet to retry.
        cancel.store(false);
        scheduling.resident_facets = resident_facets; scheduling.resident_facet_count = 5u;
        scheduling.max_metadata_visits = 4096u;
        worker.root_limit = 256u; worker.slice_time_us = 25000u; worker.progress_interval_us = 50000u;
        uint32_t refused_calls = 0u;
        scheduling.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet, bool resident) {
            if (facet == 5000u && ++refused_calls == 1u) return false;
            if (snapshot.nodes.empty() || snapshot.nodes.front().kind == SurfacePaintHierarchyNodeKind::Uniform) return true;
            return surface_paint_warm_compatibility_root_cache(snapshot, roots, budget,
                compatibility, compatibility_report) == Result::Success;
        };
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling) && report.root_fragment_cursor == report.root_fragment_total &&
                report.root_fragment_resident_metadata_cursor == 5u && report.root_fragment_resident_cursor == 5u &&
                report.root_fragment_checkpoint_next_index == 0u && report.root_fragment_canonical_next_index == 123u &&
                refused_calls == 2u && report.root_fragment_consumer_skipped == 1u &&
                report.root_fragment_projected == 3u && report.root_fragment_resident_projected == 2u &&
                scope.valid && scope.used_bytes == 0u, "refused resident refresh suppressed manifest retry or reset rotation");
        }
        check(receipt.page_semantic_identity() == identity, "resident refresh changed Page authority");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "resident hints/refresh retained an archive, full model or private worker allocation");
}

static void root_projection_resident_oversized_cleanup_regression()
{
    using Result = SurfacePaintCompatibilityResult;
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 2u, facet = 1u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput old_input;
        old_input.base_page_capacity = source; add_resident_archive_tree(old_input, source, facet, 1u);
        auto old_archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {old_input});
        GpuPaintCanonicalPageReceipt old_receipt;
        check(old_archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            old_archive, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            old_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "oversized resident old receipt");
        SurfacePaintCompatibilityFragmentCache compatibility;
        auto budget = SurfacePaintCompatibilityBudget::unlimited(); budget.max_accounted_bytes = 16u << 20u;
        SurfacePaintCompatibilityBuildReport compatibility_report;
        GpuPaintPageMaterializationReport report;
        check(old_receipt.prewarm_root_fragments(0u, 1u, nullptr, 32u * 1024u, &report, nullptr,
            [&](const SurfacePaintHierarchySnapshot& snapshot) {
                return surface_paint_warm_compatibility_root_cache(snapshot, roots, budget,
                    compatibility, compatibility_report) == Result::Success;
            }) && compatibility.stats().retained_roots == 1u, "oversized resident old proof");
        GpuPaintArchiveInput input;
        input.base_page_capacity = source; add_resident_archive_tree(input, source, facet, 8u);
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        GpuPaintCanonicalPageReceipt receipt;
        check(archive && archive->root(facet)->logical_digest.explicit_node_count == 87381u &&
            GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, {1u, 1u, 3u, 2u}, roots, SurfacePaintState::Unpainted, 2u, 2u,
                origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
                receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "oversized resident current fixture");
        SurfacePaintCompatibilityResidentFacetHintRequest request; request.facet_count = roots;
        GpuPaintRootFragmentPrewarmOptions scheduling;
        scheduling.resident_facets = &facet; scheduling.resident_facet_count = 1u;
        scheduling.max_metadata_visits = 1u;
        bool cleanup_count_proved = false;
        scheduling.current_root_metadata_consumer = [&](uint32_t observed_facet, uint64_t count) {
            const auto audit = surface_paint_refresh_compatibility_root_count_fragments(request, observed_facet, count, compatibility);
            cleanup_count_proved = count == 87381u && audit.node_count_changed.roots == 1u &&
                audit.count_changed_kind_unknown.roots == 1u && audit.retired.roots == 1u && compatibility.stats().retained_roots == 0u;
            return audit.valid_input && audit.completed;
        };
        size_t full_callbacks = 0u;
        scheduling.current_root_consumer = [&](const SurfacePaintHierarchySnapshot&, uint32_t, bool) { ++full_callbacks; return true; };
        GpuPaintRootFragmentWorkerOptions worker;
        worker.root_limit = 1u; worker.slice_time_us = worker.progress_interval_us = 1u;
        std::atomic<bool> cancel{false};
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(!receipt.prewarm_root_fragments_continuous(0u, &cancel, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling, [&](const GpuPaintPageMaterializationReport& progress) {
                    if (progress.root_fragment_resident_cursor == 1u) cancel.store(true);
                }) && report.failure == GpuPaintPageMaterializationFailure::Cancelled && cleanup_count_proved &&
                report.root_fragment_resident_metadata_cursor == 1u && report.root_fragment_resident_cursor == 1u &&
                report.root_fragment_resident_metadata_calls == 1u && report.root_fragment_resident_metadata_succeeded == 1u &&
                report.root_fragment_root_scratch_skipped == 1u && report.root_fragment_current_node_count == 87381u &&
                report.root_fragment_current_kind == 0u && report.root_fragment_resident_projected == 0u &&
                report.root_fragment_current_state == UINT32_MAX && full_callbacks == 0u &&
                !report.root_fragment_cursor && scope.valid && scope.used_bytes == 0u && scope.peak_bytes <= (24u << 20u),
                "oversized resident did not clean a proved stale count before bounded decode/cancellation");
        }
        cancel.store(false);
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling) && report.root_fragment_cursor == 2u &&
                report.root_fragment_root_scratch_skipped == 3u && report.root_fragment_attempted == 3u &&
                report.root_fragment_resident_projected == 0u && full_callbacks == 0u &&
                scope.valid && scope.used_bytes == 0u,
                "oversized resident skip falsely suppressed later checkpoint/canonical attempts");
        }
        // Success describes a proved root, not cache admission. Match the GUI's
        // actual-admitted bool with a real zero-retention compatibility cache.
        SurfacePaintCompatibilityFragmentCache rejecting(0u);
        scheduling.current_root_metadata_consumer = {};
        size_t proved_but_rejected = 0u;
        scheduling.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& current, uint32_t, bool) {
            const auto result = surface_paint_warm_compatibility_root_cache(current, roots, budget,
                rejecting, compatibility_report);
            if (result == Result::Success && compatibility_report.root_warm.outcome ==
                SurfacePaintCompatibilityRootWarmOutcome::CapacityRejected) ++proved_but_rejected;
            return result == Result::Success && (compatibility_report.root_warm.outcome ==
                SurfacePaintCompatibilityRootWarmOutcome::Stored || compatibility_report.root_warm.outcome ==
                SurfacePaintCompatibilityRootWarmOutcome::ExactReused || compatibility_report.root_warm.outcome ==
                SurfacePaintCompatibilityRootWarmOutcome::UniformNoRetention);
        };
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(old_receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, {}, scheduling) && proved_but_rejected == 3u &&
                report.root_fragment_consumer_calls == 3u && report.root_fragment_consumer_succeeded == 0u &&
                report.root_fragment_consumer_skipped == 3u && report.root_fragment_projected == 3u &&
                report.root_fragment_resident_cursor == 1u && report.root_fragment_resident_metadata_cursor == 1u &&
                report.root_fragment_cursor == 2u && rejecting.stats().retained_roots == 0u &&
                scope.valid && scope.used_bytes == 0u,
                "proved-but-unadmitted resident root was marked refreshed or suppressed a manifest retry");
        }
        SurfacePaintBackgroundWorkControl paused;
        paused.pause_for_ms(2000u);
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            std::thread cancel_wait([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(20)); cancel.store(true);
            });
            const bool ready = old_receipt.prewarm_root_fragments_continuous(0u, &cancel, 32u * 1024u,
                worker, &report, &paused, {}, scheduling);
            cancel_wait.join();
            check(!ready && report.failure == GpuPaintPageMaterializationFailure::Cancelled &&
                !report.root_fragment_resident_metadata_cursor && !report.root_fragment_resident_cursor &&
                !report.root_fragment_cursor && !report.root_fragment_resident_metadata_visited &&
                scope.valid && scope.used_bytes == 0u,
                "paused resident worker ignored cancellation or consumed uncompleted positions");
        }
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "oversized resident cleanup kept input/archive or quota alive");
}

static void root_projection_continuous_slow_pause_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 3u, depth = 6u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        // Three real complete non-folding trees, 5461 nodes each. A slow root
        // remains atomic for progress while pause/cancel can interrupt decoding.
        constexpr uint32_t mixed_pages = (4096u - 1u) / 3u;
        for (uint32_t facet = 0u; facet < roots; ++facet) {
            const uint32_t root_page = uint32_t(input.pages.size());
            input.facets.push_back(facet); input.roots.push_back(branch(source + root_page));
            input.pages.resize(root_page + mixed_pages, page(1u));
            uint32_t level_begin = 0u, level_count = 1u;
            for (uint32_t level = 0u; level < depth; ++level) {
                const uint32_t next_begin = level_begin + level_count;
                for (uint32_t path = 0u; path < level_count; ++path) {
                    auto& packed = input.pages[root_page + level_begin + path];
                    for (uint32_t child = 0u; child < 4u; ++child) {
                        const auto node = level + 1u == depth ? uniform(1u + (child & 1u)) :
                            branch(source + root_page + next_begin + path * 4u + child);
                        std::copy(node.begin(), node.end(), packed.begin() + child * 4u);
                    }
                }
                level_begin = next_begin; level_count *= 4u;
            }
        }
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {input});
        GpuPaintCanonicalPageReceipt receipt;
        check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "slow continuous receipt");
        GpuPaintRootFragmentWorkerOptions worker;
        worker.root_limit = 256u; worker.slice_time_us = 1000u; worker.progress_interval_us = 1000u;
        GpuPaintRootFragmentPrewarmOptions scheduling;
        scheduling.skip_checkpoint_duplicates = true;
        GpuPaintPageMaterializationReport report;
        size_t callbacks = 0u;
        {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            check(receipt.prewarm_root_fragments_continuous(0u, nullptr, 32u * 1024u, worker,
                &report, nullptr, [&](const SurfacePaintHierarchySnapshot& fragment) {
                    check(fragment.nodes.size() == 5461u && surface_paint_hierarchy_snapshot_is_valid(fragment),
                        "slow continuous root was partial or folded incorrectly");
                    ++callbacks; std::this_thread::sleep_for(std::chrono::milliseconds(3)); return true;
                }, scheduling) && callbacks == roots && report.root_fragment_projected == roots &&
                report.root_fragment_cursor == roots * 2u && report.root_fragment_duplicate_skipped == roots &&
                report.root_fragment_worker_slices >= roots && scope.valid && scope.used_bytes == 0u &&
                scope.peak_bytes <= (24u << 20u), "slow roots did not yield bounded slices on one worker");
        }
        origin->canonical_source->root_projection_cache()->clear();
        // Make publication at this real-root boundary deterministic even on
        // a faster machine; the preceding test checks the slow slice timing.
        worker.slice_time_us = worker.progress_interval_us = 1u;
        SurfacePaintBackgroundWorkControl work;
        work.pause_for_ms(5000u);
        std::atomic<bool> cancel{false};
        std::atomic<size_t> consumed{0u}, published{0u};
        std::promise<void> paused_after_root;
        auto paused_ready = paused_after_root.get_future();
        bool valid_scope = false;
        uint64_t used_scope = UINT64_MAX;
        auto running = std::async(std::launch::async, [&] {
            SurfacePaintHostMemoryScope scope(24u << 20u);
            const bool ready = receipt.prewarm_root_fragments_continuous(0u, &cancel, 32u * 1024u, worker,
                &report, &work, [&](const SurfacePaintHierarchySnapshot&) {
                    ++consumed; work.pause_for_ms(5000u); return true;
                }, scheduling, [&](const GpuPaintPageMaterializationReport& progress) {
                    if (progress.failure == GpuPaintPageMaterializationFailure::None && ++published == 1u)
                        paused_after_root.set_value();
                });
            valid_scope = scope.valid; used_scope = scope.used_bytes;
            return ready;
        });
        check(running.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout && consumed == 0u,
            "initial pause did not suspend the persistent worker");
        work.resume();
        check(paused_ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
            running.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout && consumed == 1u,
            "persistent worker ignored a camera pause after a completed root");
        cancel.store(true);
        check(running.wait_for(std::chrono::seconds(2)) == std::future_status::ready && !running.get() &&
            report.failure == GpuPaintPageMaterializationFailure::Cancelled && report.root_fragment_cursor == 1u &&
            report.root_fragment_visited == 1u && report.root_fragment_projected == 1u &&
            report.root_fragment_checkpoint_next_index == 1u && report.root_fragment_total == roots * 2u &&
            report.root_cache_stored_roots == 1u && report.root_cache_retained_bytes > 512u &&
            report.root_cache_retained_bytes == origin->canonical_source->root_projection_cache()->retained_bytes() &&
            report.root_cache_global_retained_bytes == GpuPaintCanonicalRootProjectionCache::globally_retained_bytes() &&
            valid_scope && used_scope == 0u,
            "paused cancellation lost completed cursor/hint, cached root, or scope ownership");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "slow/cancelled continuous worker leaked a private allocation or owner");
}

static void root_projection_scan_resistance_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        const uint32_t roots = uint32_t(GpuPaintCanonicalRootProjectionCache::max_entries) + 2u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < roots; ++facet) {
            input.facets.push_back(facet); input.roots.push_back(branch(source + facet));
            input.pages.push_back(page(facet % 6u));
        }
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, roots, source, {std::move(input)});
        GpuPaintCanonicalPageReceipt first;
        check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, {1u, 1u, 2u, 1u}, roots, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            first) == GpuPaintTerminalPageCandidateStatus::Prepared, "scan cache first receipt");
        SurfacePaintSparseStructuralStore result;
        GpuPaintPageMaterializationReport report;
        check(first.materialize_store(roots * 5u, result, nullptr, 1024u, &report, true) &&
            report.root_cache_stored_roots == GpuPaintCanonicalRootProjectionCache::max_entries,
            "scan cache failed to fill its bounded directory");
        auto changed = GpuPaintWorkingPageArchive::prepare(archive, roots, source,
            {{source + archive->page_capacity(), {roots - 1u}, {uniform(5u)}, {}}});
        GpuPaintCanonicalPageReceipt second;
        check(changed && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            changed, {1u, 1u, 3u, 2u}, roots, SurfacePaintState::Unpainted, 2u, 2u,
            archive->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            second) == GpuPaintTerminalPageCandidateStatus::Prepared &&
            second.materialize_store(roots * 5u, result, nullptr, 1024u, &report, true) &&
            report.root_cache_reused_roots == GpuPaintCanonicalRootProjectionCache::max_entries,
            "a repeated full scan flushed its predecessors before reaching cached roots");
        auto hotspot = GpuPaintWorkingPageArchive::prepare(changed, roots, source,
            {{source + changed->page_capacity(), {roots - 1u},
                {branch(source + changed->page_capacity())}, {page(1u)}}});
        GpuPaintCanonicalPageReceipt third;
        check(hotspot && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            hotspot, {1u, 1u, 4u, 3u}, roots, SurfacePaintState::Unpainted, 3u, 3u,
            changed->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            third) == GpuPaintTerminalPageCandidateStatus::Prepared &&
            third.prewarm_root_fragments(0u, roots + 1u, nullptr, 1024u, &report) &&
            report.root_cache_stored_roots == 1u &&
            report.root_cache_reused_roots == GpuPaintCanonicalRootProjectionCache::max_entries &&
            third.materialize_store(roots * 5u, result, nullptr, 1024u, &report, true) &&
            report.root_cache_reused_roots == GpuPaintCanonicalRootProjectionCache::max_entries,
            "cumulative background roots evicted the latest checkpoint hotspot or flushed stable fragments");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "scan cache leaked weak-owner fragments");
}

static void dense_root_locality_regression()
{
    const uint64_t bytes_before = surface_paint_host_memory().stats().used_bytes;
    {
        // A complete depth-9 root has 87,381 distinct Mixed pages: even a
        // contiguous pack needs 22 blocks. Alternating terminal colors prevent
        // semantic folding from hiding that physical density.
        constexpr uint32_t depth = 9u, source = 1u, facets = 2u;
        constexpr uint32_t page_count = (uint32_t(1u) << (2u * depth)) / 3u;
        static_assert(page_count == 87381u);
        auto baseline = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source);
        check(bool(baseline), "dense locality origin");
        GpuPaintArchiveInput input;
        input.base_page_capacity = source;
        input.facets = {0u}; input.roots = {branch(source)};
        input.pages.resize(page_count);
        uint32_t level_begin = 0u, level_count = 1u;
        for (uint32_t level = 0u; level < depth; ++level) {
            const uint32_t next_begin = level_begin + level_count;
            for (uint32_t i = 0u; i < level_count; ++i) {
                auto value = page(1u);
                if (level + 1u < depth) {
                    for (uint32_t child = 0u; child < 4u; ++child) {
                        const auto node = branch(source + next_begin + i * 4u + child);
                        std::copy(node.begin(), node.end(), value.begin() + child * 4u);
                    }
                }
                input.pages[level_begin + i] = value;
            }
            level_begin = next_begin; level_count *= 4u;
        }
        std::vector<GpuPaintArchiveInput> inputs;
        inputs.push_back(std::move(input));
        auto dense = GpuPaintWorkingPageArchive::prepare(baseline, facets, source, std::move(inputs));
        check(dense && dense->page_visit_counts_valid && dense->root(0u)->logical_digest.valid() &&
            dense->root(0u)->blocks->size() == 22u && dense->growth.changed_page_visits == page_count &&
            dense->growth.uniform_fold_candidates == 0u && dense->root_locality_target(*dense->root(0u)) == 23u,
            "dense root must derive its reachable locality bound from complete visit evidence");
        const auto digest = dense->root(0u)->logical_digest;
        const auto identity = dense->page_semantic_tree->identity;
        const auto node = dense->root(0u)->node;
        const auto dependencies = dense->root(0u)->blocks;
        const auto first_payload = dense->blocks.front();
        const uint64_t owned = surface_paint_host_memory().stats().used_bytes;
        auto repaired = GpuPaintWorkingPageArchive::repair_prefetched_layout(dense, {});
        auto repeated = GpuPaintWorkingPageArchive::repair_prefetched_layout(repaired, {});
        check(repaired == dense && repeated == dense && dense->compacted_inherited_pages == 0u &&
            dense->root(0u)->node == node && dense->root(0u)->blocks == dependencies &&
            dense->blocks.front() == first_payload && dense->page_semantic_tree->identity == identity &&
            surface_paint_host_memory().stats().used_bytes == owned,
            "already dense roots must survive repeated repair without copying payload or metadata");

        // The touched-root prepare entry must use the same bound; otherwise a
        // subsequent tiny/no-op COW input would still recopy the entire root.
        GpuPaintArchivePrepareOptions compact;
        compact.compact_inherited_pages = true;
        GpuPaintArchiveInput retain;
        retain.base_page_capacity = source + dense->page_capacity();
        retain.facets = {0u}; retain.roots = {node};
        auto next = GpuPaintWorkingPageArchive::prepare(dense, facets, source, {retain}, compact);
        check(next && next->compacted_inherited_pages == 0u && next->blocks.front() == first_payload &&
            next->root(0u)->node == node && next->root(0u)->logical_digest == digest &&
            next->page_semantic_tree->identity == identity && next->checkpoint_base.lock() == dense,
            "density policy drifted between prepare and host locality repair");

        // The same genuinely dense root can still be fragmented. Half-full
        // blocks need 43 dependencies, above its 23-block attainable target.
        // The selective pack reaches 22 in one pass; exceeding the old 16 soft
        // target must not trigger a second identical whole-root copy.
        constexpr uint32_t pages_per_scatter_block = kGpuPaintArchivePagesPerBlock / 2u;
        const auto scatter_address = [&](uint32_t ordinal) {
            return source + (ordinal / pages_per_scatter_block) * kGpuPaintArchivePagesPerBlock +
                ordinal % pages_per_scatter_block;
        };
        std::vector<GpuPaintArchiveInput> scatter_inputs;
        for (uint32_t first = 0u; first < page_count; first += pages_per_scatter_block) {
            GpuPaintArchiveInput part;
            part.base_page_capacity = scatter_address(first);
            const uint32_t count = std::min(pages_per_scatter_block, page_count - first);
            part.pages.resize(count);
            for (uint32_t i = 0u; i < count; ++i) {
                check(dense->read_page(source + first + i, part.pages[i]), "read dense page for scatter fixture");
                for (uint32_t child = 0u; child < 4u; ++child)
                    if ((part.pages[i][child * 4u + 1u] & 7u) == 3u)
                        part.pages[i][child * 4u + 2u] = scatter_address(part.pages[i][child * 4u + 2u] - source);
            }
            if (first == 0u) { part.facets = {0u}; part.roots = {node}; }
            scatter_inputs.push_back(std::move(part));
        }
        GpuPaintArchivePrepareOptions stable;
        stable.stable_page_addresses = true;
        auto fragmented = GpuPaintWorkingPageArchive::prepare(baseline, facets, source, std::move(scatter_inputs), stable);
        check(fragmented && fragmented->root(0u)->blocks->size() == 43u &&
            fragmented->root_locality_target(*fragmented->root(0u)) == 23u &&
            fragmented->root(0u)->logical_digest == digest && fragmented->page_semantic_tree->identity == identity,
            "dense fragmented fixture lost its exact page-visit or semantic proof");
        GpuPaintArchiveSealedBrushBounds sealed_brush;
        sealed_brush.source_root_count = facets;
        sealed_brush.unit_count = 1u;
        sealed_brush.maximum_unit_roots = 1u;
        sealed_brush.facet_bits[0u] = uint64_t{1}; // Complete literal unit {facet0}.
        sealed_brush.complete = true;
        const auto progress = fragmented->sealed_brush_progress(sealed_brush);
        check(progress.qualified && progress.required_pin_blocks == 43u &&
            progress.default_capacity_blocks == 43u && progress.draw_reserve_blocks == 0u,
            "SEALED_BRUSH_PROGRESS_RED: complete literal unit {0} must classify the real43-block immutable snapshot");
        {
            // Keep the valid43-block control's Mixed node and semantic tree,
            // but make its missing dependency metadata globally self-consistent.
            auto missing = std::make_shared<GpuPaintWorkingPageArchive>(*fragmented);
            missing->roots[0u].blocks.reset();
            missing->block_root_references.assign(missing->blocks.size(), 0u);
            missing->block_page_visits.assign(missing->blocks.size(), 0u);
            missing->root_block_reference_histogram.assign(1u,
                static_cast<uint32_t>(missing->roots.size()));
            missing->max_root_block_references = 0u;
            check((missing->root(0u)->node[1u] & 7u) == 3u &&
                missing->root(0u)->node[2u] >= missing->source_page_capacity &&
                missing->page_visit_counts_valid && missing->page_semantic_tree->valid() &&
                fragmented->root(0u)->blocks->size() == 43u,
                "missing-dependency control must reference an archive Page while preserving the real43-block source");
            check(!missing->sealed_brush_progress(sealed_brush).qualified,
                "SEALED_BRUSH_MIXED_DEPENDENCY_RED: Mixed archive Page must not qualify with empty dependency metadata");
        }
        {
            const auto ledger_before_selection = surface_paint_host_memory().stats().used_bytes;
            const auto selected = GpuPaintWorkingPageArchive::prepare_sealed_brush_layout(
                fragmented, {}, sealed_brush);
            check(selected.archive == fragmented && selected.progress.qualified &&
                selected.progress.default_capacity_blocks == 43u && selected.progress.draw_reserve_blocks == 0u &&
                selected.progress.required_pin_blocks == 43u && selected.archive->compacted_inherited_pages == 0u &&
                selected.archive->root(0u)->blocks == fragmented->root(0u)->blocks &&
                selected.archive->root(0u)->logical_digest == digest && selected.archive->page_semantic_tree->identity == identity &&
                surface_paint_host_memory().stats().used_bytes == ledger_before_selection,
                "SEALED_BRUSH_LAYOUT_COPYLESS_RED: qualified real43-block layout must keep its exact owner without copying Pages");
        }
        {
            // Real immutable preparation adds facet1 as an exact alias of the
            // existing43-block root; no Pages or compaction are introduced.
            GpuPaintArchiveInput alias;
            alias.base_page_capacity = source + fragmented->page_capacity();
            alias.facets = {1u};
            alias.roots = {fragmented->root(0u)->node};
            GpuPaintArchivePrepareOptions no_compaction;
            no_compaction.compact_inherited_pages = false;
            no_compaction.compact_sparse_pages = false;
            const auto two_roots = GpuPaintWorkingPageArchive::prepare(
                fragmented, facets, source, {alias}, no_compaction);
            check(two_roots && two_roots->roots.size() == 2u && two_roots->root(0u) && two_roots->root(1u) &&
                two_roots->root(0u)->node == fragmented->root(0u)->node &&
                two_roots->root(1u)->node == fragmented->root(0u)->node &&
                two_roots->root(0u)->blocks && two_roots->root(1u)->blocks &&
                two_roots->root(0u)->blocks->size() == 43u && two_roots->root(1u)->blocks->size() == 43u &&
                two_roots->growth.input_pages == 0u && two_roots->growth.copied_input_pages == 0u &&
                two_roots->compacted_inherited_pages == 0u && fragmented->roots.size() == 1u &&
                fragmented->root(1u) == nullptr && fragmented->page_semantic_tree->identity == identity,
                "sealed Brush cardinality fixture must add two valid roots without changing the original archive");
            auto two_units = sealed_brush;
            two_units.facet_bits[0u] = uint64_t{3}; // Literal units {0}, {1}.
            two_units.unit_count = 2u;
            const auto valid = two_roots->sealed_brush_progress(two_units);
            check(valid.qualified && valid.required_pin_blocks == 43u &&
                valid.default_capacity_blocks == 43u && valid.draw_reserve_blocks == 0u,
                "sealed Brush cardinality control must pass every other immutable-metadata guard");
            auto impossible = two_units;
            impossible.unit_count = 1u; // M1 cannot cover both distinct facets.
            check(!two_roots->sealed_brush_progress(impossible).qualified,
                "SEALED_BRUSH_CARDINALITY_RED: complete distinct facets must not exceed unit_count times maximum_unit_roots");
        }
        auto packed = GpuPaintWorkingPageArchive::repair_prefetched_layout(fragmented, {});
        check(packed && packed != fragmented && packed->revision == fragmented->revision + 1u &&
            packed->compacted_inherited_pages == page_count && packed->root(0u)->blocks->size() == 22u &&
            packed->root(0u)->logical_digest == digest && packed->page_semantic_tree->identity == identity &&
            GpuPaintWorkingPageArchive::repair_prefetched_layout(packed, {}) == packed &&
            fragmented->root(0u)->blocks->size() == 43u,
            "dense fragmentation was left unrepaired or repacked twice toward an impossible 16-block target");

        // Unknown aggregate evidence must retain the original conservative
        // full-root fallback. This physically repacks but never changes paint.
        auto unknown_mutable = std::make_shared<GpuPaintWorkingPageArchive>(*dense);
        unknown_mutable->page_visit_counts_valid = false;
        std::shared_ptr<const GpuPaintWorkingPageArchive> unknown = std::move(unknown_mutable);
        check(unknown->root_locality_target(*unknown->root(0u)) == kGpuPaintArchiveRootLocalityTarget,
            "missing visit qualification raised the locality target");
        auto fallback = GpuPaintWorkingPageArchive::repair_prefetched_layout(unknown, {});
        check(fallback && fallback != unknown && fallback->compacted_inherited_pages == page_count &&
            fallback->root(0u)->logical_digest == digest && fallback->page_semantic_tree->identity == identity &&
            dense->root(0u)->node == node && dense->blocks.front() == first_payload,
            "unknown count fallback damaged the immutable root or its exact semantic evidence");

        auto missing = std::make_shared<GpuPaintWorkingPageArchive>(*dense);
        missing->block_page_visits.clear();
        check(missing->root_locality_target(*missing->root(0u)) == kGpuPaintArchiveRootLocalityTarget,
            "incomplete aggregate visit directory raised the locality target");
        auto invalid = std::make_shared<GpuPaintWorkingPageArchive>(*dense);
        auto invalid_refs = std::make_shared<GpuPaintArchiveBlockReferences>(*dependencies);
        invalid_refs->front().page_visits = 0u;
        invalid->roots[0u].blocks = invalid_refs;
        check(invalid->root_locality_target(*invalid->root(0u)) == kGpuPaintArchiveRootLocalityTarget,
            "zero per-root visit evidence raised the locality target");

        // Alias visit counts are an upper bound, never permission to exceed
        // the unchanged working-cache pin guarantee.
        auto aliased = std::make_shared<GpuPaintWorkingPageArchive>(*dense);
        auto alias_refs = std::make_shared<GpuPaintArchiveBlockReferences>(*dependencies);
        alias_refs->front().page_visits = UINT32_MAX;
        aliased->block_page_visits[alias_refs->front().block] = UINT32_MAX;
        aliased->roots[0u].blocks = std::move(alias_refs);
        check(aliased->root_locality_target(*aliased->root(0u)) == kGpuPaintArchiveWorkingPinGuarantee,
            "dense locality target exceeded the hard pin guarantee");

        auto cancelled = std::make_shared<std::atomic<bool>>(true);
        GpuPaintArchivePrepareOptions cancellation;
        cancellation.cancel = cancelled;
        check(!GpuPaintWorkingPageArchive::repair_prefetched_layout(dense, cancellation) &&
            dense->root(0u)->node == node && dense->root(0u)->logical_digest == digest,
            "cancelled dense-root repair changed an immutable publication");
        const auto memory_before = surface_paint_host_memory().stats();
        surface_paint_host_memory().set_limit(memory_before.used_bytes);
        auto rejected = GpuPaintWorkingPageArchive::repair_prefetched_layout(unknown, {});
        surface_paint_host_memory().set_limit(memory_before.limit_bytes);
        check(!rejected && surface_paint_host_memory().stats().used_bytes == memory_before.used_bytes &&
            unknown->root(0u)->node == node && unknown->root(0u)->logical_digest == digest &&
            unknown->page_semantic_tree->identity == identity && unknown->blocks.front() == first_payload,
            "low-memory locality fallback leaked or partially replaced the prior Page");
    }
    check(surface_paint_host_memory().stats().used_bytes == bytes_before,
        "dense locality repair retained payload, metadata or scratch after owner release");
}

static void sealed_brush_indivisible_unit_regression()
{
    const uint64_t ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t source = 1u, facets = 3u, block_count = 193u;
        constexpr std::array<uint32_t, facets> mixed_pages{{80u, 80u, 33u}};
        auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source);
        check(bool(origin), "sealed Brush indivisible-unit origin");
        std::vector<GpuPaintArchiveInput> inputs;
        std::array<GpuPaintArchivePage, block_count> expected_pages{};
        uint32_t first_block = 0u;
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            for (uint32_t local = 0u; local < mixed_pages[facet]; ++local) {
                GpuPaintArchiveInput part;
                part.base_page_capacity = source + (first_block + local) * kGpuPaintArchivePagesPerBlock;
                auto payload = page(1u);
                // A shallow breadth-first tree, not an invalid eighty-level chain.
                for (uint32_t child = 0u; child < 4u; ++child) {
                    const uint32_t child_ordinal = local * 4u + 1u + child;
                    if (child_ordinal < mixed_pages[facet]) {
                        const auto next = branch(source +
                            (first_block + child_ordinal) * kGpuPaintArchivePagesPerBlock);
                        std::copy(next.begin(), next.end(), payload.begin() + child * 4u);
                    }
                }
                expected_pages[first_block + local] = payload;
                part.pages.push_back(payload);
                if (local == 0u) {
                    part.facets = {facet};
                    part.roots = {branch(part.base_page_capacity)};
                }
                inputs.push_back(std::move(part));
            }
            first_block += mixed_pages[facet];
        }
        GpuPaintArchivePrepareOptions stable;
        stable.addressing = GpuPaintArchiveAddressing::BlockPaged;
        stable.stable_page_addresses = true;
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, std::move(inputs), stable);
        check(archive && archive->roots.size() == facets && archive->blocks.size() == block_count &&
            archive->page_visit_counts_valid && archive->max_root_block_references == 80u &&
            archive->page_semantic_tree && archive->page_semantic_tree->identity.valid() &&
            archive->page_semantic_tree->identity.logical_node_count == 775u &&
            archive->growth.input_pages == block_count && archive->compacted_inherited_pages == 0u,
            "indivisible-unit fixture must contain193 actual blocks with complete shallow-tree metadata");
        uint32_t start = 0u;
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            const auto* root = archive->root(facet);
            check(root && root->blocks && root->blocks->size() == mixed_pages[facet] &&
                root->logical_digest.valid() &&
                root->logical_digest.explicit_node_count == 4u * mixed_pages[facet] + 1u,
                "indivisible-unit fixture root shape");
            for (uint32_t i = 0u; i < mixed_pages[facet]; ++i)
                check((*root->blocks)[i].block == start + i && (*root->blocks)[i].page_visits == 1u,
                    "indivisible-unit fixture must have exact disjoint root dependencies");
            start += mixed_pages[facet];
        }
        const auto old_page = archive->page_semantic_tree->identity;
        const auto* old_tree_owner = archive->page_semantic_tree.get();
        const auto old_revision = archive->revision;
        std::array<GpuPaintArchiveNode, facets> old_nodes;
        std::array<GpuPaintCanonicalRootDigest, facets> old_digests;
        std::array<const GpuPaintArchiveBlockReferences*, facets> old_dependencies{};
        std::array<const GpuPaintWorkingPageArchive::Block*, block_count> old_payload_owners{};
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            old_nodes[facet] = archive->root(facet)->node;
            old_digests[facet] = archive->root(facet)->logical_digest;
            old_dependencies[facet] = archive->root(facet)->blocks.get();
        }
        for (uint32_t block = 0u; block < block_count; ++block)
            old_payload_owners[block] = archive->blocks[block].get();
        const uint64_t owned = surface_paint_host_memory().stats().used_bytes;
        const uint64_t rejections = surface_paint_host_memory_thread_rejections();
        GpuPaintArchiveSealedBrushBounds single;
        single.source_root_count = facets;
        single.unit_count = 1u;
        single.maximum_unit_roots = 1u;
        single.facet_bits[0u] = uint64_t{1}; // One complete literal unit {facet0}.
        single.complete = true;
        const auto admitted = archive->sealed_brush_progress(single);
        check(admitted.qualified && admitted.default_capacity_blocks == 192u &&
            admitted.draw_reserve_blocks == 80u && admitted.required_pin_blocks == 80u,
            "indivisible-unit positive must pass metadata and hard-bound guards at C192/R80");
        auto two_roots = single;
        two_roots.maximum_unit_roots = 2u;
        two_roots.facet_bits[0u] = uint64_t{3}; // ONE complete unit {facet0,facet1}.
        check(!archive->sealed_brush_progress(two_roots).qualified,
            "one indivisible160-block unit must not pass the112-block empty pin limit");
        check(archive->revision == old_revision && archive->page_semantic_tree.get() == old_tree_owner &&
            archive->page_semantic_tree->identity == old_page && archive->compacted_inherited_pages == 0u &&
            surface_paint_host_memory().stats().used_bytes == owned &&
            surface_paint_host_memory_thread_rejections() == rejections,
            "sealed Brush classification changed immutable Page metadata or the host ledger");
        for (uint32_t facet = 0u; facet < facets; ++facet)
            check(archive->root(facet)->node == old_nodes[facet] &&
                archive->root(facet)->logical_digest == old_digests[facet] &&
                archive->root(facet)->blocks.get() == old_dependencies[facet],
                "sealed Brush classification changed an immutable root or dependency owner");
        for (uint32_t block = 0u; block < block_count; ++block) {
            GpuPaintArchivePage actual;
            check(archive->blocks[block].get() == old_payload_owners[block] &&
                archive->read_page(source + block * kGpuPaintArchivePagesPerBlock, actual) &&
                actual == expected_pages[block],
                "sealed Brush classification changed original Page words or payload owners");
        }
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "sealed Brush indivisible-unit regression retained tracked owners or scratch");
}

static void selective_layout_repair_regression()
{
    constexpr uint32_t source = 1u, depth = 17u;
    auto baseline = CanonicalPageSource::create_default(2u, SurfacePaintState::Unpainted);
    auto old = GpuPaintWorkingPageArchive::prepare(baseline, 2u, source,
        {{source, {0u}, {branch(source)}, {page(1u)}}});
    check(bool(old), "selective layout baseline");
    GpuPaintArchiveInput input;
    input.base_page_capacity = source + old->page_capacity();
    input.facets = {0u}; input.roots = {branch(input.base_page_capacity)};
    input.pages.resize((depth - 1u) * kGpuPaintArchivePagesPerBlock + 1u, page(0u));
    for (uint32_t n = 0u; n < depth; ++n) {
        const auto child = n + 1u == depth ? old->root(0u)->node :
            branch(input.base_page_capacity + (n + 1u) * kGpuPaintArchivePagesPerBlock);
        std::copy(child.begin(), child.end(), input.pages[n * kGpuPaintArchivePagesPerBlock].begin());
    }
    GpuPaintArchivePrepareOptions stable;
    stable.stable_page_addresses = true;
    auto scattered = GpuPaintWorkingPageArchive::prepare(old, 2u, source, {input}, stable);
    check(scattered && scattered->max_root_block_references == depth + 1u, "selective layout scatter fixture");
    auto repaired = GpuPaintWorkingPageArchive::repair_prefetched_layout(scattered, {});
    check(repaired && repaired->compacted_inherited_pages == depth && repaired->blocks[0] == old->blocks[0] &&
        repaired->max_root_block_references == 2u && repaired->checkpoint_base.lock() == old &&
        repaired->page_semantic_tree->identity == scattered->page_semantic_tree->identity &&
        leaves(*repaired, repaired->root(0u)->node) == leaves(*scattered, scattered->root(0u)->node),
        "selective repair recopied inherited pages or changed semantics/lineage");

    // A valid old root may already occupy the entire soft locality allowance.
    // Reusing it plus one new block needs the mandatory full-root fallback.
    GpuPaintArchiveInput old_scatter;
    old_scatter.base_page_capacity = source;
    old_scatter.facets = {0u}; old_scatter.roots = {branch(source)};
    old_scatter.pages.resize(15u * kGpuPaintArchivePagesPerBlock + 1u, page(0u));
    for (uint32_t n = 0u; n < 15u; ++n) {
        const auto child = branch(source + (n + 1u) * kGpuPaintArchivePagesPerBlock);
        std::copy(child.begin(), child.end(), old_scatter.pages[n * kGpuPaintArchivePagesPerBlock].begin());
    }
    auto allowed = GpuPaintWorkingPageArchive::prepare(baseline, 2u, source, {old_scatter}, stable);
    check(allowed && allowed->max_root_block_references == 16u, "full repair fallback baseline");
    const uint32_t next_base = source + allowed->page_capacity();
    auto added = page(1u);
    std::copy(allowed->root(0u)->node.begin(), allowed->root(0u)->node.end(), added.begin());
    auto overflow = GpuPaintWorkingPageArchive::prepare(allowed, 2u, source,
        {{next_base, {0u}, {branch(next_base)}, {added}}}, stable);
    check(overflow && overflow->max_root_block_references == 17u, "full repair fallback fixture");
    auto full = GpuPaintWorkingPageArchive::repair_prefetched_layout(overflow, {});
    check(full && full->max_root_block_references == 1u && full->compacted_inherited_pages == 17u &&
        full->checkpoint_base.lock() == allowed && full->page_semantic_tree->identity == overflow->page_semantic_tree->identity &&
        leaves(*full, full->root(0u)->node) == leaves(*overflow, overflow->root(0u)->node),
        "selective repair omitted the required full-root fallback");
}

static void external_exact_page_history_regression()
{
    using Status = GpuPaintCanonicalStoreShadowStatus;
    const auto bytes_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 3u;
        auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintCanonicalStoreOwner owner;
        GpuPaintCanonicalStoreShadowReport report;
        check(owner.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
            origin, {1u, 1u, 1u, 0u}), 8u, report) == Status::Seeded, "external history origin");
        std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> checkpoints{owner.current()};
        auto previous = origin;
        for (uint64_t revision = 2u; revision <= 4u; ++revision) {
            const auto base = source + previous->page_capacity();
            auto archive = GpuPaintWorkingPageArchive::prepare(previous, roots, source,
                {{base, {uint32_t(revision - 2u)}, {branch(base)}, {page(uint32_t(revision))}}});
            auto candidate = std::make_shared<GpuPaintCanonicalPageReceipt>();
            check(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, {1u, 1u, revision, revision - 1u}, roots, SurfacePaintState::Unpainted,
                revision - 1u, revision - 1u, previous->page_semantic_tree->identity,
                GpuPaintCanonicalPageAuthorityOperation::Brush, *candidate) == GpuPaintTerminalPageCandidateStatus::Prepared,
                "external history terminal fixture");
            const auto retention = owner.preflight_page_publication(candidate, candidate->revision(), candidate->page_semantic_identity());
            GpuPaintCanonicalStorePublicationToken publication;
            check(owner.publish_terminal_page_transaction(candidate, candidate->revision(), candidate->page_semantic_identity(),
                8u, retention, publication, report) == Status::Published && owner.commit_page_publication(publication),
                "external history terminal publish");
            checkpoints.push_back(owner.current()); previous = std::move(archive);
        }
        check(owner.history_size() == 3u && owner.history_cursor() == 3u, "external history cursor fixture");
        SurfacePaintSparseStructuralIdentity empty_identity;
        SurfacePaintSparseStructuralIdentityBuilder empty_builder;
        check(empty_builder.begin(SurfacePaintState::Unpainted, 0u) && empty_builder.finish(empty_identity) &&
            owner.retained_page_value_with_compatibility_identity(empty_identity) == checkpoints[0] &&
            !checkpoints[0]->compatibility_identity_available(),
            "external initial Published Store could not resolve its exact implicit-default Page origin");
        auto wrong_identity = empty_identity; ++wrong_identity.explicit_node_count;
        check(!owner.retained_page_value_with_compatibility_identity(wrong_identity),
            "origin lookup accepted a hash match with a different complete Store identity");
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline baseline;
        const auto current = owner.current();
        const auto projection = owner.poll_cpu_projection(report);
        check(owner.prepare_page_history_transition_to_value(checkpoints[0], preflight, baseline, report) == Status::HistoryPrepared &&
            preflight.armed() && baseline.revision == checkpoints[0]->logical_revision() &&
            owner.current() == current && owner.history_cursor() == 3u && owner.poll_cpu_projection(report) == projection,
            "external nonadjacent preflight mutated current/cursor or started CPU projection");
        check(owner.commit_history_transition(preflight, report) == Status::HistorySwitched &&
            owner.current() == checkpoints[0] && owner.history_cursor() == 0u && owner.history_size() == 3u,
            "external nonadjacent Undo lost the redo branch");
        check(owner.prepare_page_history_transition_to_value(checkpoints[2], preflight, baseline, report) == Status::HistoryPrepared &&
            owner.history_cursor() == 0u && owner.commit_history_transition(preflight, report) == Status::HistorySwitched &&
            owner.current() == checkpoints[2] && owner.history_cursor() == 2u,
            "external nonadjacent Redo did not select exact cursor");
        auto same_semantic_clone = std::make_shared<GpuPaintCanonicalStoreValue>(*checkpoints[1]);
        check(same_semantic_clone->valid() && owner.prepare_page_history_transition_to_value(same_semantic_clone,
            preflight, baseline, report) == Status::MissingHistory && !preflight.armed() && !baseline.valid() &&
            owner.current() == checkpoints[2] && owner.history_cursor() == 2u,
            "same semantic/hash/receipt clone was accepted as an external exact checkpoint");
        check(owner.prepare_page_history_transition_to_value(checkpoints[3], preflight, baseline, report) == Status::HistoryPrepared,
            "external stale test preflight");
        GpuPaintCanonicalStoreHistoryPreflight intervening;
        check(owner.prepare_page_history_transition_to_value(checkpoints[1], intervening, baseline, report) == Status::HistoryPrepared &&
            owner.commit_history_transition(intervening, report) == Status::HistorySwitched &&
            owner.commit_history_transition(preflight, report) == Status::Stale && owner.current() == checkpoints[1] &&
            owner.history_cursor() == 1u, "external exact history commit ignored owner epoch/source/cursor guard");
        check(owner.prepare_page_history_transition_to_value(checkpoints[1], preflight, baseline, report) == Status::HistoryPrepared &&
            owner.commit_history_transition(preflight, report) == Status::NoChange && owner.current() == checkpoints[1] &&
            owner.history_cursor() == 1u, "external current exact checkpoint should be an armed no-op");
    }
    check(surface_paint_host_memory().stats().used_bytes == bytes_before, "external exact history leaked Page owner");
}

// A sparse virtual archive crosses the old signed flattened-word index with
// only one physical Page. The actual Page parent must remain block addressed;
// it must not allocate a multi-gigabyte mirror merely to exercise the boundary.
static void block_page_address_regression()
{
    constexpr uint32_t source = 1u, facets = 2u, high_block = 30000u;
    constexpr uint32_t high_slot = source + high_block * kGpuPaintArchivePagesPerBlock;
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source);
    check(bool(origin), "high virtual Page origin");
    const auto flat = gpu_paint_archive_address_capacity_plan(facets, 1u, source,
        high_block + 1u, GpuPaintArchiveAddressing::FlatFragment);
    const auto paged = gpu_paint_archive_address_capacity_plan(facets, 1u, source,
        high_block + 1u, GpuPaintArchiveAddressing::BlockPaged);
    check(!flat.admitted() && paged.admitted() && paged.word_count > uint64_t(INT32_MAX) &&
        paged.word_count < UINT32_MAX && paged.virtual_page_capacity == uint64_t(source) +
            uint64_t(high_block + 1u) * kGpuPaintArchivePagesPerBlock &&
        paged.virtual_page_capacity < uint64_t(UINT32_MAX) / 4u,
        "Page virtual domain was confused with flat words or overflowing child-node indices");
    const auto full_word_guard = gpu_paint_archive_address_capacity_plan(8461756u, 2433515u, source,
        25963u, GpuPaintArchiveAddressing::FlatFragment);
    const auto block_word_guard = gpu_paint_archive_address_capacity_plan(8461756u, 2433515u, source,
        25963u, GpuPaintArchiveAddressing::BlockPaged);
    check(full_word_guard.pages_fit && !full_word_guard.words_fit && block_word_guard.admitted(),
        "root prefix was omitted from the signed flat fragment limit");
    const auto overflow = gpu_paint_archive_address_capacity_plan(UINT64_MAX, UINT64_MAX, UINT64_MAX,
        UINT64_MAX, GpuPaintArchiveAddressing::BlockPaged);
    check(!overflow.admitted() && overflow.word_count == UINT64_MAX && overflow.virtual_page_capacity == UINT64_MAX,
        "archive address planning wrapped uint64 arithmetic");
    GpuPaintArchivePrepareOptions options;
    options.stable_page_addresses = true;
    options.max_workers = 1u;
    GpuPaintArchivePrepareReport report;
    const auto old_bytes = surface_paint_host_memory().stats().used_bytes;
    // End the call expression before measuring retained bytes: its temporary
    // input vectors are owned by this caller and live through that expression.
    const auto flat_rejected = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
        {{high_slot, {0u}, {branch(high_slot)}, {page(1u)}}}, options, &report);
    check(!flat_rejected, "default flat API accepted an out-of-domain Page");
    check(report.failure == GpuPaintArchivePrepareFailure::VirtualPageCapacity,
        "default flat API did not report virtual Page capacity rejection");
    check(report.plan.addressing == GpuPaintArchiveAddressing::FlatFragment && !report.plan.admitted(),
        "default flat API relaxed its signed address domain");
    const auto flat_after_bytes = surface_paint_host_memory().stats().used_bytes;
    if (flat_after_bytes != old_bytes)
        std::cerr << "flat failed staging before=" << old_bytes << " after=" << flat_after_bytes
                  << " reason=" << gpu_paint_archive_prepare_failure_name(report.failure)
                  << " stage=" << report.stage << '\n';
    check(flat_after_bytes == old_bytes, "default flat API retained failed staging");
    options.addressing = GpuPaintArchiveAddressing::BlockPaged;
    auto value = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
        {{high_slot, {0u}, {branch(high_slot)}, {page(1u)}}}, options, &report);
    check(bool(value) && report.failure == GpuPaintArchivePrepareFailure::None && report.plan.admitted(),
        "block Page archive was rejected by the legacy flattened signed word limit");
    check(value->blocks.size() == size_t(high_block) + 1u && value->growth.materialized_blocks == 1u &&
        value->host_bytes == sizeof(GpuPaintArchivePage) && value->root(0u)->node[2] == high_slot &&
        value->stable_page_end == high_slot + 1u && leaves(*value, value->root(0u)->node) == "[1234]",
        "high virtual Page lost exact physical address, generation, payload or categorical state");
    check(surface_paint_host_memory().stats().used_bytes - old_bytes < (16ull << 20u),
        "sparse high virtual Page allocated a flattened payload");
    check(origin->roots.empty() && origin->blocks.empty(), "high Page preparation changed its previous immutable value");
    auto low = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
        {{source, {0u}, {branch(source)}, {page(1u)}}});
    check(low && low->page_semantic_tree->identity == value->page_semantic_tree->identity &&
        low->root(0u)->logical_digest == value->root(0u)->logical_digest,
        "virtual Page address entered logical identity");
    const auto preserved_block = value->blocks.back();
    const auto preserved_identity = value->page_semantic_tree->identity;
    const uint64_t retained = surface_paint_host_memory().stats().used_bytes;
    // Unported/default callers still cannot consume this value as a flat image.
    check(!GpuPaintWorkingPageArchive::prepare(value, facets, source, {}, {}, &report) &&
        report.failure == GpuPaintArchivePrepareFailure::VirtualPageCapacity &&
        value->blocks.back() == preserved_block && value->page_semantic_tree->identity == preserved_identity &&
        surface_paint_host_memory().stats().used_bytes == retained,
        "a default flat consumer accepted an out-of-domain Page owner or mutated history");
    // A later Page checkpoint preserves the old immutable Page and can read a
    // high-address dependency without flattening it into a signed coordinate.
    const uint32_t next_base = source + value->page_capacity();
    auto next_page = page(3u);
    std::copy(value->root(0u)->node.begin(), value->root(0u)->node.end(), next_page.begin());
    auto compact = options; compact.stable_page_addresses = false;
    auto next = GpuPaintWorkingPageArchive::prepare(value, facets, source,
        {{next_base, {1u}, {branch(next_base)}, {next_page}}}, compact, &report);
    check(next && report.failure == GpuPaintArchivePrepareFailure::None &&
        next->blocks.back() == preserved_block && leaves(*value, value->root(0u)->node) == "[1234]" &&
        leaves(*next, next->root(1u)->node) == "[[1234]450]" &&
        value->page_semantic_tree->identity == preserved_identity,
        "high Page continuation rewrote an Undo owner or lost a high virtual child");
    const uint32_t over_slot = uint32_t(paged.page_limit + 1u);
    check(!GpuPaintWorkingPageArchive::prepare(origin, facets, source,
        {{over_slot, {0u}, {branch(over_slot)}, {page(1u)}}}, options, &report) &&
        report.failure == GpuPaintArchivePrepareFailure::VirtualPageCapacity &&
        report.plan.virtual_page_capacity > report.plan.page_limit,
        "Page mode crossed the conservative uint32/frontier/one-block reserve");
    auto cancelled = options; cancelled.cancel = std::make_shared<std::atomic<bool>>(true);
    check(!GpuPaintWorkingPageArchive::prepare(value, facets, source, {}, cancelled, &report) &&
        report.failure == GpuPaintArchivePrepareFailure::Cancelled &&
        value->blocks.back() == preserved_block && leaves(*value, value->root(0u)->node) == "[1234]",
        "cancelled high Page preparation changed an existing value");
    {
        const auto rejections = surface_paint_host_memory_thread_rejections();
        SurfacePaintHostMemoryScope quota(1u);
        // Empty input avoids allocating or retiring caller-owned staging in
        // this producer-only scope; the existing high Page owner stays alive.
        check(!GpuPaintWorkingPageArchive::prepare(value, facets, source, {}, options, &report) &&
            report.failure == GpuPaintArchivePrepareFailure::HostMemory && quota.valid &&
            quota.used_bytes == 0u && quota.rejected_bytes > 0u &&
            surface_paint_host_memory_thread_rejections() == rejections,
            "high virtual Page bypassed the real private/global allocator quota");
        surface_paint_host_memory_thread_rejections() = rejections;
    }
    {
        const auto memory = surface_paint_host_memory().stats();
        const auto rejections = surface_paint_host_memory_thread_rejections();
        struct RestoreLimit { uint64_t value; ~RestoreLimit() { surface_paint_host_memory().set_limit(value); } } restore{memory.limit_bytes};
        surface_paint_host_memory().set_limit(memory.used_bytes);
        check(!GpuPaintWorkingPageArchive::prepare(value, facets, source, {}, options, &report) &&
            report.failure == GpuPaintArchivePrepareFailure::HostMemory &&
            surface_paint_host_memory().stats().used_bytes == memory.used_bytes &&
            surface_paint_host_memory_thread_rejections() > rejections &&
            value->blocks.back() == preserved_block && value->page_semantic_tree->identity == preserved_identity,
            "high virtual Page bypassed the shared host ledger or changed its old owner on denial");
        surface_paint_host_memory_thread_rejections() = rejections;
    }
    std::cout << "PASS sparse high virtual Page block addressing slot=" << high_slot << " bytes=" << value->host_bytes << '\n';
}

static void selected_original_root_graft_regression()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t facets = 4u, source = 1u;
        GpuPaintArchivePrepareOptions options;
        options.addressing = GpuPaintArchiveAddressing::BlockPaged;
        auto baseline = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted, source);
        auto top = page(1u);
        const auto nested = branch(source + 1u);
        std::copy(nested.begin(), nested.end(), top.begin());
        auto original = GpuPaintWorkingPageArchive::prepare(baseline, facets, source,
            {{source, {0u, 1u, 2u}, {branch(source), uniform(5u), uniform(1u)}, {top, page(2u)}}}, options);
        check(original && leaves(*original, original->root(0u)->node) == "[[2345]234]" &&
            original->root(1u)->node == uniform(5u), "graft needs a mixed and nondefault-uniform original");
        auto erased = GpuPaintWorkingPageArchive::prepare(original, facets, source,
            {{source + original->page_capacity(), {0u, 1u}, {uniform(0u), uniform(2u)}, {}}}, options);
        check(erased && !erased->blocks[0u], "graft fixture must actually retire the original block");
        const uint32_t current_input = source + erased->page_capacity();
        auto current = GpuPaintWorkingPageArchive::prepare(erased, facets, source,
            {{current_input, {2u, 3u}, {branch(current_input), uniform(6u)}, {page(4u)}}}, options);
        check(current && current->root(2u)->node[2] == original->root(0u)->node[2] &&
            current->blocks[0u] != original->blocks[0u] && *current->blocks[0u] != *original->blocks[0u],
            "graft fixture must reuse the old numeric address for different current payload");
        const auto freeze = [facets](const GpuPaintWorkingPageArchive& value) {
            std::string bytes;
            const auto put = [&](const auto& item) { bytes.append(reinterpret_cast<const char*>(&item), sizeof(item)); };
            put(value.source_root_count); put(value.source_page_capacity); put(value.revision);
            for (uint32_t facet = 0u; facet < facets; ++facet) {
                const auto* root = value.root(facet);
                const uint32_t present = root != nullptr; put(present);
                if (!root) continue;
                put(root->facet); put(root->node);
                put(root->logical_digest.version); put(root->logical_digest.visible_hash);
                put(root->logical_digest.structure_hash); put(root->logical_digest.explicit_node_count);
                const uint64_t count = root->blocks ? root->blocks->size() : 0u; put(count);
                if (root->blocks) for (const auto& reference : *root->blocks) { put(reference.block); put(reference.page_visits); }
            }
            const uint64_t directory_count = value.root_directory.size(); put(directory_count);
            for (const auto& directory : value.root_directory) {
                const uint32_t present = directory != nullptr; put(present);
                if (directory) put(*directory);
            }
            const uint64_t block_count = value.blocks.size(); put(block_count);
            for (const auto& block : value.blocks) {
                const uint32_t present = block != nullptr; put(present);
                const uint64_t count = block ? block->size() : 0u; put(count);
                if (block) for (const auto& packed : *block) put(packed);
            }
            const uint64_t reference_count = value.block_root_references.size(); put(reference_count);
            for (const auto count : value.block_root_references) put(count);
            const uint64_t visit_count = value.block_page_visits.size(); put(visit_count);
            for (const auto count : value.block_page_visits) put(count);
            return bytes;
        };
        const auto original_bytes = freeze(*original), current_bytes = freeze(*current);
        const auto original_identity = original->page_semantic_tree->identity;
        const auto current_identity = current->page_semantic_tree->identity;
        GpuPaintArchiveInput imported;
        const uint64_t import_base = uint64_t(source) + current->page_capacity();
        check(import_base + 2u < UINT32_MAX, "graft temporary address range overflow");
        imported.base_page_capacity = static_cast<uint32_t>(import_base);
        imported.facets = {0u, 1u};
        imported.roots = {original->root(0u)->node, original->root(1u)->node};
        GpuPaintArchiveReadCursor reader(*original);
        GpuPaintArchivePage old_top{}, old_nested{};
        const uint32_t old_top_slot = imported.roots[0u][2];
        check(reader.read_page(old_top_slot, old_top) && old_top[17] == imported.roots[0u][3],
            "graft original top generation");
        const uint32_t old_nested_slot = old_top[2u];
        check((old_top[1u] & 7u) == 3u && reader.read_page(old_nested_slot, old_nested) && old_nested[17] == old_top[3u],
            "graft original nested generation");
        imported.pages = {old_top, old_nested};
        const auto relocate = [&](GpuPaintArchiveNode& node) {
            if ((node[1] & 7u) != 3u) return;
            check(node[2] == old_top_slot || node[2] == old_nested_slot, "graft fixture has an unimported descendant");
            node[2] = imported.base_page_capacity + (node[2] == old_top_slot ? 0u : 1u);
        };
        relocate(imported.roots[0u]);
        for (auto& packed : imported.pages) for (uint32_t child = 0u; child < 4u; ++child) {
            GpuPaintArchiveNode node{packed[4u*child], packed[4u*child+1u], packed[4u*child+2u], packed[4u*child+3u]};
            relocate(node); std::copy(node.begin(), node.end(), packed.begin() + 4u*child);
        }
        auto graft = GpuPaintWorkingPageArchive::prepare(current, facets, source, {imported}, options);
        check(graft && graft->root(0u)->logical_digest == original->root(0u)->logical_digest &&
            graft->root(1u)->node == uniform(5u) && graft->root(1u)->logical_digest == original->root(1u)->logical_digest &&
            graft->root(2u)->node == current->root(2u)->node && graft->root(2u)->blocks == current->root(2u)->blocks &&
            graft->root(3u)->node == current->root(3u)->node && graft->blocks[0u] == current->blocks[0u],
            "selected graft changed an unaffected current root or lost the exact original selected value");
        SurfacePaintHierarchySnapshot expected;
        expected.default_state = SurfacePaintState::Unpainted;
        const auto append_node = [&](SurfacePaintCellKey key, SurfacePaintHierarchyNodeKind kind, SurfacePaintState state) {
            expected.nodes.push_back({key, kind, state});
        };
        const auto child_key = [](SurfacePaintCellKey parent, uint32_t child) {
            SurfacePaintCellKey key;
            check(surface_paint_child_cell_key(parent, SurfacePaintChild(child), key), "graft reference child key"); return key;
        };
        append_node(surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid);
        for (uint32_t child = 0u; child < 4u; ++child)
            append_node(child_key(surface_paint_root_cell_key(0u), child), child ? SurfacePaintHierarchyNodeKind::Uniform :
                SurfacePaintHierarchyNodeKind::Mixed, child ? SurfacePaintState(child + 1u) : SurfacePaintState::Invalid);
        for (uint32_t child = 0u; child < 4u; ++child)
            append_node(child_key(child_key(surface_paint_root_cell_key(0u), 0u), child), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(child + 2u));
        append_node(surface_paint_root_cell_key(1u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(5u));
        append_node(surface_paint_root_cell_key(2u), SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid);
        for (uint32_t child = 0u; child < 4u; ++child)
            append_node(child_key(surface_paint_root_cell_key(2u), child), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState((4u + child) % 6u));
        append_node(surface_paint_root_cell_key(3u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(6u));
        SurfacePaintSparseStructuralSnapshotReceipt expected_receipt;
        check(SurfacePaintSparseStructuralSnapshotReceipt::validate(expected, expected_receipt), "graft independent canonical reference");
        auto reference = CanonicalPageSource::create(expected_receipt, facets, source);
        check(reference && graft->page_semantic_tree->identity == reference->page_semantic_tree->identity,
            "graft complete Page identity differs from the independent literal canonical reference");
        GpuPaintCanonicalPageReceipt private_receipt;
        SurfacePaintSparseStructuralStore projected;
        check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(graft, {1u,1u,2u,1u}, facets,
            SurfacePaintState::Unpainted, 1u, 1u, current_identity, GpuPaintCanonicalPageAuthorityOperation::HeightRange,
            private_receipt) == GpuPaintTerminalPageCandidateStatus::Prepared && private_receipt.materialize_store(64u, projected) &&
            projected.snapshot_receipt().snapshot() == expected_receipt.snapshot(), "graft exact canonical projection differs");
        check(graft->blocks.size() <= 4u, "graft dependency fixture stays bounded");
        std::array<uint32_t, 4u> root_references{}, page_visits{};
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            std::array<uint32_t, 4u> visits{};
            const auto walk = [&](auto&& self, const GpuPaintArchiveNode& node, uint32_t depth) -> void {
                check(depth < 4u, "graft dependency depth/cycle bound");
                if ((node[1] & 7u) != 3u) return;
                check(node[2] >= source, "graft cannot borrow a mixed physical default subtree");
                const uint32_t block = (node[2] - source) / kGpuPaintArchivePagesPerBlock;
                check(block < visits.size(), "graft dependency address bound"); ++visits[block];
                GpuPaintArchivePage packed{};
                check(graft->read_page(node[2], packed) && packed[17] == node[3], "graft remapped generation");
                for (uint32_t child = 0u; child < 4u; ++child)
                    self(self, {packed[4u*child], packed[4u*child+1u], packed[4u*child+2u], packed[4u*child+3u]}, depth + 1u);
            };
            walk(walk, graft->root(facet)->node, 0u);
            uint32_t total = 0u;
            for (uint32_t block = 0u; block < visits.size(); ++block) {
                total += visits[block]; page_visits[block] += visits[block]; root_references[block] += visits[block] != 0u;
            }
            check(total == (facet == 0u ? 2u : (facet == 2u ? 1u : 0u)), "graft lost a reachable original/current page");
            if (graft->root(facet)->blocks) for (const auto& dependency : *graft->root(facet)->blocks) {
                check(dependency.block < visits.size() && visits[dependency.block] != 0u &&
                    dependency.page_visits == visits[dependency.block], "graft dependency set is not the exact transitive walk");
                visits[dependency.block] = 0u;
            }
            check(std::all_of(visits.begin(), visits.end(), [](uint32_t count) { return count == 0u; }), "graft omitted a dependency");
        }
        for (uint32_t block = 0u; block < graft->blocks.size(); ++block)
            check(graft->block_root_references[block] == root_references[block] && graft->block_page_visits[block] == page_visits[block],
                "graft global dependency counts differ from the independent root walks");
        auto aliased = GpuPaintWorkingPageArchive::prepare(current, facets, source,
            {{imported.base_page_capacity, {0u,1u}, {original->root(0u)->node, original->root(1u)->node}, {}}}, options);
        check(aliased && leaves(*aliased, aliased->root(0u)->node) == "[4501]" &&
            aliased->page_semantic_tree->identity != reference->page_semantic_tree->identity,
            "graft alias control failed to distinguish reused current addresses from original subtrees");
        auto stale = imported; ++stale.roots[0u][3];
        check(!GpuPaintWorkingPageArchive::prepare(current, facets, source, {stale}, options), "graft accepted a stale imported generation");
        check(freeze(*original) == original_bytes && freeze(*current) == current_bytes &&
            original->page_semantic_tree->identity == original_identity && current->page_semantic_tree->identity == current_identity,
            "graft preparation or rejection mutated original/current root, directory, dependency or payload bytes");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before, "selected root graft leaked an archive owner");
    std::cout << "PASS selected original mixed/uniform graft: reused namespace, exact canonical/Page/dependencies, immutable inputs\n";
}

int main(int argc, char** argv) try
{
    direct_provider_tag_regression();
    adaptive_archive_regression();
    if (argc == 2 && std::string(argv[1]) == "--adaptive-only") return 0;
    if (argc == 2 && std::string(argv[1]) == "--canonical-only") { canonical_source_regression(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "--fill-layout-only") { fill_page_layout_regression::run(); return 0; }
    const bool page_source_batch_only = argc == 2 && std::string(argv[1]) == "--page-source-batch-only";
    if (argc == 2 && std::string(argv[1]) == "--direct-edit-only") { direct_page_edit_regression::run(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "--fill-commit-budget-only") { page_fill_commit_budget_regression::run(); return 0; }
    const bool direct_pages_only = argc == 2 && std::string(argv[1]) == "--direct-pages-only";
    check(argc == 1 || page_source_batch_only || direct_pages_only, "unsupported working Page archive test argument");
    direct_page_archive_regression::run();
    if (direct_pages_only) return 0;
    page_source_batch_regression::run();
    if (page_source_batch_only) return 0;
    direct_page_edit_regression::run();
    block_page_address_regression();
    selected_original_root_graft_regression();
    canonical_source_regression();
    irregular_canonical_compact_regression();
    parallel_stable_window_regression();
    few_root_digest_parallel_regression();
    inherited_locality_regression();
    capacity_and_growth_regression();
    checkpoint_manifest_capacity_regression();
    density_and_host_repair_regression();
    root_projection_fragment_regression();
    external_exact_page_history_regression();
    root_projection_cold_rewarm_regression();
    root_projection_scan_resistance_regression();
    root_projection_rotated_prewarm_regression();
    root_projection_recoverable_budget_regression();
    root_projection_continuous_worker_regression();
    root_projection_continuous_slow_pause_regression();
    root_projection_resident_first_regression();
    root_projection_resident_oversized_cleanup_regression();
    page_consumer_materialization_regression();
    page_recovery_current_value_regression();
    cold_history_roundtrip_and_window_regression();
    checkpoint_cold_reuse_and_bounded_read_regression();
    compact_cold_window_capacity_regression();
    mixed_cold_history_and_failure_regression();
    clear_all_receipt_regression();
    dense_root_locality_regression();
    sealed_brush_indivisible_unit_regression();
    selective_layout_repair_regression();
    constexpr uint32_t source_pages = 32;
    {
        auto high_page = page(1);
        const uint32_t materials[]{6u, 18u, 32u, 64u};
        for (unsigned child = 0; child < 4; ++child) high_page[child * 4] = materials[child];
        GpuPaintArchiveInput input{source_pages, {1}, {branch(source_pages)}, {high_page}};
        auto high = GpuPaintWorkingPageArchive::prepare({}, 1000, source_pages, {input});
        check(high && leaves(*high, high->root(1)->node) == "[6183264]", "archive lost high material IDs");
        for (uint32_t invalid_state : {65u, 255u, 256u}) {
            input.pages[0][0] = invalid_state;
            check(!GpuPaintWorkingPageArchive::prepare({}, 1000, source_pages, {input}), "archive accepted an invalid uniform state");
        }
        check(leaves(*high, high->root(1)->node) == "[6183264]", "rejected archive mutated a prior publication");
    }
    GpuPaintArchiveInput initial{source_pages, {1}, {branch(source_pages)}, {page(1), page(5)}};
    auto a = GpuPaintWorkingPageArchive::prepare({}, 1000, source_pages, {initial});
    check(a && a->appended_page_count == 1 && a->host_bytes == 80, "copy only reachable delta pages");
    check(leaves(*a, a->root(1)->node) == "[1234]", "first partition states changed");
    const uint32_t next_base = source_pages + a->page_capacity();
    GpuPaintArchiveInput delta{next_base, {2}, {branch(next_base)}, {page(3)}};
    auto b = GpuPaintWorkingPageArchive::prepare(a, 1000, source_pages, {delta});
    check(b && b->blocks[0] == a->blocks[0] && b->appended_page_count == 1, "unchanged block was recopied");
    check(leaves(*b, b->root(1)->node) == "[1234]" && leaves(*b, b->root(2)->node) == "[3450]", "checkpoint changed old leaves");
    GpuPaintArchiveInput nested{source_pages + b->page_capacity(), {1}, {}, {page(0)}};
    nested.roots = {branch(nested.base_page_capacity)};
    std::copy(b->root(1)->node.begin(), b->root(1)->node.end(), nested.pages[0].begin());
    auto c = GpuPaintWorkingPageArchive::prepare(b, 1000, source_pages, {nested});
    check(c && c->blocks[0] == b->blocks[0] && c->root(1)->blocks->size() == 2, "lost cross-checkpoint dependencies");
    check(leaves(*c, c->root(1)->node) == "[[1234]123]", "nested geometry changed");
    // Erase releases dead blocks privately, without mutating the previous READY.
    GpuPaintArchiveInput erase{source_pages + c->page_capacity(), {1}, {uniform(0)}, {}};
    auto d = GpuPaintWorkingPageArchive::prepare(c, 1000, source_pages, {erase});
    check(d && !d->blocks[0] && !d->blocks[2] && d->blocks[1] == c->blocks[1], "dead block collection failed");
    check(d->host_bytes == 80 && d->appended_page_count == 0, "erase copied unchanged pages");
    check(leaves(*c, c->root(1)->node) == "[[1234]123]", "old READY changed before publication");
    // Reuse dead virtual blocks without mutating the previous publication.
    const uint32_t reuse_base = source_pages + d->page_capacity();
    auto reused = GpuPaintWorkingPageArchive::prepare(d, 1000, source_pages,
        {{reuse_base, {3}, {branch(reuse_base)}, {page(4)}}});
    check(reused && reused->blocks.size() == d->blocks.size() &&
        leaves(*reused, reused->root(3)->node) == "[4501]", "dead virtual block was not reused");
    check(leaves(*c, c->root(1)->node) == "[[1234]123]", "block reuse modified older snapshot");
    auto malformed = delta; malformed.roots[0][3] = 999;
    check(!GpuPaintWorkingPageArchive::prepare(a, 1000, source_pages, {malformed}), "stale generation accepted");
    malformed = delta;
    std::copy(malformed.roots[0].begin(), malformed.roots[0].end(), malformed.pages[0].begin());
    check(!GpuPaintWorkingPageArchive::prepare(a, 1000, source_pages, {malformed}), "cycle accepted");
    malformed = delta; malformed.roots[0][2] += 100;
    check(!GpuPaintWorkingPageArchive::prepare(a, 1000, source_pages, {malformed}), "missing page accepted");
    malformed = delta; malformed.base_page_capacity = source_pages;
    check(!GpuPaintWorkingPageArchive::prepare(a, 1000, source_pages, {malformed}), "overlapping ranges accepted");
    // Initial conversion of both old flat layers preserves capacity gaps.
    GpuPaintArchiveInput flat0{source_pages, {5}, {branch(source_pages)}, {page(2)}};
    GpuPaintArchiveInput flat1{source_pages + 100, {5}, {branch(source_pages + 100)}, {page(4)}};
    std::copy(flat0.roots[0].begin(), flat0.roots[0].end(), flat1.pages[0].begin());
    auto flat = GpuPaintWorkingPageArchive::prepare({}, 1000, source_pages, {flat0, flat1});
    check(flat && leaves(*flat, flat->root(5)->node) == "[[2345]501]", "two-layer conversion lost a subtree");
    // Page-native overlap keeps the GPU virtual addresses of a completed
    // packet. The next packet appends at the exact physical end and merges
    // changed roots without relocating the first packet.
    GpuPaintArchivePrepareOptions stable_options;
    stable_options.stable_page_addresses = true;
    stable_options.max_workers = 4u;
    const uint32_t stable_base = source_pages + 4096u;
    auto stable_a = GpuPaintWorkingPageArchive::prepare({}, 1000, source_pages,
        {{stable_base, {7u}, {branch(stable_base)}, {page(2u)}}}, stable_options);
    check(stable_a && stable_a->stable_page_end == stable_base + 1u &&
        stable_a->prepare_worker_count >= 1u && stable_a->root(7u)->node[2] == stable_base,
        "stable archive packet changed its physical page address");
    stable_options.accumulate_changed_roots = true;
    auto stable_b = GpuPaintWorkingPageArchive::prepare(stable_a, 1000, source_pages,
        {{stable_base + 1u, {8u}, {branch(stable_base + 1u)}, {page(4u)}}}, stable_options);
    check(stable_b && stable_b->stable_page_end == stable_base + 2u &&
        stable_b->root(7u)->node[2] == stable_base && stable_b->root(8u)->node[2] == stable_base + 1u &&
        stable_b->checkpoint_base.expired() &&
        stable_b->checkpoint_changed_root_indices.size() == 2u &&
        stable_b->appended_page_count == 2u && stable_a->blocks[1]->size() == 1u &&
        leaves(*stable_b, stable_b->root(7u)->node) == "[2345]" &&
        leaves(*stable_b, stable_b->root(8u)->node) == "[4501]",
        "stable archive packet merge lost an earlier page");
    check(stable_b->growth.stable_cloned_pages == 1u &&
        stable_b->blocks[1]->capacity() == 2u && stable_a->blocks[1]->size() == 1u,
        "stable partial-block append overallocated or mutated the predecessor");
    // More logical blocks than GPU cache slots: all old payloads stay shared.
    auto many = a;
    for (uint32_t i = 2; i < 240; ++i) {
        const uint32_t base = source_pages + many->page_capacity();
        auto next = GpuPaintWorkingPageArchive::prepare(many, 1000, source_pages,
            {{base, {i}, {branch(base)}, {page(i % 6)}}});
        check(next && next->appended_page_count == 1 && next->blocks[0] == many->blocks[0], "cumulative checkpoint copy");
        many = std::move(next);
    }
    check(many->blocks.size() == 239 && many->host_bytes == 239 * 80, "archive tied to cache capacity");
    for (uint32_t i = 1; i < 240; ++i) check(!leaves(*many, many->root(i)->node).empty(), "cold root lost");
    std::cout << "working page archive: exact partitions, sharing, erase, rejection, and 239 blocks passed\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
