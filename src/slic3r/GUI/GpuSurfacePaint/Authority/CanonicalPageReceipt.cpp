#include "CanonicalPageReceipt.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include "../Archive/CanonicalPageSource.hpp"
#include "../Archive/CanonicalRootProjectionCache.hpp"
#include "../Archive/PageCompatibilityArtifacts.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

namespace Slic3r::GUI {
struct GpuPaintCanonicalPageReceipt::ProjectionCache {
    std::mutex mutex;
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
    SurfacePaintSparseStructuralIdentity identity;
    GpuPaintPageSemanticIdentityV2 page_identity;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity encoded_identity;
    bool encoded_identity_complete = false;
    // Created afresh for each immutable value. Only receipt copies and proved
    // physical cold rebinds share it; revision numbers never authorize reuse.
    SurfacePaintSparseStructuralIdentityBuilder encoded_identity_prefix;
    uint64_t encoded_identity_prefix_nodes = 0u, encoded_identity_total_nodes = 0u;
    uint32_t encoded_identity_next_facet = 0u;
    bool encoded_identity_prefix_valid = false;
    // A bounded scheduling checkpoint, independent of the canonical identity
    // prefix. Only exact receipt copies/verified cold rebinds share this domain.
    size_t artifact_priority_start = 0u, artifact_priority_scanned = 0u;
    uint64_t artifact_priority_last_cost = 0u;
    size_t artifact_priority_last_index = 0u;
    bool artifact_priority_initialized = false, artifact_priority_last_valid = false;
    bool artifact_priority_complete = false;
};
struct GpuPaintCanonicalPageReceipt::FragmentWorkspace {
    SurfacePaintHostVector<GpuPaintRootProjectionNode> scratch;
    GpuPaintArchiveReadCursor reader;
    size_t resident_metadata_cursor = 0u, resident_cursor = 0u;
    bool resident_hints_validated = false;
    std::array<uint64_t, 64u> resident_refreshed{}; // At most 4096 scalar hints.
    FragmentWorkspace(const GpuPaintWorkingPageArchive& archive, uint32_t reader_blocks)
        : reader(archive, reader_blocks) {}
};
namespace {
struct MeasurePageArtifactTime {
    uint64_t& elapsed;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    ~MeasurePageArtifactTime() {
        elapsed += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count());
    }
};
uint64_t mix64(uint64_t value)
{
    value ^= value >> 30u;
    value *= 0xbf58476d1ce4e5b9ull;
    value ^= value >> 27u;
    value *= 0x94d049bb133111ebull;
    return value ^ (value >> 31u);
}
void append_manifest_word(uint64_t& hash, uint64_t value)
{
    hash = mix64(hash ^ mix64(value + 0x9e3779b97f4a7c15ull));
}

GpuPaintCanonicalRootDigest default_root_digest(
    uint32_t facet, SurfacePaintState state)
{
    auto digest = gpu_paint_begin_canonical_root_digest();
    gpu_paint_append_canonical_root_digest(
        digest, facet, 0u, 0u, 1u, static_cast<uint32_t>(state));
    return digest;
}

using FoldedArchiveNode = GpuPaintRootProjectionNode;
using CompactArchiveNode = SurfacePaintCompatibilityCompactRootNode;

struct FoldedArchiveSubtree {
    bool uniform = false;
    uint32_t state = UINT32_MAX;
};

bool reject_page_materialization(GpuPaintPageMaterializationReport* report,
    GpuPaintPageMaterializationFailure failure, uint32_t page = UINT32_MAX) noexcept
{
    if (report) { report->failure = failure; report->page = page; }
    return false;
}

template<class Node>
bool append_folded_archive_subtree(
    const GpuPaintWorkingPageArchive& archive,
    const GpuPaintArchiveNode& node,
    uint32_t depth,
    uint64_t child_path,
    SurfacePaintHostVector<Node>& nodes,
    FoldedArchiveSubtree& out_subtree,
    uint64_t& visited_nodes,
    const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
    GpuPaintPageMaterializationReport* report,
    GpuPaintArchiveReadCursor* private_reader = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr,
    const GpuPaintArchiveBlockReferences* dependencies = nullptr,
    bool* dependencies_complete = nullptr,
    uint64_t encoded_blocks_at_root_start = UINT64_MAX)
{
    using F = GpuPaintPageMaterializationFailure;
    if ((visited_nodes++ & 4095u) == 0u) {
        if ((work && !work->wait(cancel_requested)) ||
            (cancel_requested && cancel_requested->load(std::memory_order_relaxed)))
            return reject_page_materialization(report, F::Cancelled);
    }
    if (depth > 30u) return reject_page_materialization(report, F::DepthLimit);
    const auto append_node = [&](uint32_t kind, uint32_t state) {
        Node value;
        value.level = static_cast<uint16_t>(depth);
        // Over-depth repair nodes are provisional and must fold away. Compact
        // projections reject survivors before normalization or identity hashing.
        value.child_path = static_cast<decltype(value.child_path)>(child_path);
        value.kind = static_cast<decltype(value.kind)>(kind);
        value.state = static_cast<decltype(value.state)>(state);
        nodes.push_back(value);
    };
    if (nodes.size() >= max_root_scratch_nodes)
        return reject_page_materialization(report, F::RootScratchLimit);

    const uint32_t kind = node[1] & 7u;
    const auto split = gpu_paint_sparse_subdivision(node[1]);
    if (!gpu_paint_sparse_node_tag_valid(node[1]))
        return reject_page_materialization(report, F::InvalidNode);
    const size_t subtree_begin = nodes.size();
    if (kind == 1u) {
        if (!surface_paint_hierarchy_state_code_is_valid(node[0]) ||
            node[2] != UINT32_MAX || node[3] != 0u)
            return reject_page_materialization(report, F::InvalidNode);
        append_node(1u, node[0]);
        out_subtree.uniform = true;
        out_subtree.state = node[0];
        return true;
    }
    if (kind != 3u ||
        node[0] != static_cast<uint32_t>(SurfacePaintState::Invalid) ||
        node[2] == UINT32_MAX || node[3] == 0u)
        return reject_page_materialization(report, F::InvalidNode);

    if (dependencies_complete) {
        if (node[2] < archive.source_page_capacity || !dependencies) *dependencies_complete = false;
        else {
            const uint32_t block = (node[2] - archive.source_page_capacity) / kGpuPaintArchivePagesPerBlock;
            const auto found = std::lower_bound(dependencies->begin(), dependencies->end(), block,
                [](const auto& reference, uint32_t id) { return reference.block < id; });
            if (found == dependencies->end() || found->block != block) *dependencies_complete = false;
        }
    }
    GpuPaintArchivePage page;
    if (!(private_reader ? private_reader->read_projection_page(node[2], page, encoded_blocks_at_root_start) :
                          archive.read_page(node[2], page)))
        return reject_page_materialization(report, F::ArchiveRead, node[2]);
    if (page[17] != node[3])
        return reject_page_materialization(report, F::PageGeneration, node[2]);
    if ((page[18] & 7u) != 3u || page[19] != 0u)
        return reject_page_materialization(report, F::PageFormat, node[2]);

    if (!gpu_paint_archive_padding_valid(page, split))
        return reject_page_materialization(report, F::PageFormat, node[2]);
    append_node(gpu_paint_sparse_mixed_tag(split), static_cast<uint32_t>(SurfacePaintState::Invalid));
    bool children_uniform = true;
    uint32_t uniform_state = UINT32_MAX;
    for (uint32_t child_index = 0u; child_index < surface_paint_subdivision_child_count(split); ++child_index) {
        const size_t offset = size_t(child_index) * 4u;
        const GpuPaintArchiveNode child{{
            page[offset], page[offset + 1u],
            page[offset + 2u], page[offset + 3u]}};
        FoldedArchiveSubtree child_subtree;
        if (!append_folded_archive_subtree(
                archive, child, depth + 1u,
                child_path |
                    (uint64_t(child_index) << (2u * depth)),
                nodes, child_subtree, visited_nodes, cancel_requested, max_root_scratch_nodes, report,
                private_reader, work, dependencies, dependencies_complete, encoded_blocks_at_root_start))
            return false;
        if (!child_subtree.uniform) {
            children_uniform = false;
        } else if (uniform_state == UINT32_MAX) {
            uniform_state = child_subtree.state;
        } else if (uniform_state != child_subtree.state) {
            children_uniform = false;
        }
    }

    if (children_uniform && uniform_state != UINT32_MAX) {
        nodes.resize(subtree_begin);
        append_node(1u, uniform_state);
        out_subtree.uniform = true;
        out_subtree.state = uniform_state;
    } else {
        out_subtree.uniform = false;
        out_subtree.state = UINT32_MAX;
    }
    return true;
}


// Normalize the existing folded vector without another root-sized allocation.
// child_path is root-first in low bits: numeric canonical order requires its
// highest occupied byte first within each level, rather than ordinary BFS.
template<class Node>
bool normalize_large_folded_archive_root(
    SurfacePaintHostVector<Node>& nodes,
    const std::atomic<bool>* cancel_requested,
    const SurfacePaintBackgroundWorkControl* work,
    GpuPaintPageMaterializationReport* report)
{
    struct Workspace {
        std::array<size_t, 256u> count, begin, next;
    } workspace;
    static_assert(sizeof(Workspace) <= 6u * 1024u,
        "normalization uses one shared bounded bucket workspace");
    // At most eight scalar recursion frames share this workspace. The current
    // 128 KiB root stack reserve remains unchanged; no per-root array is added.
    size_t operations = 0u;
    const auto stopped = [&] {
        return (work && !work->wait(cancel_requested)) ||
            (cancel_requested && cancel_requested->load(std::memory_order_relaxed));
    };
    const auto poll = [&] {
        if ((++operations & 4095u) != 0u || !stopped()) return true;
        return reject_page_materialization(report, GpuPaintPageMaterializationFailure::Cancelled);
    };
    if (stopped()) return reject_page_materialization(report, GpuPaintPageMaterializationFailure::Cancelled);
    const auto partition = [&](size_t first, size_t last, const auto& bucket) {
        workspace.count.fill(0u);
        for (size_t i = first; i < last; ++i) {
            if (!poll()) return false;
            ++workspace.count[bucket(nodes[i])];
        }
        size_t offset = first;
        for (size_t b = 0u; b < workspace.count.size(); ++b) {
            workspace.begin[b] = workspace.next[b] = offset;
            offset += workspace.count[b];
        }
        for (size_t b = 0u; b < workspace.count.size(); ++b) {
            const size_t end = workspace.begin[b] + workspace.count[b];
            while (workspace.next[b] < end) {
                if (!poll()) return false;
                const auto destination = bucket(nodes[workspace.next[b]]);
                if (destination == b) {
                    ++workspace.next[b];
                } else {
                    std::swap(nodes[workspace.next[b]], nodes[workspace.next[destination]++]);
                }
            }
        }
        return true;
    };
    const auto sort_path = [&](const auto& self, size_t first, size_t last, uint32_t shift) -> bool {
        if (last - first < 128u) {
            if (stopped()) return reject_page_materialization(report, GpuPaintPageMaterializationFailure::Cancelled);
            std::sort(nodes.begin() + first, nodes.begin() + last,
                [](const auto& lhs, const auto& rhs) { return lhs.child_path < rhs.child_path; });
            return true;
        }
        const auto bucket = [&](const auto& node) { return uint8_t(node.child_path >> shift); };
        if (!partition(first, last, bucket)) return false;
        if (shift == 0u) return true;
        // Recursion reuses the same bucket arrays. Save scalar run bounds
        // instead of depending on a parent's counters after a child returns.
        size_t run_begin = first;
        while (run_begin < last) {
            size_t run_end = run_begin + 1u;
            const auto digit = bucket(nodes[run_begin]);
            while (run_end < last && bucket(nodes[run_end]) == digit) {
                if (!poll()) return false;
                ++run_end;
            }
            if (run_end - run_begin > 1u && !self(self, run_begin, run_end, shift - 8u)) return false;
            run_begin = run_end;
        }
        return true;
    };
    // Physical traversal has already rejected depth > 30 before appending.
    if (!partition(0u, nodes.size(), [](const auto& node) { return uint8_t(node.level); })) return false;
    size_t level_begin = 0u;
    while (level_begin < nodes.size()) {
        size_t level_end = level_begin + 1u;
        const uint32_t level = nodes[level_begin].level;
        if (level > 30u) return reject_page_materialization(report, GpuPaintPageMaterializationFailure::DepthLimit);
        while (level_end < nodes.size() && nodes[level_end].level == level) {
            if (!poll()) return false;
            ++level_end;
        }
        if (level != 0u && level_end - level_begin > 1u &&
            !sort_path(sort_path, level_begin, level_end, ((2u * level - 1u) / 8u) * 8u))
            return false;
        level_begin = level_end;
    }
    return !stopped() || reject_page_materialization(report, GpuPaintPageMaterializationFailure::Cancelled);
}

template<class Node>
bool folded_archive_root_digest(
    const GpuPaintWorkingPageArchive& archive,
    const GpuPaintArchiveRoot& root,
    SurfacePaintHostVector<Node>& scratch,
    GpuPaintCanonicalRootDigest& out_digest,
    uint32_t& out_root_kind,
    uint32_t& out_root_state,
    const std::atomic<bool>* cancel_requested,
    size_t max_root_scratch_nodes = std::numeric_limits<size_t>::max(),
    GpuPaintPageMaterializationReport* report = nullptr,
    GpuPaintArchiveReadCursor* private_reader = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr,
    bool* dependencies_complete = nullptr)
{
    scratch.clear();
    uint64_t visited_nodes = 0u;
    FoldedArchiveSubtree subtree;
    if (!append_folded_archive_subtree(
            archive, root.node, 0u, 0u, scratch, subtree,
            visited_nodes, cancel_requested, max_root_scratch_nodes, report, private_reader, work,
            root.blocks.get(), dependencies_complete, private_reader ? private_reader->stats().encoded_blocks : UINT64_MAX))
        return false;
    if (scratch.empty())
        return reject_page_materialization(report, GpuPaintPageMaterializationFailure::InvalidNode);
    if constexpr (std::is_same<Node, CompactArchiveNode>::value) {
        // Physical repair input may exceed the CPU depth and still fold to a
        // valid root. Only the surviving nodes need exact CPU-domain paths.
        for (const auto& node : scratch)
            if (node.level > kSurfacePaintMaxLevel || ((node.kind & 7u) == 3u && node.level >= kSurfacePaintMaxLevel))
                return reject_page_materialization(report, GpuPaintPageMaterializationFailure::InvalidSnapshot);
    }
    if (cancel_requested != nullptr &&
        cancel_requested->load(std::memory_order_relaxed))
        return reject_page_materialization(report, GpuPaintPageMaterializationFailure::Cancelled);
    // Recursive page traversal is depth-first, while the canonical snapshot
    // contract is ordered by (facet, level, child_path). Normalize the small
    // per-root scratch before hashing or feeding the streaming Store identity;
    // otherwise a depth-2 child can incorrectly precede a later depth-1 child.
    if (scratch.size() < 1024u) {
        std::sort(scratch.begin(), scratch.end(),
            [](const Node& lhs, const Node& rhs) {
                return lhs.level != rhs.level ? lhs.level < rhs.level :
                    lhs.child_path < rhs.child_path;
            });
    } else if (!normalize_large_folded_archive_root(scratch, cancel_requested, work, report)) {
        return false;
    }

    auto digest = gpu_paint_begin_canonical_root_digest();
    for (const Node& node : scratch) {
        gpu_paint_append_canonical_root_digest(
            digest, root.facet, node.level, node.child_path,
            node.kind, node.state);
    }
    out_root_kind = scratch.front().kind;
    out_root_state = scratch.front().state;
    out_digest = digest;
    return digest.valid() || reject_page_materialization(report, GpuPaintPageMaterializationFailure::RootDigest);
}

// Reuse is based on the exact immutable transitive payload, never a digest
// alone. Completed roots remain in the source-owned bounded cache on cancel.
bool project_root_with_cache(const GpuPaintWorkingPageArchive& archive,
    const GpuPaintArchiveRoot& root, SurfacePaintHostVector<FoldedArchiveNode>& scratch,
    GpuPaintCanonicalRootDigest& digest, uint32_t& kind, uint32_t& state,
    const std::shared_ptr<GpuPaintCanonicalRootProjectionCache>& cache,
    const std::atomic<bool>* cancel, size_t scratch_limit,
    GpuPaintPageMaterializationReport& report, GpuPaintArchiveReadCursor* reader,
    const SurfacePaintBackgroundWorkControl* work, bool allow_evict = false,
    bool retain_folded_projection = true)
{
    if ((work && !work->wait(cancel)) || (cancel && cancel->load(std::memory_order_relaxed)))
        return reject_page_materialization(&report, GpuPaintPageMaterializationFailure::Cancelled);
    uint64_t reused = 0u;
    if (cache && cache->find(archive, root, scratch, scratch_limit, reused)) {
        digest = root.logical_digest;
        kind = scratch.front().kind; state = scratch.front().state;
        ++report.root_cache_reused_roots; report.root_cache_reused_nodes += reused;
        return true;
    }
    bool dependencies_complete = true;
    if (!folded_archive_root_digest(archive, root, scratch, digest, kind, state,
            cancel, scratch_limit, &report, reader, work, &dependencies_complete)) return false;
    if (digest != root.logical_digest)
        return reject_page_materialization(&report, GpuPaintPageMaterializationFailure::RootDigest);
    // The physical decoder also handles repair fixtures deeper than the CPU
    // domain. Such roots must never become verified reusable CPU fragments.
    const bool cpu_domain_valid = std::all_of(scratch.begin(), scratch.end(), [](const auto& node) {
        return node.level <= kSurfacePaintMaxLevel &&
            ((node.kind & 7u) != 3u || node.level < kSurfacePaintMaxLevel);
    });
    if (!cpu_domain_valid)
        return reject_page_materialization(&report, GpuPaintPageMaterializationFailure::InvalidSnapshot);
    if (retain_folded_projection && cache && dependencies_complete && cache->insert(archive, root, scratch, allow_evict))
        ++report.root_cache_stored_roots;
    return true;
}

struct CaptureRootCacheStats {
    std::shared_ptr<GpuPaintCanonicalRootProjectionCache> cache;
    GpuPaintPageMaterializationReport& report;
    ~CaptureRootCacheStats() {
        if (cache) report.root_cache_retained_bytes = cache->retained_bytes();
        report.root_cache_global_retained_bytes = GpuPaintCanonicalRootProjectionCache::globally_retained_bytes();
    }
};

GpuPaintCanonicalRootDigest begin_tree_node(
    uint64_t domain, uint32_t index) noexcept
{
    GpuPaintCanonicalRootDigest digest;
    digest.version = kGpuPaintCanonicalRootDigestVersion;
    digest.visible_hash = mix64(
        0x8fd6c4a95b1732e1ull ^ domain ^ uint64_t(index));
    digest.structure_hash = mix64(
        0x31e27b9d46a5c8f0ull ^ (domain << 1u) ^ uint64_t(index));
    digest.explicit_node_count = 0u;
    return digest;
}

bool initialize_root_digest_tree(
    uint32_t root_count,
    GpuPaintCanonicalRootDigestTree& out)
{
    if (root_count == 0u)
        return false;
    const uint32_t chunk_count =
        root_count / kGpuPaintCanonicalRootDigestTreeChunkRoots +
        (root_count % kGpuPaintCanonicalRootDigestTreeChunkRoots != 0u);
    uint32_t leaf_base = 1u;
    while (leaf_base < chunk_count) {
        if (leaf_base > std::numeric_limits<uint32_t>::max() / 2u)
            return false;
        leaf_base *= 2u;
    }
    GpuPaintCanonicalRootDigestTree tree;
    tree.version = kGpuPaintCanonicalRootDigestTreeVersion;
    tree.root_count = root_count;
    tree.chunk_roots = kGpuPaintCanonicalRootDigestTreeChunkRoots;
    tree.chunk_count = chunk_count;
    tree.leaf_base = leaf_base;
    tree.nodes.resize(size_t(leaf_base) * 2u);
    for (uint32_t chunk = 0u; chunk < leaf_base; ++chunk) {
        tree.nodes[leaf_base + chunk] = begin_tree_node(
            0x4348554e4b5f5631ull, chunk);
    }
    out = std::move(tree);
    return true;
}

bool append_root_digest_tree_leaf(
    GpuPaintCanonicalRootDigestTree& tree,
    uint32_t facet,
    const GpuPaintCanonicalRootDigest& root) noexcept
{
    if (!root.valid() || facet >= tree.root_count ||
        tree.chunk_roots == 0u || tree.leaf_base == 0u)
        return false;
    const uint32_t chunk = facet / tree.chunk_roots;
    if (chunk >= tree.chunk_count ||
        size_t(tree.leaf_base + chunk) >= tree.nodes.size())
        return false;
    auto& leaf = tree.nodes[tree.leaf_base + chunk];
    append_manifest_word(leaf.visible_hash, facet);
    append_manifest_word(leaf.visible_hash, root.visible_hash);
    append_manifest_word(leaf.visible_hash, root.explicit_node_count);
    append_manifest_word(leaf.structure_hash, facet);
    append_manifest_word(leaf.structure_hash, root.structure_hash);
    append_manifest_word(leaf.structure_hash, root.explicit_node_count);
    if (root.explicit_node_count >
        std::numeric_limits<uint64_t>::max() -
            leaf.explicit_node_count)
        return false;
    leaf.explicit_node_count += root.explicit_node_count;
    return true;
}

bool finalize_root_digest_tree(
    GpuPaintCanonicalRootDigestTree& tree) noexcept
{
    if (tree.leaf_base == 0u ||
        tree.nodes.size() != size_t(tree.leaf_base) * 2u)
        return false;
    for (uint32_t parent = tree.leaf_base - 1u; parent != 0u; --parent) {
        const auto& lhs = tree.nodes[parent * 2u];
        const auto& rhs = tree.nodes[parent * 2u + 1u];
        auto combined = begin_tree_node(0x4d45524b4c455631ull, parent);
        append_manifest_word(combined.visible_hash, lhs.visible_hash);
        append_manifest_word(combined.visible_hash, rhs.visible_hash);
        append_manifest_word(combined.visible_hash,
                             lhs.explicit_node_count);
        append_manifest_word(combined.visible_hash,
                             rhs.explicit_node_count);
        append_manifest_word(combined.structure_hash, lhs.structure_hash);
        append_manifest_word(combined.structure_hash, rhs.structure_hash);
        append_manifest_word(combined.structure_hash,
                             lhs.explicit_node_count);
        append_manifest_word(combined.structure_hash,
                             rhs.explicit_node_count);
        if (rhs.explicit_node_count >
            std::numeric_limits<uint64_t>::max() -
                lhs.explicit_node_count)
            return false;
        combined.explicit_node_count =
            lhs.explicit_node_count + rhs.explicit_node_count;
        tree.nodes[parent] = combined;
    }
    return tree.valid();
}

bool page_semantic_tree_matches(
    const std::shared_ptr<const GpuPaintPageSemanticChunkTree>& tree,
    uint32_t root_count, SurfacePaintState default_state) noexcept
{
    return tree != nullptr && tree->valid() &&
        tree->root_count == root_count &&
        tree->default_state == static_cast<uint32_t>(default_state) &&
        tree->identity.valid() &&
        tree->identity.root_count == root_count &&
        tree->identity.default_state ==
            static_cast<uint32_t>(default_state);
}
}

bool GpuPaintCanonicalRootDigestTree::valid() const noexcept
{
    return version == kGpuPaintCanonicalRootDigestTreeVersion &&
        root_count != 0u &&
        chunk_roots == kGpuPaintCanonicalRootDigestTreeChunkRoots &&
        chunk_count == root_count / chunk_roots +
            (root_count % chunk_roots != 0u) &&
        leaf_base != 0u && (leaf_base & (leaf_base - 1u)) == 0u &&
        leaf_base >= chunk_count &&
        nodes.size() == size_t(leaf_base) * 2u &&
        nodes[1u].valid() &&
        nodes[1u].explicit_node_count >= root_count;
}

const GpuPaintCanonicalRootDigest*
GpuPaintCanonicalRootDigestTree::root() const noexcept
{
    return valid() ? &nodes[1u] : nullptr;
}

uint64_t GpuPaintCanonicalRootDigestTree::retained_bytes() const noexcept
{
    const uint64_t capacity = static_cast<uint64_t>(nodes.capacity());
    return capacity > std::numeric_limits<uint64_t>::max() /
            sizeof(GpuPaintCanonicalRootDigest) ?
        std::numeric_limits<uint64_t>::max() :
        capacity * sizeof(GpuPaintCanonicalRootDigest);
}

bool GpuPaintCanonicalPageReceipt::prepare_store_projection(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const SurfacePaintSparseStructuralSnapshotReceipt& store_receipt,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint32_t root_count,
    SurfacePaintState default_state,
    GpuPaintCanonicalPageReceipt& out) noexcept
{
    if (!archive || !archive->canonical_source || root_count == 0u ||
        !page_semantic_tree_matches(
            archive->page_semantic_tree, root_count, default_state) ||
        archive->source_root_count != root_count ||
        !archive->canonical_source->matches_archive(*archive) ||
        identity.identity_version != kSurfacePaintSparseStructuralHashVersion ||
        identity.visible_hash == 0u || identity.structure_hash == 0u ||
        !surface_paint_hierarchy_state_is_valid(default_state))
        return false;

    const auto& canonical = archive->canonical_source->receipt();
    if (!canonical.valid() || canonical.identity() != identity ||
        canonical.snapshot().default_state != default_state ||
        (store_receipt.valid() &&
         (store_receipt.identity() != identity ||
          store_receipt.snapshot().default_state != default_state ||
          store_receipt.hierarchy_shared() != canonical.hierarchy_shared())))
        return false;

    GpuPaintCanonicalPageReceipt prepared;
    prepared.m_version = kGpuPaintCanonicalPageReceiptVersion;
    prepared.m_provenance =
        GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection;
    prepared.m_revision = revision;
    prepared.m_identity = identity;
    prepared.m_root_count = root_count;
    prepared.m_default_state = default_state;
    prepared.m_archive = archive;
    prepared.m_store_receipt = canonical;
    prepared.m_page_semantic_tree = archive->page_semantic_tree;
    prepared.m_page_semantic_identity =
        archive->page_semantic_tree->identity;
    prepared.m_compatibility_identity_available = true;
    // Every receipt may be consumed concurrently by the projection worker,
    // close continuation, and history prewarm. Initialize the shared cache at
    // construction time so materialize_store() never races on lazy pointer
    // publication for this factory's receipts.
    prepared.m_projection_cache = std::make_shared<ProjectionCache>();
    out = std::move(prepared);
    return true;
}

GpuPaintTerminalPageCandidateStatus GpuPaintCanonicalPageReceipt::
prepare_terminal_page_semantic_candidate(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const SurfacePaintRevision& target_revision,
    uint32_t root_count,
    SurfacePaintState default_state,
    uint64_t base_commit_revision,
    uint64_t working_update_serial,
    const GpuPaintPageSemanticIdentityV2& predecessor_semantic_identity,
    GpuPaintCanonicalPageAuthorityOperation authority_operation,
    GpuPaintCanonicalPageReceipt& out) noexcept
{
    try {
        if (!archive || !archive->canonical_source || root_count == 0u ||
            archive->source_root_count != root_count ||
            !page_semantic_tree_matches(
                archive->page_semantic_tree, root_count, default_state) ||
            working_update_serial == 0u ||
            !gpu_paint_canonical_page_authority_operation_enabled(
                authority_operation) ||
            target_revision.mesh_revision == 0u ||
            target_revision.domain_revision == 0u ||
            target_revision.stroke_id == 0u ||
            base_commit_revision == std::numeric_limits<uint64_t>::max() ||
            target_revision.commit_revision != base_commit_revision + 1u ||
            !surface_paint_hierarchy_state_is_valid(default_state) ||
            archive->canonical_replaced_roots.size() > UINT32_MAX)
            return GpuPaintTerminalPageCandidateStatus::Rejected;

        const auto& baseline = archive->canonical_source->receipt();
        const bool implicit_default_origin =
            archive->canonical_source->matches_implicit_default(
                root_count, default_state,
                archive->canonical_source->page_semantic_identity());
        if (archive->canonical_source->default_state() != default_state ||
            (!baseline.valid() && !implicit_default_origin) ||
            !predecessor_semantic_identity.valid() ||
            predecessor_semantic_identity.root_count != root_count ||
            predecessor_semantic_identity.default_state !=
                static_cast<uint32_t>(default_state))
            return GpuPaintTerminalPageCandidateStatus::Rejected;

        // canonical_source is the immutable origin of the archive chain, not
        // necessarily the value at the start of this stroke. The caller has
        // already proved and frozen the current owner/residency tuple; compare
        // against that semantic predecessor so consecutive Page-native strokes
        // cannot be mistaken for changes relative to the original source.
        if (archive->page_semantic_tree->identity ==
            predecessor_semantic_identity)
            return GpuPaintTerminalPageCandidateStatus::NoChange;

        uint64_t manifest_hash = 1469598103934665603ull;
        append_manifest_word(
            manifest_hash, kGpuPaintCanonicalPageReceiptVersion);
        append_manifest_word(manifest_hash, working_update_serial);
        append_manifest_word(
            manifest_hash, archive->canonical_replaced_roots.size());
        append_manifest_word(manifest_hash, archive->revision);
        append_manifest_word(
            manifest_hash,
            archive->page_semantic_tree->identity.visible_hash);
        append_manifest_word(
            manifest_hash,
            archive->page_semantic_tree->identity.structure_hash);
        append_manifest_word(
            manifest_hash,
            archive->page_semantic_tree->identity.logical_node_count);

        GpuPaintCanonicalPageReceipt prepared;
        prepared.m_version = kGpuPaintCanonicalPageReceiptVersion;
        prepared.m_provenance =
            GpuPaintCanonicalPageReceiptProvenance::
                TerminalWorkingCandidate;
        prepared.m_revision = target_revision;
        prepared.m_root_count = root_count;
        prepared.m_default_state = default_state;
        prepared.m_archive = archive;
        // If a CPU baseline exists it is retained for later reconciliation,
        // but an implicit-default first stroke is intentionally page-only.
        if (baseline.valid()) {
            prepared.m_store_receipt = baseline;
            prepared.m_baseline_identity = baseline.identity();
        }
        prepared.m_page_semantic_tree = archive->page_semantic_tree;
        prepared.m_page_semantic_identity =
            archive->page_semantic_tree->identity;
        prepared.m_predecessor_page_semantic_identity =
            predecessor_semantic_identity;
        prepared.m_base_commit_revision = base_commit_revision;
        prepared.m_working_update_serial = working_update_serial;
        prepared.m_changed_root_count = static_cast<uint32_t>(
            archive->canonical_replaced_roots.size());
        prepared.m_changed_root_manifest_hash = manifest_hash;
        prepared.m_authority_operation = authority_operation;
        prepared.m_page_evidence_complete = true;
        prepared.m_compatibility_identity_available = false;
        prepared.m_projection_cache = std::make_shared<ProjectionCache>();
        out = std::move(prepared);
        return GpuPaintTerminalPageCandidateStatus::Prepared;
    } catch (...) {
        return GpuPaintTerminalPageCandidateStatus::Rejected;
    }
}

bool GpuPaintCanonicalPageReceipt::prepare_terminal_working_candidate(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const SurfacePaintRevision& target_revision,
    uint32_t root_count,
    SurfacePaintState default_state,
    uint64_t base_commit_revision,
    uint64_t working_update_serial,
    const GpuPaintPageSemanticIdentityV2& predecessor_semantic_identity,
    GpuPaintCanonicalPageAuthorityOperation authority_operation,
    GpuPaintCanonicalPageReceipt& out,
    const std::atomic<bool>* cancel_requested) noexcept
{
    try {
        const auto cancelled = [&]() {
            return cancel_requested != nullptr &&
                cancel_requested->load(std::memory_order_relaxed);
        };
        if (!archive || !archive->canonical_source || root_count == 0u ||
            !page_semantic_tree_matches(
                archive->page_semantic_tree, root_count, default_state) ||
            archive->source_root_count != root_count ||
            working_update_serial == 0u ||
            !gpu_paint_canonical_page_authority_operation_enabled(
                authority_operation) ||
            target_revision.mesh_revision == 0u ||
            target_revision.domain_revision == 0u ||
            target_revision.stroke_id == 0u ||
            base_commit_revision == std::numeric_limits<uint64_t>::max() ||
            target_revision.commit_revision != base_commit_revision + 1u ||
            !surface_paint_hierarchy_state_is_valid(default_state) ||
            !predecessor_semantic_identity.valid() ||
            predecessor_semantic_identity.root_count != root_count ||
            predecessor_semantic_identity.default_state !=
                static_cast<uint32_t>(default_state))
            return false;

        const auto& baseline = archive->canonical_source->receipt();
        const bool implicit_default_origin =
            archive->canonical_source->matches_implicit_default(
                root_count, default_state,
                archive->canonical_source->page_semantic_identity());
        if ((!baseline.valid() && !implicit_default_origin) ||
            (baseline.valid() &&
             baseline.snapshot().default_state != default_state))
            return false;

        SurfacePaintHostVector<uint64_t,
            SurfacePaintHostMemoryKind::Archive> changed_bits(
                root_count / 64u + (root_count % 64u != 0u), 0u);
        size_t changed_scan = 0u;
        for (uint32_t index : archive->canonical_replaced_roots) {
            if ((changed_scan++ & 4095u) == 0u && cancelled()) return false;
            if (index >= archive->roots.size()) return false;
            const auto& root = archive->roots[index];
            if (root.facet >= root_count || !root.logical_digest.valid())
                return false;
            const uint64_t bit = uint64_t{1} << (root.facet & 63u);
            uint64_t& word = changed_bits[root.facet / 64u];
            if ((word & bit) != 0u) return false;
            word |= bit;
        }

        const auto is_changed = [&](uint32_t facet) {
            return (changed_bits[facet / 64u] &
                    (uint64_t{1} << (facet & 63u))) != 0u;
        };
        const SurfacePaintHierarchyNodes empty_baseline_nodes;
        const auto& baseline_nodes = baseline.valid() ?
            baseline.snapshot().nodes : empty_baseline_nodes;
        auto baseline_node = baseline_nodes.begin();
        SurfacePaintHostVector<FoldedArchiveNode> folded_scratch;
        uint64_t target_node_count = 0u;
        uint32_t manifested_root_count = 0u;

        // Identity prefixes contain the final node count. First count the
        // canonical merged stream without retaining it. Changed archive roots
        // are folded recursively; an implicit default root contributes zero
        // snapshot nodes exactly like SurfacePaintSparseHierarchy::snapshot().
        for (uint32_t facet = 0u; facet < root_count; ++facet) {
            if ((facet & 4095u) == 0u && cancelled()) return false;
            const auto root_begin = baseline_node;
            while (baseline_node != baseline_nodes.end() &&
                   baseline_node->key.facet_id == facet)
                ++baseline_node;
            if (!is_changed(facet)) {
                const uint64_t count = static_cast<uint64_t>(
                    std::distance(root_begin, baseline_node));
                if (count > std::numeric_limits<uint64_t>::max() -
                                target_node_count)
                    return false;
                target_node_count += count;
                continue;
            }

            const auto* root = archive->root(facet);
            GpuPaintCanonicalRootDigest folded_digest;
            uint32_t root_kind = 0u;
            uint32_t root_state = UINT32_MAX;
            if (root == nullptr || !folded_archive_root_digest(
                    *archive, *root, folded_scratch, folded_digest,
                    root_kind, root_state, cancel_requested))
                return false;
            ++manifested_root_count;
            const bool implicit_default = folded_scratch.size() == 1u &&
                root_kind == 1u &&
                root_state == static_cast<uint32_t>(default_state);
            const uint64_t count = implicit_default ? 0u :
                static_cast<uint64_t>(folded_scratch.size());
            if (count > std::numeric_limits<uint64_t>::max() -
                            target_node_count)
                return false;
            target_node_count += count;
        }
        if (baseline_node != baseline_nodes.end() ||
            manifested_root_count != archive->canonical_replaced_roots.size())
            return false;

        SurfacePaintSparseStructuralIdentityBuilder identity_builder;
        if (!identity_builder.begin(default_state, target_node_count))
            return false;
        GpuPaintCanonicalRootDigestTree target_digest_tree;
        if (!initialize_root_digest_tree(root_count, target_digest_tree))
            return false;

        uint64_t manifest_hash = 1469598103934665603ull;
        append_manifest_word(manifest_hash,
                             kGpuPaintCanonicalPageReceiptVersion);
        append_manifest_word(manifest_hash, working_update_serial);
        append_manifest_word(
            manifest_hash, archive->canonical_replaced_roots.size());

        baseline_node = baseline_nodes.begin();
        manifested_root_count = 0u;
        for (uint32_t facet = 0u; facet < root_count; ++facet) {
            if ((facet & 4095u) == 0u && cancelled()) return false;
            const auto root_begin = baseline_node;
            while (baseline_node != baseline_nodes.end() &&
                   baseline_node->key.facet_id == facet)
                ++baseline_node;

            auto root_digest = default_root_digest(facet, default_state);
            if (!is_changed(facet)) {
                if (root_begin != baseline_node) {
                    root_digest = gpu_paint_begin_canonical_root_digest();
                    for (auto node = root_begin; node != baseline_node; ++node) {
                        if (!identity_builder.append(*node)) return false;
                        gpu_paint_append_canonical_root_digest(
                            root_digest, node->key.facet_id, node->key.level,
                            node->key.child_path,
                            node->kind ==
                                    SurfacePaintHierarchyNodeKind::Mixed ?
                                gpu_paint_sparse_mixed_tag(node->subdivision) : 1u,
                            static_cast<uint32_t>(node->state));
                    }
                }
            } else {
                const auto* root = archive->root(facet);
                uint32_t root_kind = 0u;
                uint32_t root_state = UINT32_MAX;
                if (root == nullptr || !folded_archive_root_digest(
                        *archive, *root, folded_scratch, root_digest,
                        root_kind, root_state, cancel_requested))
                    return false;
                ++manifested_root_count;
                append_manifest_word(manifest_hash, root->facet);
                append_manifest_word(
                    manifest_hash, root->logical_digest.visible_hash);
                append_manifest_word(
                    manifest_hash, root->logical_digest.structure_hash);
                append_manifest_word(
                    manifest_hash, root->logical_digest.explicit_node_count);
                const bool implicit_default = folded_scratch.size() == 1u &&
                    root_kind == 1u &&
                    root_state == static_cast<uint32_t>(default_state);
                if (!implicit_default) {
                    for (const FoldedArchiveNode& folded : folded_scratch) {
                        SurfacePaintHierarchyNodeSnapshot node;
                        node.key.facet_id = facet;
                        node.key.level = folded.level;
                        node.key.child_path = folded.child_path;
                        node.subdivision = gpu_paint_sparse_subdivision(folded.kind);
                        node.kind = (folded.kind & 7u) == 3u ?
                            SurfacePaintHierarchyNodeKind::Mixed :
                            SurfacePaintHierarchyNodeKind::Uniform;
                        node.state = (folded.kind & 7u) == 3u ?
                            SurfacePaintState::Invalid :
                            static_cast<SurfacePaintState>(folded.state);
                        if (!identity_builder.append(node)) return false;
                    }
                }
            }
            if (!append_root_digest_tree_leaf(
                    target_digest_tree, facet, root_digest))
                return false;
        }

        SurfacePaintSparseStructuralIdentity target_identity;
        if (cancelled() || baseline_node != baseline_nodes.end() ||
            manifested_root_count != archive->canonical_replaced_roots.size() ||
            !identity_builder.finish(target_identity) ||
            !finalize_root_digest_tree(target_digest_tree) ||
            target_identity.visible_hash == 0u ||
            target_identity.structure_hash == 0u)
            return false;
        // A no-op does not advance the structural Store revision. Publishing a
        // speculative base+1 page value would create a phantom undo unit, so it
        // stays on the established Store finalization path.
        if (archive->page_semantic_tree->identity == predecessor_semantic_identity)
            return false;

        GpuPaintCanonicalPageReceipt prepared;
        prepared.m_version = kGpuPaintCanonicalPageReceiptVersion;
        prepared.m_provenance =
            GpuPaintCanonicalPageReceiptProvenance::
                TerminalWorkingCandidate;
        prepared.m_revision = target_revision;
        prepared.m_identity = target_identity;
        prepared.m_root_count = root_count;
        prepared.m_default_state = default_state;
        prepared.m_archive = archive;
        prepared.m_page_semantic_tree = archive->page_semantic_tree;
        prepared.m_page_semantic_identity =
            archive->page_semantic_tree->identity;
        prepared.m_predecessor_page_semantic_identity =
            predecessor_semantic_identity;
        // A candidate retains an available immutable Store baseline. A
        // page-only implicit-default lineage deliberately leaves it empty; in
        // either case this field must never be exposed as a target projection.
        if (baseline.valid()) {
            prepared.m_store_receipt = baseline;
            prepared.m_baseline_identity = baseline.identity();
        }
        prepared.m_base_commit_revision = base_commit_revision;
        prepared.m_working_update_serial = working_update_serial;
        prepared.m_changed_root_count = manifested_root_count;
        prepared.m_changed_root_manifest_hash = manifest_hash;
        prepared.m_root_digest_tree = std::move(target_digest_tree);
        prepared.m_authority_operation = authority_operation;
        prepared.m_page_evidence_complete = true;
        prepared.m_compatibility_identity_available = true;
        prepared.m_projection_cache = std::make_shared<ProjectionCache>();
        out = std::move(prepared);
        return true;
    } catch (...) {
        return false;
    }
}

bool GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(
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
    const std::atomic<bool>* cancel_requested) noexcept
{
    try {
        const auto cancelled = [&]() {
            return cancel_requested != nullptr &&
                cancel_requested->load(std::memory_order_relaxed);
        };
        if (!archive || !archive->canonical_source ||
            !page_semantic_tree_matches(
                archive->page_semantic_tree, root_count, default_state) ||
            !target_store_receipt.valid() || root_count == 0u ||
            archive->source_root_count != root_count ||
            working_update_serial == 0u ||
            target_revision.mesh_revision == 0u ||
            target_revision.domain_revision == 0u ||
            target_revision.stroke_id == 0u ||
            base_commit_revision == std::numeric_limits<uint64_t>::max() ||
            target_revision.commit_revision != base_commit_revision + 1u ||
            target_store_receipt.identity() != target_identity ||
            target_store_receipt.snapshot().default_state != default_state ||
            !surface_paint_hierarchy_state_is_valid(default_state) ||
            target_identity.identity_version !=
                kSurfacePaintSparseStructuralHashVersion ||
            target_identity.visible_hash == 0u ||
            target_identity.structure_hash == 0u)
            return false;

        const auto& baseline = archive->canonical_source->receipt();
        if (archive->canonical_source->default_state() != default_state ||
            (baseline.valid() &&
             baseline.snapshot().default_state != default_state))
            return false;

        if (cancelled()) return false;

        // Dense height bands may replace nearly every facet. A facet bitset is
        // bounded to root_count / 8 bytes (about 1 MiB for 8.4M facets), avoids
        // the old 8-byte-per-root sort scratch, and lets the complete proof run
        // as one cache-friendly facet-order merge.
        SurfacePaintHostVector<uint64_t,
            SurfacePaintHostMemoryKind::Archive> changed_bits(
                root_count / 64u + (root_count % 64u != 0u), 0u);
        size_t changed_scan = 0u;
        for (uint32_t index : archive->canonical_replaced_roots) {
            if ((changed_scan++ & 4095u) == 0u && cancelled()) return false;
            if (index >= archive->roots.size()) return false;
            const auto& root = archive->roots[index];
            if (root.facet >= root_count || !root.logical_digest.valid())
                return false;
            const uint64_t bit = uint64_t{1} << (root.facet & 63u);
            uint64_t& word = changed_bits[root.facet / 64u];
            if ((word & bit) != 0u) return false;
            word |= bit;
        }

        uint64_t manifest_hash = 1469598103934665603ull;
        append_manifest_word(manifest_hash,
            kGpuPaintCanonicalPageReceiptVersion);
        append_manifest_word(manifest_hash, working_update_serial);
        append_manifest_word(
            manifest_hash, archive->canonical_replaced_roots.size());

        const SurfacePaintHierarchyNodes empty_baseline_nodes;
        const auto& baseline_nodes = baseline.valid() ?
            baseline.snapshot().nodes : empty_baseline_nodes;
        const auto& target_nodes = target_store_receipt.snapshot().nodes;
        auto baseline_node = baseline_nodes.begin();
        auto target_node = target_nodes.begin();
        uint32_t manifested_root_count = 0u;
        uint64_t node_scan = 0u;
        bool scan_cancelled = false;
        bool matches = true;
        bool canonical_matches = true;
        uint32_t first_mismatch = UINT32_MAX;
        uint32_t first_canonical_mismatch = UINT32_MAX;
        uint32_t raw_mismatch_root_count = 0u;
        uint32_t canonical_mismatch_root_count = 0u;
        GpuPaintCanonicalRootMismatchEvidence first_mismatch_evidence;
        // This scratch exists only in the detached Stage-1 validator. Raw
        // matches need no extra work; raw mismatches are recursively folded
        // with the same rule as SurfacePaintSparseHierarchy::canonicalize().
        // No digest or traversal is added to drag/checkpoint preparation.
        SurfacePaintHostVector<FoldedArchiveNode> folded_archive_scratch;
        GpuPaintCanonicalRootDigestTree target_digest_tree;
        if (!initialize_root_digest_tree(root_count, target_digest_tree))
            return false;
        const auto consume_root = [&](auto& node, const auto& end,
                                      uint32_t facet) {
            auto digest = gpu_paint_begin_canonical_root_digest();
            do {
                if ((node_scan++ & 4095u) == 0u && cancelled()) {
                    scan_cancelled = true;
                    break;
                }
                gpu_paint_append_canonical_root_digest(
                    digest, node->key.facet_id, node->key.level,
                    node->key.child_path,
                    node->kind == SurfacePaintHierarchyNodeKind::Mixed ?
                        gpu_paint_sparse_mixed_tag(node->subdivision) : 1u,
                    static_cast<uint32_t>(node->state));
                ++node;
            } while (node != end && node->key.facet_id == facet);
            return digest;
        };
        // Merge both complete canonical snapshots with the archive manifest.
        // Roots outside the manifest must remain bit-exactly equal to baseline;
        // roots inside it must match the independently produced terminal page
        // digest. This is the Stage-1 complete changed-root proof.
        for (uint32_t facet = 0u; facet < root_count; ++facet) {
            if ((facet & 4095u) == 0u && cancelled()) return false;
            auto baseline_root = default_root_digest(facet, default_state);
            auto target_root = default_root_digest(facet, default_state);
            uint32_t baseline_root_kind = 1u;
            uint32_t baseline_root_state = static_cast<uint32_t>(default_state);
            uint32_t target_root_kind = 1u;
            uint32_t target_root_state = static_cast<uint32_t>(default_state);
            if (baseline_node != baseline_nodes.end() &&
                baseline_node->key.facet_id == facet) {
                baseline_root_kind =
                    baseline_node->kind == SurfacePaintHierarchyNodeKind::Mixed ?
                        gpu_paint_sparse_mixed_tag(baseline_node->subdivision) : 1u;
                baseline_root_state =
                    static_cast<uint32_t>(baseline_node->state);
                baseline_root = consume_root(
                    baseline_node, baseline_nodes.end(), facet);
                if (scan_cancelled) return false;
            }
            if (target_node != target_nodes.end() &&
                target_node->key.facet_id == facet) {
                target_root_kind =
                    target_node->kind == SurfacePaintHierarchyNodeKind::Mixed ?
                        gpu_paint_sparse_mixed_tag(target_node->subdivision) : 1u;
                target_root_state = static_cast<uint32_t>(target_node->state);
                target_root = consume_root(
                    target_node, target_nodes.end(), facet);
                if (scan_cancelled) return false;
            }
            if (!append_root_digest_tree_leaf(
                    target_digest_tree, facet, target_root))
                return false;

            const bool manifest_root =
                (changed_bits[facet / 64u] &
                 (uint64_t{1} << (facet & 63u))) != 0u;
            if (manifest_root) {
                const auto* root = archive->root(facet);
                if (root == nullptr || !root->logical_digest.valid())
                    return false;
                ++manifested_root_count;
                append_manifest_word(manifest_hash, root->facet);
                append_manifest_word(
                    manifest_hash, root->logical_digest.visible_hash);
                append_manifest_word(
                    manifest_hash, root->logical_digest.structure_hash);
                append_manifest_word(
                    manifest_hash,
                    root->logical_digest.explicit_node_count);
                if (root->logical_digest != target_root) {
                    matches = false;
                    ++raw_mismatch_root_count;
                    GpuPaintCanonicalRootDigest folded_digest;
                    uint32_t folded_root_kind = 0u;
                    uint32_t folded_root_state = UINT32_MAX;
                    if (!folded_archive_root_digest(
                            *archive, *root, folded_archive_scratch,
                            folded_digest, folded_root_kind,
                            folded_root_state, cancel_requested))
                        return false;
                    const bool folded_matches_store =
                        folded_digest == target_root;
                    if (!folded_matches_store) {
                        canonical_matches = false;
                        ++canonical_mismatch_root_count;
                        if (first_canonical_mismatch == UINT32_MAX)
                            first_canonical_mismatch = facet;
                    }
                    if (first_mismatch == UINT32_MAX) {
                        first_mismatch = facet;
                        first_mismatch_evidence.available = true;
                        first_mismatch_evidence.changed_manifest_root = true;
                        first_mismatch_evidence.archive_root_kind =
                            gpu_paint_sparse_logical_tag(root->node[1]);
                        first_mismatch_evidence.archive_final_state =
                            root->node[0];
                        first_mismatch_evidence.store_root_kind =
                            target_root_kind;
                        first_mismatch_evidence.store_final_state =
                            target_root_state;
                        first_mismatch_evidence.archive_digest =
                            root->logical_digest;
                        first_mismatch_evidence.store_digest = target_root;
                        first_mismatch_evidence.
                            archive_folded_digest_available = true;
                        first_mismatch_evidence.
                            archive_folded_matches_store =
                                folded_matches_store;
                        first_mismatch_evidence.archive_folded_root_kind =
                            folded_root_kind;
                        first_mismatch_evidence.archive_folded_final_state =
                            folded_root_state;
                        first_mismatch_evidence.archive_folded_digest =
                            folded_digest;
                    }
                }
            } else if (baseline_root != target_root) {
                matches = false;
                canonical_matches = false;
                ++raw_mismatch_root_count;
                ++canonical_mismatch_root_count;
                if (first_canonical_mismatch == UINT32_MAX)
                    first_canonical_mismatch = facet;
                if (first_mismatch == UINT32_MAX) {
                    first_mismatch = facet;
                    first_mismatch_evidence.available = true;
                    first_mismatch_evidence.changed_manifest_root = false;
                    first_mismatch_evidence.archive_root_kind =
                        baseline_root_kind;
                    first_mismatch_evidence.archive_final_state =
                        baseline_root_state;
                    first_mismatch_evidence.store_root_kind =
                        target_root_kind;
                    first_mismatch_evidence.store_final_state =
                        target_root_state;
                    first_mismatch_evidence.archive_digest = baseline_root;
                    first_mismatch_evidence.store_digest = target_root;
                    first_mismatch_evidence.
                        archive_folded_digest_available = true;
                    first_mismatch_evidence.
                        archive_folded_matches_store = false;
                    first_mismatch_evidence.archive_folded_root_kind =
                        baseline_root_kind;
                    first_mismatch_evidence.archive_folded_final_state =
                        baseline_root_state;
                    first_mismatch_evidence.archive_folded_digest =
                        baseline_root;
                }
            }
        }
        if (!finalize_root_digest_tree(target_digest_tree) || cancelled() ||
            baseline_node != baseline_nodes.end() ||
            target_node != target_nodes.end() ||
            manifested_root_count != archive->canonical_replaced_roots.size())
            return false;

        GpuPaintCanonicalPageReceipt prepared;
        prepared.m_version = kGpuPaintCanonicalPageReceiptVersion;
        prepared.m_provenance =
            GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingShadow;
        prepared.m_revision = target_revision;
        prepared.m_identity = target_identity;
        prepared.m_root_count = root_count;
        prepared.m_default_state = default_state;
        prepared.m_archive = archive;
        prepared.m_page_semantic_tree = archive->page_semantic_tree;
        prepared.m_page_semantic_identity =
            archive->page_semantic_tree->identity;
        prepared.m_store_receipt = target_store_receipt;
        if (baseline.valid())
            prepared.m_baseline_identity = baseline.identity();
        prepared.m_base_commit_revision = base_commit_revision;
        prepared.m_working_update_serial = working_update_serial;
        prepared.m_changed_root_count = manifested_root_count;
        prepared.m_changed_root_manifest_hash = manifest_hash;
        prepared.m_first_mismatch_facet = first_mismatch;
        prepared.m_raw_mismatch_root_count = raw_mismatch_root_count;
        prepared.m_canonical_mismatch_root_count =
            canonical_mismatch_root_count;
        prepared.m_first_canonical_mismatch_facet =
            first_canonical_mismatch;
        prepared.m_first_mismatch_evidence = first_mismatch_evidence;
        prepared.m_root_digest_tree = std::move(target_digest_tree);
        prepared.m_authority_operation = authority_operation;
        prepared.m_shadow_evidence_complete = true;
        prepared.m_shadow_matches_store = matches;
        prepared.m_canonical_shadow_matches_store = canonical_matches;
        prepared.m_page_evidence_complete = true;
        prepared.m_compatibility_identity_available = true;
        prepared.m_projection_cache = std::make_shared<ProjectionCache>();
        out = std::move(prepared);
        return true;
    } catch (...) {
        return false;
    }
}

GpuPaintTerminalPageCandidateStatus GpuPaintCanonicalPageReceipt::prepare_clear_all(
    const SurfacePaintRevision& target_revision,
    const GpuPaintPageSemanticIdentityV2& predecessor,
    GpuPaintCanonicalPageReceipt& out) noexcept
{
    try {
        if (!predecessor.valid() || target_revision.mesh_revision == 0u ||
            target_revision.domain_revision == 0u || target_revision.stroke_id == 0u ||
            target_revision.commit_revision == 0u)
            return GpuPaintTerminalPageCandidateStatus::Rejected;
        const auto archive = CanonicalPageSource::create_default(
            predecessor.root_count, SurfacePaintState::Unpainted, 1u);
        if (!archive) return GpuPaintTerminalPageCandidateStatus::Rejected;
        if (archive->page_semantic_tree->identity == predecessor)
            return GpuPaintTerminalPageCandidateStatus::NoChange;
        GpuPaintCanonicalPageReceipt prepared;
        prepared.m_version = kGpuPaintCanonicalPageReceiptVersion;
        prepared.m_provenance = GpuPaintCanonicalPageReceiptProvenance::UniformReset;
        prepared.m_revision = target_revision;
        prepared.m_root_count = predecessor.root_count;
        prepared.m_default_state = SurfacePaintState::Unpainted;
        prepared.m_archive = archive;
        prepared.m_page_semantic_tree = archive->page_semantic_tree;
        prepared.m_page_semantic_identity = archive->page_semantic_tree->identity;
        prepared.m_predecessor_page_semantic_identity = predecessor;
        prepared.m_base_commit_revision = target_revision.commit_revision - 1u;
        prepared.m_authority_operation = GpuPaintCanonicalPageAuthorityOperation::ClearAll;
        prepared.m_page_evidence_complete = true;
        if (!prepared.valid()) return GpuPaintTerminalPageCandidateStatus::Rejected;
        prepared.m_projection_cache = std::make_shared<ProjectionCache>();
        out = std::move(prepared);
        return GpuPaintTerminalPageCandidateStatus::Prepared;
    } catch (...) { return GpuPaintTerminalPageCandidateStatus::Rejected; }
}

bool GpuPaintCanonicalPageReceipt::prewarm_root_fragments(size_t cursor, size_t root_limit,
    const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
    GpuPaintPageMaterializationReport* out_report, const SurfacePaintBackgroundWorkControl* work,
    const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer,
    const GpuPaintRootFragmentPrewarmOptions& options) const noexcept
{
    return prewarm_root_fragment_slice(cursor, root_limit, cancel_requested, max_root_scratch_nodes,
        out_report, work, consumer, options, nullptr, 0u);
}

bool GpuPaintCanonicalPageReceipt::prewarm_root_fragment_slice(size_t cursor, size_t root_limit,
    const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
    GpuPaintPageMaterializationReport* out_report, const SurfacePaintBackgroundWorkControl* work,
    const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer,
    const GpuPaintRootFragmentPrewarmOptions& options,
    FragmentWorkspace* workspace, uint64_t slice_time_us) const noexcept
{
    using F = GpuPaintPageMaterializationFailure;
    GpuPaintPageMaterializationReport report;
    report.stage = "root_fragments";
    // Even cancellation before the first wait preserves the caller's already
    // completed logical position; no slice may reset persistent progress.
    report.root_fragment_cursor = cursor;
    report.root_fragment_resident_total = options.resident_facet_count;
    report.root_fragment_resident_cursor = workspace ? workspace->resident_cursor : 0u;
    report.root_fragment_resident_metadata_cursor = workspace ? workspace->resident_metadata_cursor : 0u;
    const auto start = std::chrono::steady_clock::now();
    const auto rejection_start = surface_paint_host_memory_thread_rejections();
    struct PublishReport {
        GpuPaintPageMaterializationReport& report;
        GpuPaintPageMaterializationReport* output;
        uint64_t rejection_start;
        std::chrono::steady_clock::time_point start;
        ~PublishReport() {
            report.host_rejections = surface_paint_host_memory_thread_rejections() - rejection_start;
            if (report.failure != F::None && report.detail == F::None) report.detail = report.failure;
            report.root_projection_us = static_cast<uint64_t>(std::chrono::duration_cast<
                std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
            if (output) *output = report;
        }
    } publish{report, out_report, rejection_start, start};
    const auto cancelled = [&] { return cancel_requested && cancel_requested->load(std::memory_order_relaxed); };
    try {
        if ((work && !work->wait(cancel_requested)) || cancelled())
            return reject_page_materialization(&report, F::Cancelled);
        if (!valid() || !m_archive || !m_archive->canonical_source || !max_root_scratch_nodes)
            return reject_page_materialization(&report, F::InvalidReceipt);
        if (options.resident_facet_count > 4096u ||
            (options.resident_facet_count && !options.resident_facets)) {
            report.stage = "root_fragment_resident_hints";
            return reject_page_materialization(&report, F::InvalidReceipt);
        }
        const auto cache = options.retain_folded_projection ? m_archive->canonical_source->root_projection_cache() : nullptr;
        CaptureRootCacheStats cache_stats{cache, report};
        if (options.retain_folded_projection && !cache) return reject_page_materialization(&report, F::HostMemory);
        const auto& checkpoint = m_archive->checkpoint_changed_root_indices;
        const auto& canonical = m_archive->canonical_replaced_roots;
        const size_t scheduled = checkpoint.size() + canonical.size();
        const size_t total = scheduled ? scheduled : m_archive->roots.size();
        report.root_fragment_total = total;
        report.root_fragment_cursor = std::min(cursor, total);
        report.root_fragment_checkpoint_total = checkpoint.size();
        report.root_fragment_canonical_total = canonical.size();
        const size_t checkpoint_start = checkpoint.empty() ? 0u : options.checkpoint_start_index % checkpoint.size();
        const size_t canonical_start = canonical.empty() ? 0u : options.canonical_start_index % canonical.size();
        // Rotate each immutable sorted manifest without constructing a merged
        // queue. These hints change work order only, never exact cache proof.
        const auto rotated = [](size_t start, size_t offset, size_t count) {
            return offset < count - start ? start + offset : offset - (count - start);
        };
        const size_t checkpoint_done = std::min(size_t(report.root_fragment_cursor), checkpoint.size());
        const size_t canonical_done = scheduled ? size_t(report.root_fragment_cursor) - checkpoint_done : 0u;
        report.root_fragment_checkpoint_next_index = checkpoint.empty() ? 0u :
            rotated(checkpoint_start, checkpoint_done % checkpoint.size(), checkpoint.size());
        report.root_fragment_canonical_next_index = canonical.empty() ? 0u :
            rotated(canonical_start, canonical_done % canonical.size(), canonical.size());
        std::optional<FragmentWorkspace> local_workspace;
        if (!workspace) {
            local_workspace.emplace(*m_archive, GpuPaintArchiveReadCursor::cached_blocks);
            workspace = &*local_workspace;
        }
        auto& scratch = workspace->scratch;
        auto& reader = workspace->reader;
        if (!workspace->resident_hints_validated) {
            report.stage = "root_fragment_resident_hints";
            for (size_t index = 0u; index < options.resident_facet_count; ++index) {
                if ((index & 255u) == 0u &&
                    ((work && !work->wait(cancel_requested)) || cancelled()))
                    return reject_page_materialization(&report, F::Cancelled);
                if (options.resident_facets[index] >= m_root_count ||
                    (index && options.resident_facets[index - 1u] >= options.resident_facets[index]))
                    return reject_page_materialization(&report, F::InvalidReceipt);
            }
            workspace->resident_hints_validated = true;
        }
        struct ReaderReport {
            GpuPaintArchiveReadCursor& reader;
            GpuPaintPageMaterializationReport& report;
            GpuPaintArchiveReadCursor::Stats before;
            ~ReaderReport() {
                const auto& stats = reader.stats();
                report.private_reader_used = true;
                report.reader_cache_limit_bytes = reader.cache_limit_bytes();
                report.reader_cache_peak_bytes = stats.cache_peak_bytes;
                report.reader_cache_selected_blocks = reader.cache_blocks();
                report.reader_cache_allocated_blocks = stats.cache_allocated_blocks;
                report.reader_materialized_pages = stats.materialized_pages - before.materialized_pages;
                report.reader_encoded_blocks = stats.encoded_blocks - before.encoded_blocks;
                report.reader_encode_us = stats.encode_us - before.encode_us;
                report.reader_cold_blocks = stats.cold_blocks - before.cold_blocks;
                report.reader_cold_read_bytes = stats.cold_read_bytes - before.cold_read_bytes;
                report.reader_cold_read_us = stats.cold_read_us - before.cold_read_us;
                report.reader_cold_cached_pages = stats.cold_cached_pages - before.cold_cached_pages;
                report.reader_cold_unique_blocks = stats.cold_unique_blocks - before.cold_unique_blocks;
                report.reader_cold_reload_blocks = stats.cold_reload_blocks - before.cold_reload_blocks;
                report.reader_cold_unique_read_bytes = stats.cold_unique_read_bytes - before.cold_unique_read_bytes;
                report.reader_cold_reload_read_bytes = stats.cold_reload_read_bytes - before.cold_reload_read_bytes;
                report.reader_cold_read_diagnostic_bytes = stats.cold_read_diagnostic_bytes;
                report.reader_cold_read_diagnostics_complete = stats.cold_read_diagnostics_complete;
                report.reader_cache_admission_fallbacks = stats.cache_admission_fallbacks - before.cache_admission_fallbacks;
                report.reader_cache_misses = stats.cache_misses - before.cache_misses;
                report.reader_cache_evictions = stats.cache_evictions - before.cache_evictions;
                report.reader_failed_blocks = stats.failed_blocks - before.failed_blocks;
                report.reader_memory_denied_blocks = stats.memory_denied_blocks - before.memory_denied_blocks;
                report.reader_allocation_failed_blocks = stats.allocation_failed_blocks - before.allocation_failed_blocks;
            }
        } reader_report{reader, report, reader.stats()};
        const size_t metadata_limit = options.max_metadata_visits ? options.max_metadata_visits : root_limit;
        size_t attempted = 0u;
        const auto skip_failure = [&](F failure) {
            ++report.root_fragment_skipped;
            report.root_fragment_last_skipped_failure = failure;
            report.root_fragment_last_skipped_facet = report.facet;
            report.root_fragment_last_skipped_page = report.page;
            if (failure == F::RootScratchLimit) ++report.root_fragment_root_scratch_skipped;
            else if (failure == F::HostMemory) ++report.root_fragment_host_memory_skipped;
            else if (failure == F::Allocation) ++report.root_fragment_allocation_skipped;
            report.failure = report.detail = F::None;
            // Release an incomplete/oversized fragment, rather than making
            // its retained capacity deny every following optional root.
            SurfacePaintHostVector<FoldedArchiveNode>().swap(scratch);
        };
        const auto deliver_current_root = [&](uint32_t facet, uint32_t kind, uint32_t state,
                                               bool resident_phase, bool& refreshed) {
            refreshed = false;
            report.root_fragment_current_kind = kind;
            report.root_fragment_current_state = state;
            report.root_fragment_current_node_count = kind == 1u ? 1u : scratch.size();
            report.root_fragment_current_resident_phase = resident_phase;
            const bool default_uniform = kind == 1u && state == static_cast<uint32_t>(m_default_state);
            // The legacy callback has no facet for an omitted default root.
            // Keep its old contract; the new callback carries that scalar ID.
            if (!options.current_root_consumer && (!consumer || default_uniform)) {
                refreshed = !consumer;
                return true;
            }
            report.stage = resident_phase ? "resident_root_fragment_snapshot" : "root_fragment_snapshot";
            try {
                SurfacePaintHierarchySnapshot fragment;
                fragment.snapshot_version = kSurfacePaintHierarchySnapshotVersion;
                fragment.default_state = m_default_state;
                if (!default_uniform) {
                    fragment.nodes.reserve(kind == 1u ? 1u : scratch.size());
                    if (kind == 1u) {
                        SurfacePaintHierarchyNodeSnapshot node;
                        node.key = surface_paint_root_cell_key(facet);
                        node.kind = SurfacePaintHierarchyNodeKind::Uniform;
                        node.state = static_cast<SurfacePaintState>(state);
                        fragment.nodes.push_back(node);
                    } else {
                        size_t appended = 0u;
                        for (const auto& folded : scratch) {
                            if ((appended++ & 4095u) == 0u &&
                                ((work && !work->wait(cancel_requested)) || cancelled()))
                                return reject_page_materialization(&report, F::Cancelled);
                            SurfacePaintHierarchyNodeSnapshot node;
                            node.key = surface_paint_root_cell_key(facet);
                            node.key.level = folded.level; node.key.child_path = folded.child_path;
                            node.subdivision = gpu_paint_sparse_subdivision(folded.kind);
                            node.kind = (folded.kind & 7u) == 3u ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform;
                            node.state = static_cast<SurfacePaintState>(folded.state);
                            fragment.nodes.push_back(node);
                        }
                    }
                }
                if (!surface_paint_hierarchy_snapshot_is_valid(fragment))
                    return reject_page_materialization(&report, F::InvalidSnapshot);
                if ((work && !work->wait(cancel_requested)) || cancelled())
                    return reject_page_materialization(&report, F::Cancelled);
                report.stage = resident_phase ? "resident_root_fragment_consumer" : "root_fragment_consumer";
                ++report.root_fragment_consumer_calls;
                if (resident_phase) ++report.root_fragment_resident_consumer_calls;
                // A separate optimization refusal does not invalidate the
                // proved current root, but it must not suppress a later retry.
                try {
                    refreshed = options.current_root_consumer ?
                        options.current_root_consumer(fragment, facet, resident_phase) : consumer(fragment);
                    if (refreshed) {
                        ++report.root_fragment_consumer_succeeded;
                        if (resident_phase) ++report.root_fragment_resident_consumer_succeeded;
                    } else {
                        ++report.root_fragment_consumer_skipped;
                        ++report.root_fragment_skipped;
                    }
                } catch (const SurfacePaintHostMemoryExceeded&) { skip_failure(F::HostMemory); }
                  catch (const SurfacePaintHostMemoryScopeExceeded&) { skip_failure(F::HostMemory); }
                  catch (const std::bad_alloc&) { skip_failure(F::Allocation); }
                  catch (...) {
                      ++report.root_fragment_consumer_skipped;
                      ++report.root_fragment_skipped;
                  }
            } catch (const SurfacePaintHostMemoryExceeded&) { skip_failure(F::HostMemory); }
              catch (const SurfacePaintHostMemoryScopeExceeded&) { skip_failure(F::HostMemory); }
              catch (const std::bad_alloc&) { skip_failure(F::Allocation); }
            return true;
        };
        while ((workspace->resident_metadata_cursor < options.resident_facet_count ||
                workspace->resident_cursor < options.resident_facet_count || report.root_fragment_cursor < total) &&
               report.root_fragment_visited + report.root_fragment_resident_metadata_visited +
                   report.root_fragment_resident_visited < metadata_limit && attempted < root_limit) {
            // Resident refresh precedes both rotated manifests, on this same
            // reader/scratch. Its progress never changes a manifest offset.
            if (slice_time_us && (report.root_fragment_visited || report.root_fragment_resident_metadata_visited ||
                                 report.root_fragment_resident_visited) &&
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count()) >= slice_time_us) break;
            if ((work && !work->wait(cancel_requested)) || cancelled())
                return reject_page_materialization(&report, F::Cancelled);
            const bool resident_metadata_phase = workspace->resident_metadata_cursor < options.resident_facet_count;
            const bool resident_phase = resident_metadata_phase || workspace->resident_cursor < options.resident_facet_count;
            const size_t resident_position = resident_metadata_phase ? workspace->resident_metadata_cursor : workspace->resident_cursor;
            const size_t position = size_t(report.root_fragment_cursor);
            const bool in_checkpoint = !resident_phase && scheduled && position < checkpoint.size();
            size_t manifest_position = 0u;
            const GpuPaintArchiveRoot* root_pointer = nullptr;
            GpuPaintArchiveRoot implicit_default;
            size_t index = 0u;
            if (resident_phase) {
                const uint32_t facet = options.resident_facets[resident_position];
                root_pointer = m_archive->root(facet);
                if (!root_pointer) {
                    // Receipt validity and the checked mesh facet range prove
                    // the same implicit default used by materialize_store.
                    implicit_default.facet = facet;
                    implicit_default.node = {{static_cast<uint32_t>(m_default_state), 1u, UINT32_MAX, 0u}};
                    implicit_default.logical_digest = default_root_digest(facet, m_default_state);
                    root_pointer = &implicit_default;
                }
            } else {
                manifest_position = in_checkpoint ? rotated(checkpoint_start, position, checkpoint.size()) :
                    scheduled ? rotated(canonical_start, position - checkpoint.size(), canonical.size()) : position;
                index = !scheduled ? position : in_checkpoint ? checkpoint[manifest_position] : canonical[manifest_position];
                if (index >= m_archive->roots.size()) return reject_page_materialization(&report, F::InvalidReceipt);
                root_pointer = &m_archive->roots[index];
            }
            const auto& root = *root_pointer;
            if (root.facet >= m_root_count) return reject_page_materialization(&report, F::InvalidReceipt);
            report.facet = root.facet;
            report.page = UINT32_MAX;
            report.root_fragment_current_kind = 0u;
            report.root_fragment_current_state = UINT32_MAX;
            report.root_fragment_current_node_count = 0u;
            report.root_fragment_current_resident_phase = resident_phase;
            report.stage = resident_phase ? "resident_root_fragment_metadata" : "root_fragment_metadata";
            const auto advance = [&] {
                if (resident_metadata_phase) {
                    ++report.root_fragment_resident_metadata_visited;
                    if ((root.node[1] & 7u) == 1u) ++report.root_fragment_resident_metadata_uniform;
                    else ++report.root_fragment_resident_metadata_mixed;
                    ++workspace->resident_metadata_cursor;
                    report.root_fragment_resident_metadata_cursor = workspace->resident_metadata_cursor;
                } else if (resident_phase) {
                    ++report.root_fragment_resident_visited;
                    ++workspace->resident_cursor;
                    report.root_fragment_resident_cursor = workspace->resident_cursor;
                } else {
                    ++report.root_fragment_visited;
                    ++report.root_fragment_cursor;
                    if (in_checkpoint) {
                        ++report.root_fragment_checkpoint_visited;
                        report.root_fragment_checkpoint_next_index = (manifest_position + 1u) % checkpoint.size();
                    } else if (scheduled) {
                        ++report.root_fragment_canonical_visited;
                        report.root_fragment_canonical_next_index = (manifest_position + 1u) % canonical.size();
                    }
                }
            };
            const auto remember_refresh = [&](bool refreshed) {
                if (resident_phase && refreshed)
                    workspace->resident_refreshed[resident_position / 64u] |= uint64_t{1u} << (resident_position & 63u);
            };
            if (resident_phase && !resident_metadata_phase &&
                (workspace->resident_refreshed[resident_position / 64u] & (uint64_t{1u} << (resident_position & 63u)))) {
                // Exact Uniform refresh already completed during the sweep.
                // Consume its second-pass position without repeating a callback.
                advance();
                continue;
            }
            bool resident_duplicate = false;
            if (!resident_phase && options.resident_facet_count) {
                const auto end = options.resident_facets + options.resident_facet_count;
                const auto found = std::lower_bound(options.resident_facets, end, root.facet);
                if (found != end && *found == root.facet) {
                    const size_t offset = size_t(found - options.resident_facets);
                    resident_duplicate = (workspace->resident_refreshed[offset / 64u] & (uint64_t{1u} << (offset & 63u))) != 0u;
                }
            }
            // Failed/budget-skipped resident refreshes are not duplicates. The
            // later manifests remain free to retry their exact current input.
            if (resident_duplicate || (options.skip_checkpoint_duplicates && scheduled && !in_checkpoint && !resident_phase &&
                std::binary_search(checkpoint.begin(), checkpoint.end(), uint32_t(index)))) {
                ++report.root_fragment_duplicate_skipped;
                ++report.root_fragment_skipped;
                advance();
                continue;
            }
            if ((resident_phase || options.skip_uniform_roots) && (root.node[1] & 7u) == 1u) {
                if (!surface_paint_hierarchy_state_code_is_valid(root.node[0]) ||
                    root.node[2] != UINT32_MAX || root.node[3] != 0u)
                    return reject_page_materialization(&report, F::InvalidNode);
                if (default_root_digest(root.facet, static_cast<SurfacePaintState>(root.node[0])) != root.logical_digest)
                    return reject_page_materialization(&report, F::RootDigest);
                if (resident_phase) {
                    ++attempted; // Bound metadata-consumer work as well as folds.
                    scratch.clear();
                    bool refreshed = false;
                    if (!deliver_current_root(root.facet, 1u, root.node[0], true, refreshed)) return false;
                    remember_refresh(refreshed);
                } else {
                    ++report.root_fragment_uniform_skipped;
                    ++report.root_fragment_skipped;
                }
                advance();
                continue;
            }
            if (resident_phase && (root.node[1] & 7u) == 3u) {
                if (root.node[0] != static_cast<uint32_t>(SurfacePaintState::Invalid) ||
                    root.node[2] == UINT32_MAX || !root.node[3])
                    return reject_page_materialization(&report, F::InvalidNode);
                if (!root.logical_digest.valid() || !root.logical_digest.explicit_node_count)
                    return reject_page_materialization(&report, F::RootDigest);
                // A sealed canonical count can disprove an old resident count
                // without guessing the folded kind/state or decoding any Page.
                report.root_fragment_current_node_count = root.logical_digest.explicit_node_count;
                if (resident_metadata_phase && options.current_root_metadata_consumer) {
                    report.stage = "resident_root_fragment_metadata_consumer";
                    if ((work && !work->wait(cancel_requested)) || cancelled())
                        return reject_page_materialization(&report, F::Cancelled);
                    ++report.root_fragment_resident_metadata_calls;
                    try {
                        if (options.current_root_metadata_consumer(root.facet, root.logical_digest.explicit_node_count))
                            ++report.root_fragment_resident_metadata_succeeded;
                    } catch (const SurfacePaintHostMemoryExceeded&) { skip_failure(F::HostMemory); }
                      catch (const SurfacePaintHostMemoryScopeExceeded&) { skip_failure(F::HostMemory); }
                      catch (const std::bad_alloc&) { skip_failure(F::Allocation); }
                      catch (...) {} // Diagnostic optimization cannot grant Page authority.
                }
            }
            if (resident_metadata_phase) {
                if ((root.node[1] & 7u) != 3u ||
                    root.node[0] != static_cast<uint32_t>(SurfacePaintState::Invalid) ||
                    root.node[2] == UINT32_MAX || !root.node[3])
                    return reject_page_materialization(&report, F::InvalidNode);
                ++attempted;
                advance();
                continue;
            }
            ++attempted;
            ++report.root_fragment_attempted;
            // Metadata-only chunks do not allocate telemetry or CPU nodes.
            if ((root.node[1] & 7u) == 3u) reader.enable_cold_read_diagnostics();
            const auto memory_denied_before = reader.stats().memory_denied_blocks;
            const auto allocation_failed_before = reader.stats().allocation_failed_blocks;
            bool projected = false;
            GpuPaintCanonicalRootDigest digest;
            uint32_t kind = 0u, state = UINT32_MAX;
            report.stage = resident_phase ? "resident_root_fragment_projection" : "root_fragment_projection";
            try {
                projected = project_root_with_cache(*m_archive, root, scratch, digest, kind, state,
                    cache, cancel_requested, max_root_scratch_nodes, report, &reader, work, in_checkpoint || resident_phase,
                    options.retain_folded_projection);
            } catch (const SurfacePaintHostMemoryExceeded&) { report.failure = F::HostMemory; }
              catch (const SurfacePaintHostMemoryScopeExceeded&) { report.failure = F::HostMemory; }
              catch (const std::bad_alloc&) { report.failure = F::Allocation; }
            if (!projected) {
                if (report.failure == F::ArchiveRead) {
                    if (reader.stats().memory_denied_blocks > memory_denied_before) report.failure = F::HostMemory;
                    else if (reader.stats().allocation_failed_blocks > allocation_failed_before) report.failure = F::Allocation;
                }
                if (report.failure != F::RootScratchLimit && report.failure != F::HostMemory && report.failure != F::Allocation)
                    return false;
                skip_failure(report.failure);
                advance();
                continue;
            }
            ++report.root_fragment_projected;
            if (resident_phase) ++report.root_fragment_resident_projected;
            report.completed_nodes += scratch.size();
            bool refreshed = false;
            if (!deliver_current_root(root.facet, kind, state, resident_phase, refreshed)) return false;
            remember_refresh(refreshed);
            advance();
        }
        report.stage = workspace->resident_metadata_cursor < options.resident_facet_count ? "resident_root_metadata_partial" :
            workspace->resident_cursor < options.resident_facet_count ? "resident_root_fragments_partial" :
            report.root_fragment_cursor == total ? "root_fragments_complete" : "root_fragments_partial";
        return true;
    } catch (const SurfacePaintHostMemoryExceeded&) { return reject_page_materialization(&report, F::HostMemory); }
      catch (const SurfacePaintHostMemoryScopeExceeded&) { return reject_page_materialization(&report, F::HostMemory); }
      catch (const std::bad_alloc&) { return reject_page_materialization(&report, F::Allocation); }
      catch (...) { return reject_page_materialization(&report, F::Exception); }
}

bool GpuPaintCanonicalPageReceipt::prewarm_root_fragments_continuous(size_t cursor,
    const std::atomic<bool>* cancel_requested, size_t max_root_scratch_nodes,
    const GpuPaintRootFragmentWorkerOptions& worker_options,
    GpuPaintPageMaterializationReport* out_report, const SurfacePaintBackgroundWorkControl* work,
    const std::function<bool(const SurfacePaintHierarchySnapshot&)>& consumer,
    const GpuPaintRootFragmentPrewarmOptions& options,
    const std::function<void(const GpuPaintPageMaterializationReport&)>& progress) const noexcept
{
    using F = GpuPaintPageMaterializationFailure;
    GpuPaintPageMaterializationReport aggregate;
    aggregate.stage = "root_fragments_worker";
    aggregate.root_fragment_cursor = cursor;
    aggregate.root_fragment_resident_total = options.resident_facet_count;
    const auto rejection_start = surface_paint_host_memory_thread_rejections();
    const auto started = std::chrono::steady_clock::now();
    auto last_progress = started;
    const auto notify = [&]() noexcept {
        if (!progress) return true;
        ++aggregate.root_fragment_progress_publications;
        try { progress(aggregate); return true; }
        catch (...) {
            --aggregate.root_fragment_progress_publications;
            aggregate.failure = aggregate.detail = F::Exception;
            aggregate.stage = "root_fragments_progress";
            return false;
        }
    };
    const auto finish = [&](bool ready) noexcept {
        aggregate.host_rejections = surface_paint_host_memory_thread_rejections() - rejection_start;
        // An early cancelled slice may not visit the cache. Refresh an already
        // observed source-owned cache without creating one for unused work.
        if (aggregate.root_cache_retained_bytes && m_archive && m_archive->canonical_source) {
            const auto cache = m_archive->canonical_source->root_projection_cache();
            aggregate.root_cache_retained_bytes = cache ? cache->retained_bytes() : 0u;
            aggregate.root_cache_global_retained_bytes = GpuPaintCanonicalRootProjectionCache::globally_retained_bytes();
        }
        if (aggregate.failure != F::None && aggregate.detail == F::None) aggregate.detail = aggregate.failure;
        // Include terminal progress even for a cancellation or a structural
        // failure. The final report owns only scalars, never the workspace.
        if (!notify()) ready = false;
        if (out_report) *out_report = aggregate;
        return ready;
    };
    const auto merge = [&](const GpuPaintPageMaterializationReport& part) {
        aggregate.failure = part.failure;
        aggregate.detail = part.detail;
        aggregate.stage = part.stage;
        if (part.facet != UINT32_MAX) aggregate.facet = part.facet;
        aggregate.page = part.page;
        // An early cancelled slice can report no geometry. Its cursor still
        // represents the actual input, so retain the established totals/hints.
        aggregate.root_fragment_cursor = std::max(aggregate.root_fragment_cursor, part.root_fragment_cursor);
        aggregate.root_fragment_resident_cursor = std::max(aggregate.root_fragment_resident_cursor,
            part.root_fragment_resident_cursor);
        aggregate.root_fragment_resident_metadata_cursor = std::max(aggregate.root_fragment_resident_metadata_cursor,
            part.root_fragment_resident_metadata_cursor);
        if (part.facet != UINT32_MAX) {
            aggregate.root_fragment_current_kind = part.root_fragment_current_kind;
            aggregate.root_fragment_current_state = part.root_fragment_current_state;
            aggregate.root_fragment_current_node_count = part.root_fragment_current_node_count;
            aggregate.root_fragment_current_resident_phase = part.root_fragment_current_resident_phase;
        }
        if (part.root_fragment_total) {
            aggregate.root_fragment_total = part.root_fragment_total;
            aggregate.root_fragment_checkpoint_total = part.root_fragment_checkpoint_total;
            aggregate.root_fragment_canonical_total = part.root_fragment_canonical_total;
            aggregate.root_fragment_checkpoint_next_index = part.root_fragment_checkpoint_next_index;
            aggregate.root_fragment_canonical_next_index = part.root_fragment_canonical_next_index;
        }
#define GPU_PAINT_SUM_REPORT(field) aggregate.field += part.field
        GPU_PAINT_SUM_REPORT(completed_nodes);
        GPU_PAINT_SUM_REPORT(root_projection_us);
        GPU_PAINT_SUM_REPORT(root_fragment_visited);
        GPU_PAINT_SUM_REPORT(root_fragment_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_attempted);
        GPU_PAINT_SUM_REPORT(root_fragment_projected);
        GPU_PAINT_SUM_REPORT(root_fragment_checkpoint_visited);
        GPU_PAINT_SUM_REPORT(root_fragment_canonical_visited);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_visited);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_metadata_visited);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_metadata_uniform);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_metadata_mixed);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_metadata_calls);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_metadata_succeeded);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_projected);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_consumer_calls);
        GPU_PAINT_SUM_REPORT(root_fragment_resident_consumer_succeeded);
        GPU_PAINT_SUM_REPORT(root_fragment_consumer_calls);
        GPU_PAINT_SUM_REPORT(root_fragment_consumer_succeeded);
        GPU_PAINT_SUM_REPORT(root_fragment_uniform_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_duplicate_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_root_scratch_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_host_memory_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_allocation_skipped);
        GPU_PAINT_SUM_REPORT(root_fragment_consumer_skipped);
        GPU_PAINT_SUM_REPORT(root_cache_reused_roots);
        GPU_PAINT_SUM_REPORT(root_cache_reused_nodes);
        GPU_PAINT_SUM_REPORT(root_cache_stored_roots);
        GPU_PAINT_SUM_REPORT(reader_materialized_pages);
        GPU_PAINT_SUM_REPORT(reader_encoded_blocks);
        GPU_PAINT_SUM_REPORT(reader_encode_us);
        GPU_PAINT_SUM_REPORT(reader_cold_blocks);
        GPU_PAINT_SUM_REPORT(reader_cold_read_bytes);
        GPU_PAINT_SUM_REPORT(reader_cold_read_us);
        GPU_PAINT_SUM_REPORT(reader_cold_cached_pages);
        GPU_PAINT_SUM_REPORT(reader_cold_unique_blocks);
        GPU_PAINT_SUM_REPORT(reader_cold_reload_blocks);
        GPU_PAINT_SUM_REPORT(reader_cold_unique_read_bytes);
        GPU_PAINT_SUM_REPORT(reader_cold_reload_read_bytes);
        GPU_PAINT_SUM_REPORT(reader_cache_admission_fallbacks);
        GPU_PAINT_SUM_REPORT(reader_cache_misses);
        GPU_PAINT_SUM_REPORT(reader_cache_evictions);
        GPU_PAINT_SUM_REPORT(reader_failed_blocks);
        GPU_PAINT_SUM_REPORT(reader_memory_denied_blocks);
        GPU_PAINT_SUM_REPORT(reader_allocation_failed_blocks);
#undef GPU_PAINT_SUM_REPORT
        if (part.root_fragment_last_skipped_failure != F::None) {
            aggregate.root_fragment_last_skipped_failure = part.root_fragment_last_skipped_failure;
            aggregate.root_fragment_last_skipped_facet = part.root_fragment_last_skipped_facet;
            aggregate.root_fragment_last_skipped_page = part.root_fragment_last_skipped_page;
        }
        aggregate.private_reader_used |= part.private_reader_used;
        if (part.private_reader_used)
            aggregate.reader_cold_read_diagnostics_complete = part.reader_cold_read_diagnostics_complete;
        aggregate.reader_cache_limit_bytes = std::max(aggregate.reader_cache_limit_bytes, part.reader_cache_limit_bytes);
        aggregate.reader_cache_peak_bytes = std::max(aggregate.reader_cache_peak_bytes, part.reader_cache_peak_bytes);
        aggregate.reader_cache_selected_blocks = std::max(aggregate.reader_cache_selected_blocks, part.reader_cache_selected_blocks);
        aggregate.reader_cache_allocated_blocks = std::max(aggregate.reader_cache_allocated_blocks, part.reader_cache_allocated_blocks);
        aggregate.reader_cold_read_diagnostic_bytes = std::max(aggregate.reader_cold_read_diagnostic_bytes, part.reader_cold_read_diagnostic_bytes);
        if (part.root_cache_retained_bytes || part.root_cache_global_retained_bytes) {
            aggregate.root_cache_retained_bytes = part.root_cache_retained_bytes;
            aggregate.root_cache_global_retained_bytes = part.root_cache_global_retained_bytes;
        }
    };
    try {
        if (!valid() || !m_archive || !m_archive->canonical_source || !max_root_scratch_nodes) {
            reject_page_materialization(&aggregate, F::InvalidReceipt);
            return finish(false);
        }
        const auto& checkpoint = m_archive->checkpoint_changed_root_indices;
        const auto& canonical = m_archive->canonical_replaced_roots;
        const size_t scheduled = checkpoint.size() + canonical.size();
        const size_t total = scheduled ? scheduled : m_archive->roots.size();
        aggregate.root_fragment_cursor = std::min(cursor, total);
        aggregate.root_fragment_total = total;
        aggregate.root_fragment_checkpoint_total = checkpoint.size();
        aggregate.root_fragment_canonical_total = canonical.size();
        const auto next_index = [](size_t start, size_t offset, size_t count) {
            if (!count) return size_t(0u);
            start %= count; offset %= count;
            return offset < count - start ? start + offset : offset - (count - start);
        };
        const size_t checkpoint_done = std::min(size_t(aggregate.root_fragment_cursor), checkpoint.size());
        aggregate.root_fragment_checkpoint_next_index = next_index(options.checkpoint_start_index,
            checkpoint_done, checkpoint.size());
        aggregate.root_fragment_canonical_next_index = next_index(options.canonical_start_index,
            scheduled ? size_t(aggregate.root_fragment_cursor) - checkpoint_done : 0u, canonical.size());
        // All actual allocations remain inside the caller's one producer
        // quota. Session ownership ends before this method returns.
        const auto reader_blocks = std::max(1u, std::min(worker_options.reader_cache_blocks,
            GpuPaintArchiveReadCursor::cached_blocks));
        FragmentWorkspace workspace(*m_archive, reader_blocks);
        const size_t root_limit = std::max(size_t(1u), std::min(worker_options.root_limit, size_t(1024u)));
        const uint64_t slice_time_us = std::max(uint64_t(1u), std::min(worker_options.slice_time_us, uint64_t(50000u)));
        const uint64_t progress_interval_us = std::max(uint64_t(1u), std::min(worker_options.progress_interval_us, uint64_t(50000u)));
        auto bounded_options = options;
        bounded_options.max_metadata_visits = options.max_metadata_visits ?
            std::min(options.max_metadata_visits, size_t(4096u)) : 4096u;
        for (;;) {
            GpuPaintPageMaterializationReport part;
            const bool ready = prewarm_root_fragment_slice(size_t(aggregate.root_fragment_cursor), root_limit,
                cancel_requested, max_root_scratch_nodes, &part, work, consumer,
                bounded_options, &workspace, slice_time_us);
            ++aggregate.root_fragment_worker_slices;
            merge(part);
            if (!ready) return finish(false);
            if (aggregate.root_fragment_cursor == total &&
                aggregate.root_fragment_resident_metadata_cursor == options.resident_facet_count &&
                aggregate.root_fragment_resident_cursor == options.resident_facet_count) return finish(true);
            if (!part.root_fragment_visited && !part.root_fragment_resident_metadata_visited && !part.root_fragment_resident_visited) {
                aggregate.stage = "root_fragments_stalled";
                reject_page_materialization(&aggregate, F::Exception);
                return finish(false);
            }
            const auto now = std::chrono::steady_clock::now();
            if (static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                    now - last_progress).count()) >= progress_interval_us) {
                aggregate.host_rejections = surface_paint_host_memory_thread_rejections() - rejection_start;
                if (!notify()) return finish(false);
                last_progress = now;
            }
            // Continue directly on this worker. GUI polling and progress-slot
            // consumption never decide whether the next slice can start.
        }
    } catch (const SurfacePaintHostMemoryExceeded&) { aggregate.failure = F::HostMemory; }
      catch (const SurfacePaintHostMemoryScopeExceeded&) { aggregate.failure = F::HostMemory; }
      catch (const std::bad_alloc&) { aggregate.failure = F::Allocation; }
      catch (...) { aggregate.failure = F::Exception; }
    return finish(false);
}


uint64_t GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes() noexcept
{
    return GpuPaintPageCompatibilityArtifacts::globally_retained_bytes();
}

bool GpuPaintCanonicalPageReceipt::materialize_compatibility_data(
    const SurfacePaintCompatibilityBudget& budget,
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt>& out,
    SurfacePaintSparseStructuralIdentity& out_identity,
    GpuPaintPageCompatibilityArtifactReport& report,
    const std::atomic<bool>* cancelled, const SurfacePaintBackgroundWorkControl* work,
    const GpuPaintPageCompatibilityArtifactOptions& options) const noexcept
{
    using Result = SurfacePaintCompatibilityResult;
    using Failure = GpuPaintPageMaterializationFailure;
    report = {};
    const auto started = std::chrono::steady_clock::now();
    SurfacePaintHostMemoryScope scope(options.scratch_limit_bytes);
    struct Capture {
        GpuPaintPageCompatibilityArtifactReport& report;
        SurfacePaintHostMemoryScope& scope;
        std::chrono::steady_clock::time_point started;
        ~Capture() {
            report.elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count());
            report.artifact_process_bytes = GpuPaintPageCompatibilityArtifacts::globally_retained_bytes();
            report.scratch_peak_bytes = scope.peak_bytes;
            report.scope_rejected_bytes = scope.rejected_bytes;
            report.scope_valid = scope.valid;
        }
    } capture{report, scope, started};
    const auto stopped = [&] {
        return (work && !work->wait(cancelled)) ||
               (cancelled && cancelled->load(std::memory_order_relaxed));
    };
    const auto reject = [&](Failure failure) {
        report.page_failure = uint32_t(failure); return false;
    };
    try {
        if (stopped()) return reject(Failure::Cancelled);
        if (!valid() || !m_archive || !m_archive->canonical_source || !m_projection_cache)
            return reject(Failure::InvalidReceipt);
        if (!options.scratch_limit_bytes || !options.max_root_scratch_nodes || !options.reader_cache_blocks)
            return reject(Failure::HostMemory);
        const auto artifacts = m_archive->canonical_source->compatibility_artifacts();
        struct CaptureArtifactStats {
            const std::shared_ptr<GpuPaintPageCompatibilityArtifacts>& cache;
            GpuPaintPageCompatibilityArtifactReport& report;
            void update() const {
                if (!cache) return;
                const auto stats = cache->stats();
                report.artifact_cache_entry_count = stats.entry_count;
                report.artifact_cache_retained_nodes = stats.retained_nodes;
                report.artifact_cache_retained_bytes = stats.retained_bytes;
                report.artifact_cache_payload_bytes = stats.payload_bytes;
                report.artifact_cache_metadata_bytes = stats.metadata_bytes;
                report.artifact_cache_hits_total = stats.hits;
                report.artifact_cache_missing_roots_total = stats.missing_roots;
                report.artifact_cache_proof_mismatch_roots_total = stats.proof_mismatch_roots;
                report.artifact_cache_capacity_rejected_total = stats.capacity_rejected;
                report.artifact_cache_entry_limit_rejected_total = stats.entry_limit_rejected;
                report.artifact_cache_oversized_rejected_total = stats.oversized_rejected;
                report.artifact_cache_dependency_rejected_total = stats.dependency_rejected;
                report.artifact_cache_pool_rejected_total = stats.pool_rejected;
                report.artifact_cache_allocation_rejected_total = stats.allocation_rejected;
                report.artifact_cache_value_rejected_total = stats.value_rejected;
                report.artifact_cache_evicted_roots_total = stats.evicted_roots;
                report.artifact_cache_evicted_nodes_total = stats.evicted_nodes;
                report.artifact_cache_pruned_roots_total = stats.pruned_roots;
                report.artifact_cache_pruned_nodes_total = stats.pruned_nodes;
                report.artifact_cache_candidate_examined_total = stats.candidate_examined;
                report.artifact_cache_leased_candidate_skipped_total = stats.leased_candidate_skipped;
            }
            ~CaptureArtifactStats() { update(); }
        } artifact_stats{artifacts, report};
        const auto root_cache = m_archive->canonical_source->root_projection_cache();
        constexpr size_t wide_root_nodes = 262144u;
        constexpr uint64_t stack_reserve = 128ull << 10u;
        constexpr uint64_t block_bytes = uint64_t(kGpuPaintArchivePagesPerBlock) *
            sizeof(GpuPaintArchivePage) + 32u;
        constexpr uint64_t compact_node_bytes = sizeof(CompactArchiveNode) + sizeof(uint32_t);
        const auto node_bytes_available = options.scratch_limit_bytes -
            std::min(options.scratch_limit_bytes, stack_reserve + block_bytes);
        const size_t root_node_limit = size_t(std::min(uint64_t(options.max_root_scratch_nodes),
            node_bytes_available / compact_node_bytes));
        report.root_scratch_node_limit = root_node_limit;
        // Physical visits include children which fold away before encoding.
        const auto root_bound = [&](const GpuPaintArchiveRoot& root) -> size_t {
            uint64_t pages = 0u;
            bool complete = root.blocks && !root.blocks->empty();
            if (complete) for (const auto& dependency : *root.blocks) {
                if (!dependency.page_visits || dependency.page_visits > (UINT64_MAX - 1u) / 4u - pages) {
                    complete = false; break;
                }
                pages += dependency.page_visits;
            }
            const auto bound = complete ? std::max(4u * pages + 1u,
                root.logical_digest.explicit_node_count) : uint64_t(root_node_limit);
            return size_t(std::min(bound, uint64_t(root_node_limit)));
        };
        uint64_t nodes = 0u, root_reserve = stack_reserve;
        report.stage = "encoded_root_count";
        const auto count_started = std::chrono::steady_clock::now();
        for (size_t i = 0u; i < m_archive->roots.size(); ++i) {
            if ((i & 4095u) == 0u && stopped()) return reject(Failure::Cancelled);
            const auto& root = m_archive->roots[i];
            if (root.facet >= m_root_count || !root.logical_digest.valid()) return reject(Failure::RootDigest);
            if ((root.node[1] & 7u) == 3u) {
                const auto bound = root_bound(root);
                const uint64_t node_bytes = (bound > wide_root_nodes ? sizeof(CompactArchiveNode) : sizeof(FoldedArchiveNode)) +
                    sizeof(uint32_t);
                root_reserve = std::max(root_reserve, uint64_t(bound) * node_bytes + stack_reserve);
            }
            if (root.logical_digest == default_root_digest(root.facet, m_default_state)) continue;
            if (root.logical_digest.explicit_node_count > UINT64_MAX - nodes) return reject(Failure::NodeBudget);
            nodes += root.logical_digest.explicit_node_count;
        }
        report.root_count_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - count_started).count());
        SurfacePaintSparseStructuralIdentity identity;
        SurfacePaintSparseStructuralIdentityBuilder identity_builder;
        uint32_t identity_resume_facet = 0u, identity_saved_facet = 0u;
        const bool identity_already_proved = m_compatibility_identity_available &&
            (m_provenance != GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingShadow ||
             m_canonical_shadow_matches_store);
        if (identity_already_proved) {
            // The private receipt factory already proved this canonical CPU
            // identity, including terminal candidates without a target Store.
            if (m_identity.explicit_node_count != nodes) return reject(Failure::CompatibilityIdentity);
            identity = m_identity; report.identity_reused = true;
        } else {
            std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
            if (m_projection_cache->encoded_identity_complete &&
                m_projection_cache->encoded_identity.explicit_node_count == nodes) {
                identity = m_projection_cache->encoded_identity;
                report.identity_reused = true;
            } else if (m_projection_cache->encoded_identity_prefix_valid &&
                m_projection_cache->encoded_identity_total_nodes == nodes &&
                m_projection_cache->encoded_identity_next_facet <= m_root_count &&
                m_projection_cache->encoded_identity_prefix_nodes <= nodes) {
                identity_builder = m_projection_cache->encoded_identity_prefix;
                identity_resume_facet = identity_saved_facet = m_projection_cache->encoded_identity_next_facet;
                report.identity_prefix_reused_facets = identity_resume_facet;
                report.identity_prefix_reused_nodes = m_projection_cache->encoded_identity_prefix_nodes;
                report.identity_checkpoint_facets = identity_resume_facet;
                report.identity_checkpoint_nodes = report.identity_prefix_reused_nodes;
            }
        }
        if (!report.identity_reused && !identity_resume_facet && !identity_builder.begin(m_default_state, nodes))
            return reject(Failure::SemanticBuild);
        const auto checkpoint_identity = [&](uint32_t next_facet, bool force = false) {
            if (report.identity_reused || next_facet <= identity_saved_facet ||
                (!force && next_facet - identity_saved_facet < 4096u)) return;
            // Only complete roots enter this checkpoint; a cancellation or
            // allocation failure inside a root never seals a partial grammar.
            const auto hashed_nodes = report.identity_prefix_reused_nodes + report.identity_nodes;
            std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
            if (!m_projection_cache->encoded_identity_prefix_valid ||
                next_facet > m_projection_cache->encoded_identity_next_facet) {
                m_projection_cache->encoded_identity_prefix = identity_builder;
                m_projection_cache->encoded_identity_total_nodes = nodes;
                m_projection_cache->encoded_identity_prefix_nodes = hashed_nodes;
                m_projection_cache->encoded_identity_next_facet = next_facet;
                m_projection_cache->encoded_identity_prefix_valid = true;
            }
            identity_saved_facet = next_facet;
            report.identity_checkpoint_nodes = m_projection_cache->encoded_identity_prefix_nodes;
            report.identity_checkpoint_facets = m_projection_cache->encoded_identity_next_facet;
        };
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
        // Reserve the actual projection plus encoder index, leaving the cold
        // reader only the remainder of the unchanged private byte budget.
        report.reader_root_reserve_bytes = root_reserve;
        const uint64_t window_bytes = options.scratch_limit_bytes -
            std::min(options.scratch_limit_bytes, root_reserve);
        const auto memory = surface_paint_host_memory().stats();
        const uint64_t headroom = memory.limit_bytes - std::min(memory.limit_bytes, memory.used_bytes);
        // The packed assembler continues growing outside this scratch scope.
        // Under global pressure an optional read window must leave most of the
        // observed room for output growth and other required consumers.
        const uint64_t read_window = std::min(window_bytes, headroom / 4u);
        const uint32_t preferred = uint32_t(std::max(uint64_t(1u), std::min(
            uint64_t(std::min(options.reader_cache_blocks, GpuPaintArchiveReadCursor::compact_cached_blocks)),
            read_window / block_bytes)));
        GpuPaintArchiveReadCursor reader(*m_archive,
            GpuPaintArchiveReadCursor::select_cache_blocks(preferred, root_reserve));
        reader.enable_cold_read_diagnostics();
        struct CaptureReader {
            GpuPaintArchiveReadCursor& reader;
            GpuPaintPageCompatibilityArtifactReport& report;
            void update() const {
                const auto& stats = reader.stats();
                report.reader_cold_read_bytes = stats.cold_read_bytes;
                report.reader_cold_read_us = stats.cold_read_us;
                report.reader_cold_unique_blocks = stats.cold_unique_blocks;
                report.reader_cold_reload_blocks = stats.cold_reload_blocks;
                report.reader_cold_unique_read_bytes = stats.cold_unique_read_bytes;
                report.reader_cold_reload_read_bytes = stats.cold_reload_read_bytes;
                report.reader_cold_diagnostics_complete = stats.cold_read_diagnostics_complete;
                report.reader_cache_peak_bytes = stats.cache_peak_bytes;
                report.reader_cache_selected_blocks = reader.cache_blocks();
                report.reader_cache_allocated_blocks = stats.cache_allocated_blocks;
                report.reader_cache_misses = stats.cache_misses;
                report.reader_cache_evictions = stats.cache_evictions;
            }
            ~CaptureReader() { update(); }
        } reader_stats{reader, report};
        auto last_progress = started;
        const auto progress = [&](bool force = false) {
            if (!options.progress) return;
            const auto now = std::chrono::steady_clock::now();
            if (!force && uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    now - last_progress).count()) < options.progress_interval_us) return;
            last_progress = now;
            reader_stats.update();
            artifact_stats.update();
            report.elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now - started).count());
            report.scratch_peak_bytes = scope.peak_bytes;
            // Telemetry cannot turn a valid publication into a failure.
            try { options.progress(report); } catch (...) {}
        };
        progress(true);
        if (artifacts) {
            report.stage = "encoded_cache_prune";
            MeasurePageArtifactTime measured{report.artifact_prune_us};
            uint64_t cursor = 0u;
            for (;;) {
                if (stopped()) return reject(Failure::Cancelled);
                const auto pruned = artifacts->prune_mismatches(*m_archive, cursor, 4096u, cancelled);
                if (pruned.cancelled) return reject(Failure::Cancelled);
                cursor = pruned.next_facet;
                progress();
                if (pruned.done) break;
            }
        }
        SurfacePaintHostVector<FoldedArchiveNode> scratch;
        SurfacePaintHostVector<CompactArchiveNode> compact_scratch;
        const auto build_encoded_root = [&](const GpuPaintArchiveRoot& root,
            bool hash_current, std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>& encoded) {
            const auto facet = root.facet;
            const size_t bound = root_bound(root);
            const bool compact = bound > wide_root_nodes;
            if (root.logical_digest.explicit_node_count > root_node_limit)
                return reject(Failure::RootScratchLimit);
            const auto encode_projection = [&](auto& projection) {
                using Node = typename std::decay_t<decltype(projection)>::value_type;
                // Release the previous allocation before growing; an old and
                // new copy must not consume the same bounded root workspace.
                if (projection.capacity() < bound) {
                    std::decay_t<decltype(projection)>().swap(projection);
                    projection.reserve(bound);
                }
                report.stage = "encoded_page_projection";
                GpuPaintPageMaterializationReport projected;
                GpuPaintCanonicalRootDigest digest;
                uint32_t kind = 0u, state = UINT32_MAX;
                {
                    MeasurePageArtifactTime measured{report.page_projection_us};
                    bool ready;
                    if constexpr (std::is_same<Node, CompactArchiveNode>::value) {
                        ready = folded_archive_root_digest(*m_archive, root, projection, digest, kind, state,
                            cancelled, root_node_limit, &projected, &reader, work);
                    } else {
                        ready = project_root_with_cache(*m_archive, root, projection, digest, kind, state,
                            root_cache, cancelled, root_node_limit, projected, &reader, work, false, false);
                    }
                    if (!ready) return reject(projected.failure);
                }
                if (digest != root.logical_digest) return reject(Failure::RootDigest);
                const size_t count = kind == 1u && state == uint32_t(m_default_state) ? 0u : projection.size();
                using View = std::conditional_t<std::is_same<Node, CompactArchiveNode>::value,
                    SurfacePaintCompatibilityCompactRootNodeView, SurfacePaintCompatibilityRootNodeView>;
                const View current{projection.data(), count, m_default_state};
                const bool append_current_identity = hash_current && !report.identity_reused && facet >= identity_resume_facet;
                report.stage = "encoded_root_build";
                {
                    MeasurePageArtifactTime measured{report.root_encoding_us};
                    report.encoding_result = surface_paint_encode_compatibility_root(
                        current, m_root_count, facet, budget, encoded, report.encoding,
                        append_current_identity ? &identity_builder : nullptr, cancelled, work);
                }
                report.identity_nodes += report.encoding.encoded_identity_nodes;
                if (report.encoding_result != Result::Success) return false;
                ++report.projected_roots; report.projected_nodes += count;
                report.largest_projected_root_nodes = std::max(report.largest_projected_root_nodes, uint64_t(count));
                if (compact) ++report.compact_projected_roots;
                return true;
            };
            if (compact) {
                SurfacePaintHostVector<FoldedArchiveNode>().swap(scratch);
                return encode_projection(compact_scratch);
            }
            SurfacePaintHostVector<CompactArchiveNode>().swap(compact_scratch);
            return encode_projection(scratch);
        };
        if (options.prioritize_unconverted_roots && options.retain_artifacts && artifacts &&
            !m_archive->roots.empty()) {
            struct PriorityTime {
                uint64_t& elapsed;
                std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
                void update() const { elapsed = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count()); }
                ~PriorityTime() { update(); }
            } priority_time{report.priority_elapsed_us};
            const auto priority_progress = [&](bool force = false) { priority_time.update(); progress(force); };
            // A fixed metadata window, charged by the current scratch scope.
            // Neither the implicit facet domain nor a full-model sort is built.
            struct PriorityRoot { uint64_t cost; size_t index; };
            constexpr size_t window_limit = 4096u;
            static_assert(sizeof(PriorityRoot) * window_limit <= 64u * 1024u,
                "priority metadata must fit the existing root reserve");
            const auto total = m_archive->roots.size();
            SurfacePaintHostVector<PriorityRoot> candidates;
            size_t start = 0u, scanned = 0u, last_index = 0u;
            uint64_t last_cost = 0u;
            bool last_valid = false;
            {
                std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
                auto& state = *m_projection_cache;
                if (!state.artifact_priority_initialized) {
                    state.artifact_priority_start = artifacts->priority_root_hint() % total;
                    state.artifact_priority_initialized = true;
                }
                start = state.artifact_priority_start;
                scanned = state.artifact_priority_scanned;
                last_cost = state.artifact_priority_last_cost;
                last_index = state.artifact_priority_last_index;
                last_valid = state.artifact_priority_last_valid;
                report.priority_complete = state.artifact_priority_complete;
            }
            if (!report.priority_complete) candidates.reserve(std::min(window_limit, total));
            // Cost is a scheduling estimate only. Exact archive dependencies
            // and the checked root encoder remain the sole reuse/encoding proof.
            const auto estimated_cost = [](const GpuPaintArchiveRoot& root) {
                uint64_t pages = 0u;
                if (root.blocks) for (const auto& dependency : *root.blocks) {
                    if (dependency.page_visits > (UINT64_MAX - 1u) / 4u - pages) return UINT64_MAX;
                    pages += dependency.page_visits;
                }
                return std::max(root.logical_digest.explicit_node_count, 4u * pages + 1u);
            };
            unsigned rejected_run = 0u;
            while (!report.priority_complete && scanned < total && !report.priority_rejection_yield) {
                if (stopped()) return reject(Failure::Cancelled);
                report.stage = "encoded_priority_scan";
                candidates.clear();
                const auto count = std::min(window_limit, total - scanned);
                for (size_t i = 0u; i < count; ++i) {
                    if ((i & 63u) == 0u && stopped()) return reject(Failure::Cancelled);
                    const size_t offset = (scanned + i) % total;
                    const size_t index = offset >= total - start ? offset - (total - start) : start + offset;
                    const auto& root = m_archive->roots[index];
                    ++report.priority_scanned_roots;
                    if ((root.node[1] & 7u) != 3u) continue;
                    const auto cost = estimated_cost(root);
                    // Completed attempts, including non-admission, are resumed
                    // without repeating expensive work after a cancellation.
                    if (last_valid && (cost > last_cost || (cost == last_cost && index <= last_index))) continue;
                    GpuPaintPageCompatibilityArtifacts::Lease cached;
                    {
                        MeasurePageArtifactTime lookup{report.artifact_lookup_us};
                        cached = artifacts->find(*m_archive, root);
                    }
                    if (cached) {
                        ++report.priority_cache_hits;
                        report.priority_decode_skipped_nodes += cached.encoded().source_node_count();
                    } else {
                        ++report.priority_cache_misses;
                        candidates.push_back({cost, index});
                    }
                }
                std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
                    return a.cost != b.cost ? a.cost > b.cost : a.index < b.index;
                });
                priority_progress();
                for (const auto& candidate : candidates) {
                    if (stopped()) return reject(Failure::Cancelled);
                    const auto& root = m_archive->roots[candidate.index];
                    report.facet = root.facet;
                    // A parallel reader may have filled this root since scan.
                    auto cached = artifacts->find(*m_archive, root);
                    bool retained = bool(cached);
                    if (cached) {
                        ++report.priority_cache_hits;
                        report.priority_decode_skipped_nodes += cached.encoded().source_node_count();
                    } else {
                        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
                        const auto before_nodes = report.projected_nodes;
                        if (!build_encoded_root(root, false, encoded)) return false;
                        ++report.priority_projected_roots;
                        report.priority_projected_nodes += report.projected_nodes - before_nodes;
                        {
                            MeasurePageArtifactTime admission{report.artifact_admission_us};
                            retained = artifacts->remember(*m_archive, root, std::move(encoded), true,
                                GpuPaintPageCompatibilityArtifacts::AdmissionPolicy::ValueAware);
                        }
                        if (retained) {
                            ++report.priority_cache_admitted; ++report.artifact_stored_roots;
                        } else {
                            ++report.priority_cache_rejected; ++report.artifact_rejected_roots;
                        }
                    }
                    rejected_run = retained ? 0u : rejected_run + 1u;
                    {
                        std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
                        auto& state = *m_projection_cache;
                        if (state.artifact_priority_scanned == scanned &&
                            (!state.artifact_priority_last_valid || candidate.cost < state.artifact_priority_last_cost ||
                             (candidate.cost == state.artifact_priority_last_cost && candidate.index > state.artifact_priority_last_index))) {
                            state.artifact_priority_last_cost = candidate.cost;
                            state.artifact_priority_last_index = candidate.index;
                            state.artifact_priority_last_valid = true;
                        }
                    }
                    artifacts->set_priority_root_hint((candidate.index + 1u) % total);
                    report.stage = "encoded_priority_root_retained";
                    priority_progress();
                    if (stopped()) return reject(Failure::Cancelled);
                    if (rejected_run >= 16u) {
                        // A full cache must not trap optional preparation in an
                        // unproductive pass. Keep its cursor for a later worker;
                        // this is not a complete scan or a final-output proof.
                        report.priority_rejection_yield = true; break;
                    }
                }
                if (report.priority_rejection_yield) break;
                scanned += count; last_valid = false;
                {
                    std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
                    auto& state = *m_projection_cache;
                    if (scanned > state.artifact_priority_scanned) {
                        state.artifact_priority_scanned = scanned;
                        state.artifact_priority_last_valid = false;
                    }
                    if (scanned == total) state.artifact_priority_complete = true;
                    report.priority_complete = state.artifact_priority_complete;
                }
            }
            report.stage = report.priority_complete ? "encoded_priority_complete" : "encoded_priority_rejection_yield";
            priority_progress(true);
        }
        if (stopped()) return reject(Failure::Cancelled);
        report.stage = "encoded_begin";
        report.encoding_result = SurfacePaintCompatibilityEncodedAssembler::begin(
            m_root_count, m_default_state, budget, options.max_output_capacity_bytes,
            assembler, report.encoding, cancelled, work);
        if (report.encoding_result != Result::Success) return false;
        bool retain_artifacts = options.retain_artifacts;
        uint32_t append_pressure_reclaims = 0u;
        const auto append_with_pressure_recovery = [&](const auto& append) -> Result {
            auto result = append();
            if (result != Result::BudgetExceeded || append_pressure_reclaims ||
                stopped() || !artifacts) return result;
            // A denied reserve has not appended this facet or advanced the
            // assembler grammar. Keep its exact prefix and this root's packed
            // proof while retiring disposable cache owners, then retry only
            // this append. Both attempts retain the same real old/new charges.
            const auto process_before = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
            const auto retained_output = report.encoding.retained_output_bytes;
            const auto released = artifacts->release_for_pressure();
            if (!released) return result;
            ++append_pressure_reclaims;
            retain_artifacts = false;
            const auto log_pressure = [&](const char* outcome, Result code) {
                try { PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_final_append_pressure result=" << outcome
                        << " facet=" << report.facet << " stage=" << report.stage
                        << " attempt=" << append_pressure_reclaims
                        << " released_bytes=" << released
                        << " encoded_process_before_bytes=" << process_before
                        << " encoded_process_observed_bytes=" <<
                            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()
                        << " encoded_process_limit_bytes=" <<
                            SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes()
                        << " assembler_retained_output_bytes=" << retained_output
                        << " encoding_result=" << surface_paint_compatibility_result_name(code)
                        << " accounting_boundary=after_append_attempt"
                        << " completed_prefix_retained=1 required_budget_override=0";
                }); } catch (...) {}
            };
            log_pressure("reclaimed", result);
            // Cancellation or a poisoned assembler still rejects through its
            // existing checks. Never rebuild or rehash a completed root here.
            result = append();
            log_pressure(result == Result::Success ? "retry_complete" : "retry_failed", result);
            return result;
        };
        // The existing immutable facet directory supplies ascending lookup
        // without allocating a model-sized ordering array or rebuilding the
        // all-default PageSemantic tree. The sealed Page receipt proves its
        // directory/default domain; each explicit root is checked below.
        for (uint32_t facet = 0u; facet < m_root_count; ++facet) {
            report.facet = facet;
            if ((facet & 4095u) == 0u) progress();
            if ((facet & 4095u) == 0u && stopped()) return reject(Failure::Cancelled);
            const auto* root = m_archive->root(facet);
            if (!root || (root->node[1] & 7u) == 1u) {
                const auto state = root ? static_cast<SurfacePaintState>(root->node[0]) : m_default_state;
                if (root && (root->facet != facet || !surface_paint_hierarchy_state_is_valid(state) ||
                    root->node[2] != UINT32_MAX || root->node[3] != 0u ||
                    root->logical_digest != default_root_digest(facet, state))) return reject(Failure::RootDigest);
                if (root && artifacts) artifacts->forget_mismatch(*m_archive, facet);
                if (!report.identity_reused && facet >= identity_resume_facet && state != m_default_state) {
                    MeasurePageArtifactTime measured{report.identity_hash_us};
                    SurfacePaintHierarchyNodeSnapshot node;
                    node.key = surface_paint_root_cell_key(facet);
                    node.kind = SurfacePaintHierarchyNodeKind::Uniform; node.state = state;
                    if (!identity_builder.append(node)) return reject(Failure::InvalidSnapshot);
                    ++report.identity_nodes;
                }
                report.stage = "encoded_uniform";
                // Timing every implicit facet costs more than this operation;
                // mixed-root append timings below cover the expensive payload.
                report.encoding_result = append_with_pressure_recovery([&] {
                    return assembler->append_uniform(facet, state, report.encoding, cancelled, work);
                });
                if (report.encoding_result != Result::Success) return false;
                ++report.visited_facets;
                checkpoint_identity(facet + 1u);
                continue;
            }
            if (root->facet != facet || (root->node[1] & 7u) != 3u || !root->logical_digest.valid())
                return reject(Failure::InvalidNode);
            GpuPaintPageCompatibilityArtifacts::Lease cached;
            {
                MeasurePageArtifactTime measured{report.artifact_lookup_us};
                if (artifacts) cached = artifacts->find(*m_archive, *root);
            }
            if (cached) {
                report.stage = "encoded_cached_identity";
                if (!report.identity_reused && facet >= identity_resume_facet) {
                    if (cached.encoded().source_node_count() > root_node_limit)
                        return reject(Failure::RootScratchLimit);
                    // Cached identity uses its own bounded index/frontiers;
                    // don't keep an unrelated prior root projection alongside.
                    SurfacePaintHostVector<FoldedArchiveNode>().swap(scratch);
                    SurfacePaintHostVector<CompactArchiveNode>().swap(compact_scratch);
                    {
                        MeasurePageArtifactTime measured{report.artifact_identity_us};
                        report.encoding_result = surface_paint_append_compatibility_encoded_root_identity(
                            cached.encoded(), identity_builder, report.encoding, cancelled, work);
                    }
                    if (report.encoding_result != Result::Success) return false;
                    ++report.artifact_identity_roots;
                    report.artifact_identity_nodes += report.encoding.source_node_count;
                    report.identity_nodes += report.encoding.source_node_count;
                    report.artifact_identity_scratch_peak_bytes = std::max(
                        report.artifact_identity_scratch_peak_bytes, report.encoding.peak_scratch_bytes);
                }
                report.stage = "encoded_cached_append";
                {
                    MeasurePageArtifactTime measured{report.output_append_us};
                    report.encoding_result = append_with_pressure_recovery([&] {
                        return assembler->append_encoded(cached.encoded(), report.encoding, cancelled, work);
                    });
                }
                if (report.encoding_result != Result::Success) return false;
                ++report.artifact_reused_roots;
                report.artifact_reused_nodes += cached.encoded().source_node_count();
            } else {
                std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
                if (!build_encoded_root(*root, true, encoded)) return false;
                report.stage = "encoded_root_append";
                {
                    MeasurePageArtifactTime measured{report.output_append_us};
                    report.encoding_result = append_with_pressure_recovery([&] {
                        return assembler->append_encoded(*encoded, report.encoding, cancelled, work);
                    });
                }
                if (report.encoding_result != Result::Success) return false;
                if (retain_artifacts) {
                    MeasurePageArtifactTime measured{report.artifact_admission_us};
                    if (artifacts && artifacts->remember(*m_archive, *root, std::move(encoded), true,
                            GpuPaintPageCompatibilityArtifacts::AdmissionPolicy::ValueAware))
                        ++report.artifact_stored_roots;
                    else ++report.artifact_rejected_roots;
                }
            }
            ++report.visited_facets;
            checkpoint_identity(facet + 1u, true);
            progress();
        }
        checkpoint_identity(m_root_count, true);
        if (stopped()) return reject(Failure::Cancelled);
        if (!report.identity_reused && !identity_builder.finish(identity)) return reject(Failure::CompatibilityIdentity);
        if (m_compatibility_identity_available && identity != m_identity) return reject(Failure::CompatibilityIdentity);
        report.stage = "encoded_finish";
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        {
            MeasurePageArtifactTime measured{report.output_finish_us};
            report.encoding_result = assembler->finish(encoded, report.encoding, cancelled, work);
        }
        if (report.encoding_result != Result::Success || !encoded || !encoded->valid() ||
            encoded->source_node_count() != identity.explicit_node_count ||
            encoded->facet_count() != m_root_count || encoded->default_state() != m_default_state)
            return reject(Failure::CompatibilityIdentity);
        if (stopped()) return reject(Failure::Cancelled);
        {
            std::lock_guard<std::mutex> lock(m_projection_cache->mutex);
            m_projection_cache->encoded_identity = identity;
            m_projection_cache->encoded_identity_complete = true;
        }
        report.output_capacity_bytes = encoded->capacity_bytes();
        out_identity = identity; out = std::move(encoded);
        report.complete = true; report.stage = "complete";
        return true;
    } catch (const SurfacePaintHostMemoryExceeded&) { return reject(Failure::HostMemory); }
      catch (const SurfacePaintHostMemoryScopeExceeded&) { return reject(Failure::HostMemory); }
      catch (const std::bad_alloc&) { return reject(Failure::Allocation); }
      catch (...) { return reject(Failure::Exception); }
}

bool GpuPaintCanonicalPageReceipt::prewarm_compatibility_artifacts_continuous(
    size_t cursor, size_t max_root_scratch_nodes,
    GpuPaintPageMaterializationReport& report, GpuPaintPageCompatibilityArtifactReport& output,
    const std::atomic<bool>* cancelled, const SurfacePaintBackgroundWorkControl* work,
    const GpuPaintRootFragmentPrewarmOptions& options, const GpuPaintRootFragmentWorkerOptions& continuous,
    const std::function<void(const GpuPaintPageMaterializationReport&)>& progress) const noexcept
{
    output = {};
    SurfacePaintHostMemoryScope scope(24ull << 20u);
    const auto started = std::chrono::steady_clock::now();
    struct Capture {
        GpuPaintPageCompatibilityArtifactReport& output;
        SurfacePaintHostMemoryScope& scope;
        std::chrono::steady_clock::time_point started;
        ~Capture() {
            output.elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count());
            output.artifact_process_bytes = GpuPaintPageCompatibilityArtifacts::globally_retained_bytes();
            output.scratch_peak_bytes = scope.peak_bytes;
            output.scope_rejected_bytes = scope.rejected_bytes;
            output.scope_valid = scope.valid;
        }
    } capture{output, scope, started};
    try {
        if (!valid() || !m_archive || !m_archive->canonical_source) return false;
        const auto cache = m_archive->canonical_source->compatibility_artifacts();
        if (!cache) return false;
        auto local = options;
        SurfacePaintHostVector<uint32_t> hints;
        if (!local.resident_facet_count) {
            cache->collect_facets(hints);
            local.resident_facets = hints.data(); local.resident_facet_count = hints.size();
        }
        const auto previous_metadata = local.current_root_metadata_consumer;
        local.current_root_metadata_consumer = [&](uint32_t facet, uint64_t nodes) {
            cache->forget_mismatch(*m_archive, facet);
            return !previous_metadata || previous_metadata(facet, nodes);
        };
        const auto previous_consumer = local.current_root_consumer;
        local.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& root, uint32_t facet, bool resident) {
            const auto* metadata = m_archive->root(facet);
            bool retained = false;
            if (!metadata || (metadata->node[1] & 7u) == 1u) {
                cache->forget_mismatch(*m_archive, facet); retained = true;
            } else if (auto cached = cache->find(*m_archive, *metadata)) {
                ++output.artifact_reused_roots;
                output.artifact_reused_nodes += cached.encoded().source_node_count(); retained = true;
            } else {
                SurfacePaintCompatibilityBudget budget;
                budget.max_accounted_bytes = 16u << 20u;
                std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
                output.encoding_result = surface_paint_encode_compatibility_root(
                    root, m_root_count, facet, budget, encoded, output.encoding, cancelled, work);
                if (output.encoding_result == SurfacePaintCompatibilityResult::Success) {
                    ++output.projected_roots; output.projected_nodes += root.nodes.size();
                    retained = cache->remember(*m_archive, *metadata, std::move(encoded), true,
                        GpuPaintPageCompatibilityArtifacts::AdmissionPolicy::ValueAware);
                    if (retained) ++output.artifact_stored_roots;
                    else ++output.artifact_rejected_roots;
                } else ++output.artifact_rejected_roots;
            }
            if (previous_consumer) (void)previous_consumer(root, facet, resident);
            output.artifact_process_bytes = GpuPaintPageCompatibilityArtifacts::globally_retained_bytes();
            return retained;
        };
        const bool ready = prewarm_root_fragments_continuous(cursor, cancelled, max_root_scratch_nodes,
            continuous, &report, work, {}, local, progress);
        output.complete = ready; output.artifact_process_bytes = GpuPaintPageCompatibilityArtifacts::globally_retained_bytes();
        return ready;
    } catch (...) { return false; }
}

bool GpuPaintPageStoreProjectionWitness::matches(
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
    const SurfacePaintRevision& logical_revision, const SurfacePaintSparseStructuralStore& store) const noexcept
{
    return m_sealed && receipt && m_receipt.lock() == receipt &&
        !m_receipt.owner_before(receipt) && !receipt.owner_before(m_receipt) && receipt->valid() &&
        receipt->revision() == m_source_revision && receipt->page_semantic_identity() == m_semantic_identity &&
        receipt->root_count() == m_root_count && receipt->default_state() == m_default_state &&
        logical_revision.mesh_revision == m_source_revision.mesh_revision &&
        logical_revision.domain_revision == m_source_revision.domain_revision &&
        store.revision() == logical_revision && store.identity() == m_store_identity &&
        store.hierarchy().default_state() == m_default_state && m_hierarchy.lock() == store.hierarchy_shared() &&
        !m_hierarchy.owner_before(store.hierarchy_shared()) && !store.hierarchy_shared().owner_before(m_hierarchy);
}

bool GpuPaintCanonicalPageReceipt::materialize_store(size_t node_budget,
    SurfacePaintSparseStructuralStore& out, const std::atomic<bool>* cancel_requested,
    size_t max_root_scratch_nodes, GpuPaintPageMaterializationReport* out_report,
    bool private_read_cache, const SurfacePaintBackgroundWorkControl* work,
    bool retain_complete_projection, GpuPaintPageStoreProjectionWitness* out_witness,
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt_owner) const noexcept
{
    if (out_witness == nullptr)
        return materialize_store_impl(node_budget, out, cancel_requested, max_root_scratch_nodes,
            out_report, private_read_cache, work, retain_complete_projection);
    // The supplied owner must point to this receipt. A consumer separately
    // checks its exact control block against the live immutable Page baseline.
    if (!receipt_owner || receipt_owner.get() != this) {
        if (out_report != nullptr) {
            *out_report = {};
            out_report->failure = out_report->detail = GpuPaintPageMaterializationFailure::InvalidReceipt;
            out_report->stage = "witness_receipt_owner";
        }
        return false;
    }
    const uint64_t rejection_start = surface_paint_host_memory_thread_rejections();
    const auto reject_witness = [&](GpuPaintPageMaterializationFailure failure, const char* stage) {
        if (out_report != nullptr) {
            *out_report = {};
            out_report->host_rejections = surface_paint_host_memory_thread_rejections() - rejection_start;
            out_report->failure = out_report->detail = failure;
            out_report->stage = stage;
        }
        return false;
    };
    try {
        // Even the empty Store allocates its initial immutable hierarchy.
        // Keep construction inside this noexcept API's allocation boundary.
        SurfacePaintSparseStructuralStore prepared;
        if (!materialize_store_impl(node_budget, prepared, cancel_requested, max_root_scratch_nodes,
                out_report, private_read_cache, work, retain_complete_projection)) return false;
        GpuPaintPageStoreProjectionWitness witness;
        witness.m_receipt = receipt_owner; witness.m_hierarchy = prepared.hierarchy_shared();
        witness.m_source_revision = revision(); witness.m_semantic_identity = page_semantic_identity();
        witness.m_store_identity = prepared.identity(); witness.m_root_count = root_count();
        witness.m_default_state = default_state(); witness.m_sealed = true;
        static_assert(std::is_nothrow_move_assignable_v<SurfacePaintSparseStructuralStore>,
            "Store and provenance publication must not throw between outputs");
        static_assert(std::is_nothrow_move_assignable_v<GpuPaintPageStoreProjectionWitness>,
            "Store and provenance publication must not throw between outputs");
        out = std::move(prepared); *out_witness = std::move(witness);
        return true;
    } catch (const SurfacePaintHostMemoryScopeExceeded&) {
        return reject_witness(GpuPaintPageMaterializationFailure::HostMemory, "witness_scope_budget");
    } catch (const std::bad_alloc&) {
        return reject_witness(surface_paint_host_memory_thread_rejections() != rejection_start ?
            GpuPaintPageMaterializationFailure::HostMemory : GpuPaintPageMaterializationFailure::Allocation,
            "witness_allocation");
    } catch (...) {
        return reject_witness(GpuPaintPageMaterializationFailure::Exception, "witness_exception");
    }
}

bool GpuPaintCanonicalPageReceipt::materialize_store_impl(size_t node_budget,
    SurfacePaintSparseStructuralStore& out, const std::atomic<bool>* cancel_requested,
    size_t max_root_scratch_nodes, GpuPaintPageMaterializationReport* out_report,
    bool private_read_cache, const SurfacePaintBackgroundWorkControl* work,
    bool retain_complete_projection) const noexcept
{
    using F = GpuPaintPageMaterializationFailure;
    GpuPaintPageMaterializationReport report;
    const uint64_t rejection_start = surface_paint_host_memory_thread_rejections();
    struct PublishReport {
        GpuPaintPageMaterializationReport& report;
        GpuPaintPageMaterializationReport* output;
        uint64_t rejections;
        ~PublishReport() {
            report.host_rejections = surface_paint_host_memory_thread_rejections() - rejections;
            report.detail = report.failure;
            // Lazy Archive/Store adapters may catch an allocation failure and
            // return false. The thread-local delta still identifies admission
            // failure; unrelated worker allocations cannot contaminate it.
            if (report.host_rejections && report.failure != F::None && report.failure != F::Cancelled)
                report.failure = F::HostMemory;
            if (output) *output = report;
        }
    } publish{report, out_report, rejection_start};
    const auto reject = [&](F failure) { return reject_page_materialization(&report, failure); };
    const auto cancelled = [&] { return cancel_requested && cancel_requested->load(std::memory_order_relaxed); };
    try {
        if (cancelled()) return reject(F::Cancelled);
        if (!valid() || !m_archive || !m_page_semantic_identity.valid()) return reject(F::InvalidReceipt);
        if (!node_budget) return reject(F::NodeBudget);
        const auto root_cache = m_archive->canonical_source ?
            m_archive->canonical_source->root_projection_cache() : nullptr;
        CaptureRootCacheStats capture_root_cache{root_cache, report};
        const auto projection_start = std::chrono::steady_clock::now();
        // A completed immutable receipt may be consumed repeatedly by close,
        // prewarm and history readers. Reuse only the exact proved hierarchy;
        // the revision/identity remain bound by this receipt and budget check.
        const auto projection_cache = m_projection_cache;
        if (!projection_cache) return reject(F::InvalidReceipt);
        {
            std::lock_guard<std::mutex> cache_lock(projection_cache->mutex);
            const bool identity_match = m_compatibility_identity_available ?
                projection_cache->identity == m_identity :
                projection_cache->page_identity == m_page_semantic_identity;
            if (projection_cache->hierarchy && identity_match &&
                projection_cache->revision == m_revision &&
                m_identity.explicit_node_count <= node_budget) {
                const auto status = SurfacePaintSparseStructuralStore::build_shared_verified(
                    m_revision, node_budget, projection_cache->hierarchy,
                    projection_cache->identity, out);
                if (status == SurfacePaintSparseStructuralStoreStatus::Applied) {
                    report.semantic_verified = true;
                    report.canonical_projection_fused = true;
                    report.projection_cache_reused = true;
                    report.stage = "cache_reused";
                    if (out_report) *out_report = report;
                    return true;
                }
            }
        }
        // PageSemantic V2 counts one default root for every facet. The
        // compatibility snapshot omits those implicit roots, and the archive
        // table contains only roots that have an explicit record. Subtracting
        // root_count therefore undercounts whenever the archive is sparse:
        // count the exact non-default root digests instead. The folded pass
        // below remains authoritative and will reject any digest mismatch.
        uint64_t explicit_node_count = 0u;
        for (size_t root_index = 0u;
             root_index < m_archive->roots.size(); ++root_index) {
            if ((root_index & 4095u) == 0u &&
                ((work && !work->wait(cancel_requested)) || cancelled())) return reject(F::Cancelled);
            const auto& root = m_archive->roots[root_index];
            if (root.facet >= m_root_count || !root.logical_digest.valid())
                return reject(F::RootDigest);
            if (root.logical_digest ==
                    default_root_digest(root.facet, m_default_state))
                continue;
            if (root.logical_digest.explicit_node_count >
                    std::numeric_limits<uint64_t>::max() -
                        explicit_node_count)
                return reject(F::NodeBudget);
            explicit_node_count += root.logical_digest.explicit_node_count;
        }
        if (explicit_node_count > node_budget)
            return reject(F::NodeBudget);
        SurfacePaintSparseStructuralSnapshotBuilder fused_snapshot;
        if (!fused_snapshot.begin(m_default_state, explicit_node_count))
            return reject(F::SemanticBuild);
        // The reset factory sealed a completely empty archive. Its consumer
        // is an empty hierarchy too; do not visit every discarded source root.
        if (m_provenance != GpuPaintCanonicalPageReceiptProvenance::UniformReset) {
            report.stage = "semantic_begin";
            GpuPaintPageSemanticChunkTreeBuilder semantic;
            if (!semantic.begin_default(m_root_count, static_cast<uint32_t>(m_default_state)))
                return reject(F::SemanticBuild);
            SurfacePaintHostVector<FoldedArchiveNode> scratch;
            // Speculation must not evict allocations made before its TLS scope
            // or leave temporary encoded blocks in the shared foreground cache.
            std::optional<GpuPaintArchiveReadCursor> private_reader;
            if (private_read_cache) {
                const bool cold = std::any_of(m_archive->cold_blocks.begin(), m_archive->cold_blocks.end(),
                    [](const auto& block) { return bool(block); });
                const uint32_t preferred = cold ? GpuPaintArchiveReadCursor::compact_cached_blocks :
                    GpuPaintArchiveReadCursor::cached_blocks;
                const uint64_t output_minimum = gpu_paint_page_projection_minimum_bytes(
                    m_page_semantic_identity.logical_node_count, m_root_count);
                private_reader.emplace(*m_archive,
                    GpuPaintArchiveReadCursor::select_cache_blocks(preferred, output_minimum));
                if (cold) private_reader->enable_cold_read_diagnostics();
            }
            struct CaptureReaderStats {
                const std::optional<GpuPaintArchiveReadCursor>& reader;
                GpuPaintPageMaterializationReport& report;
                ~CaptureReaderStats() {
                    if (!reader) return;
                    const auto& stats = reader->stats();
                    report.private_reader_used = true;
                    report.reader_cache_limit_bytes = reader->cache_limit_bytes();
                    report.reader_cache_peak_bytes = stats.cache_peak_bytes;
                    report.reader_materialized_pages = stats.materialized_pages;
                    report.reader_encoded_blocks = stats.encoded_blocks;
                    report.reader_encode_us = stats.encode_us;
                    report.reader_cold_blocks = stats.cold_blocks;
                    report.reader_cold_read_bytes = stats.cold_read_bytes;
                    report.reader_cold_read_us = stats.cold_read_us;
                    report.reader_cold_cached_pages = stats.cold_cached_pages;
                    report.reader_cold_unique_blocks = stats.cold_unique_blocks;
                    report.reader_cold_reload_blocks = stats.cold_reload_blocks;
                    report.reader_cold_unique_read_bytes = stats.cold_unique_read_bytes;
                    report.reader_cold_reload_read_bytes = stats.cold_reload_read_bytes;
                    report.reader_cold_read_diagnostic_bytes = stats.cold_read_diagnostic_bytes;
                    report.reader_cold_read_diagnostics_complete = stats.cold_read_diagnostics_complete;
                    report.reader_cache_selected_blocks = reader->cache_blocks();
                    report.reader_cache_allocated_blocks = stats.cache_allocated_blocks;
                    report.reader_cache_admission_fallbacks = stats.cache_admission_fallbacks;
                    report.reader_cache_misses = stats.cache_misses;
                    report.reader_cache_evictions = stats.cache_evictions;
                    report.reader_failed_blocks = stats.failed_blocks;
                    report.reader_memory_denied_blocks = stats.memory_denied_blocks;
                    report.reader_allocation_failed_blocks = stats.allocation_failed_blocks;
                }
            } capture_reader{private_reader, report};
            for (uint32_t facet = 0u; facet < m_root_count; ++facet) {
                report.facet = facet;
                if ((facet & 4095u) == 0u &&
                    ((work && !work->wait(cancel_requested)) || cancelled())) return reject(F::Cancelled);
                const auto* root = m_archive->root(facet);
                if (!root) continue; // Absent archive roots have the receipt's default state.
                GpuPaintCanonicalRootDigest digest;
                uint32_t kind = 0u, state = UINT32_MAX;
                report.stage = "archive_root";
                if (!project_root_with_cache(*m_archive, *root, scratch, digest, kind, state,
                        root_cache, cancel_requested, max_root_scratch_nodes, report,
                        private_reader ? &*private_reader : nullptr, work)) return false;
                if (digest != root->logical_digest) return reject(F::RootDigest);
                report.stage = "semantic_root";
                if (!semantic.replace_root(facet, default_root_digest(facet, m_default_state), digest))
                    return reject(F::SemanticBuild);
                if (kind == 1u && state == static_cast<uint32_t>(m_default_state)) continue;
                report.stage = "snapshot_append";
                if (scratch.size() > node_budget - std::min(node_budget, fused_snapshot.size()))
                    return reject(F::NodeBudget);
                size_t appended = 0u;
                for (const auto& folded : scratch) {
                    if ((appended++ & 4095u) == 0u &&
                        ((work && !work->wait(cancel_requested)) || cancelled())) return reject(F::Cancelled);
                    SurfacePaintHierarchyNodeSnapshot node;
                    node.key = surface_paint_root_cell_key(facet);
                    node.key.level = folded.level; node.key.child_path = folded.child_path;
                    node.subdivision = gpu_paint_sparse_subdivision(folded.kind);
                    node.kind = (folded.kind & 7u) == 3u ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform;
                    node.state = static_cast<SurfacePaintState>(folded.state);
                    if (!fused_snapshot.append(node)) return reject(F::InvalidSnapshot);
                }
                report.completed_nodes = fused_snapshot.size();
            }
            report.stage = "semantic_finish";
            const auto proof = semantic.finish();
            if (cancelled()) return reject(F::Cancelled);
            if (!proof) return reject(F::SemanticBuild);
            if (proof->identity != m_page_semantic_identity) return reject(F::SemanticIdentity);
        }
        report.root_projection_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - projection_start).count());
        report.semantic_verified = true;
        if (cancelled()) return reject(F::Cancelled);
        report.stage = "snapshot_validate";
        const auto validation_start = std::chrono::steady_clock::now();
        SurfacePaintSparseStructuralSnapshotReceipt validated;
        if (!fused_snapshot.finish(validated)) return reject(F::InvalidSnapshot);
        report.snapshot_validation_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - validation_start).count());
        report.canonical_projection_fused = true;
        if (cancelled()) return reject(F::Cancelled);
        if (m_compatibility_identity_available && validated.identity() != m_identity)
            return reject(F::CompatibilityIdentity);
        report.stage = "store_build";
        const auto store_start = std::chrono::steady_clock::now();
        SurfacePaintSparseStructuralStore candidate;
        if (SurfacePaintSparseStructuralStore::build_shared_verified(m_revision, node_budget,
                validated.hierarchy_shared(), validated.identity(), candidate) !=
                SurfacePaintSparseStructuralStoreStatus::Applied) return reject(F::StoreBuild);
        report.store_build_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - store_start).count());
        if (cancelled()) return reject(F::Cancelled);
        out = std::move(candidate);
        if (retain_complete_projection) {
            std::lock_guard<std::mutex> cache_lock(projection_cache->mutex);
            projection_cache->hierarchy = validated.hierarchy_shared();
            projection_cache->identity = validated.identity();
            projection_cache->page_identity = m_page_semantic_identity;
            projection_cache->revision = m_revision;
        }
        report.stage = "complete";
        return true;
    } catch (const SurfacePaintHostMemoryExceeded&) { return reject(F::HostMemory); }
      catch (const std::bad_alloc&) { return reject(F::Allocation); }
      catch (...) { return reject(F::Exception); }
}

bool GpuPaintCanonicalPageReceipt::valid() const noexcept
{
    if (m_provenance == GpuPaintCanonicalPageReceiptProvenance::UniformReset) {
        return m_version == kGpuPaintCanonicalPageReceiptVersion &&
            m_authority_operation == GpuPaintCanonicalPageAuthorityOperation::ClearAll &&
            m_page_evidence_complete && !m_compatibility_identity_available &&
            m_default_state == SurfacePaintState::Unpainted && m_root_count != 0u &&
            m_predecessor_page_semantic_identity.valid() &&
            m_predecessor_page_semantic_identity.root_count == m_root_count &&
            m_page_semantic_identity != m_predecessor_page_semantic_identity &&
            m_archive && m_archive->canonical_source &&
            m_archive->source_root_count == m_root_count &&
            m_archive->canonical_source->matches_implicit_default(
                m_root_count, m_default_state, m_page_semantic_identity) &&
            m_archive->canonical_replaced_roots.empty() &&
            page_semantic_tree_matches(m_page_semantic_tree, m_root_count, m_default_state) &&
            m_archive->page_semantic_tree == m_page_semantic_tree &&
            m_page_semantic_identity == m_page_semantic_tree->identity &&
            m_revision.mesh_revision != 0u && m_revision.domain_revision != 0u &&
            m_revision.stroke_id != 0u &&
            m_base_commit_revision != std::numeric_limits<uint64_t>::max() &&
            m_revision.commit_revision == m_base_commit_revision + 1u;
    }
    // A reset is qualified only by its dedicated immutable-default factory.
    if (m_authority_operation == GpuPaintCanonicalPageAuthorityOperation::ClearAll)
        return false;
    const bool terminal_candidate = m_provenance ==
        GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate;
    const bool implicit_default_origin = m_archive != nullptr &&
        m_archive->canonical_source != nullptr &&
        m_archive->canonical_source->matches_implicit_default(
            m_root_count, m_default_state,
            m_archive->canonical_source->page_semantic_identity());
    const bool candidate_receipt_optional = terminal_candidate &&
        implicit_default_origin;
    if (m_version != kGpuPaintCanonicalPageReceiptVersion ||
        m_archive == nullptr ||
        (!m_store_receipt.valid() && !candidate_receipt_optional) ||
        m_root_count == 0u ||
        m_archive->source_root_count != m_root_count ||
        m_archive->canonical_source == nullptr ||
        (m_store_receipt.valid() &&
         m_store_receipt.snapshot().default_state != m_default_state) ||
        !page_semantic_tree_matches(
            m_page_semantic_tree, m_root_count, m_default_state) ||
        m_archive->page_semantic_tree.get() !=
            m_page_semantic_tree.get() ||
        m_page_semantic_identity != m_page_semantic_tree->identity)
        return false;
    const bool compatibility_identity_valid =
        !m_compatibility_identity_available ||
        (m_identity.identity_version ==
             kSurfacePaintSparseStructuralHashVersion &&
         m_identity.visible_hash != 0u &&
         m_identity.structure_hash != 0u);
    if (!compatibility_identity_valid) return false;
    if (m_provenance ==
        GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection)
        return m_compatibility_identity_available &&
            m_store_receipt.identity() == m_identity &&
            m_archive->canonical_source->matches_archive(*m_archive);
    const bool terminal_shadow = m_provenance ==
        GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingShadow;
    if (terminal_shadow || terminal_candidate) {
        const bool receipt_binding_valid = terminal_shadow ?
            (m_compatibility_identity_available &&
             m_store_receipt.identity() == m_identity) :
            (m_store_receipt.valid() ?
                 m_store_receipt.identity() == m_baseline_identity :
                 implicit_default_origin);
        const bool evidence_valid = terminal_shadow ?
            (m_shadow_evidence_complete && m_page_evidence_complete) :
            (m_page_evidence_complete && !m_shadow_evidence_complete);
        const bool legacy_tree_valid =
            !m_compatibility_identity_available ||
            (m_root_digest_tree.valid() &&
             m_root_digest_tree.root_count == m_root_count);
        const auto& source_receipt =
            m_archive->canonical_source->receipt();
        const bool legacy_baseline_bound =
            m_baseline_identity.identity_version ==
                kSurfacePaintSparseStructuralHashVersion &&
            source_receipt.valid() &&
            source_receipt.identity() == m_baseline_identity;
        const bool page_only_baseline_bound =
            !source_receipt.valid() && implicit_default_origin;
        const bool candidate_predecessor_bound = !terminal_candidate ||
            (m_predecessor_page_semantic_identity.valid() &&
             m_predecessor_page_semantic_identity.root_count == m_root_count &&
             m_predecessor_page_semantic_identity.default_state ==
                 static_cast<uint32_t>(m_default_state) &&
             m_page_semantic_identity !=
                 m_predecessor_page_semantic_identity);
        return receipt_binding_valid && evidence_valid &&
            m_working_update_serial != 0u &&
            legacy_tree_valid &&
            m_revision.mesh_revision != 0u &&
            m_revision.domain_revision != 0u &&
            m_revision.stroke_id != 0u &&
            m_base_commit_revision != std::numeric_limits<uint64_t>::max() &&
            m_revision.commit_revision == m_base_commit_revision + 1u &&
            (legacy_baseline_bound || page_only_baseline_bound) &&
            m_archive->canonical_source->page_semantic_identity().valid() &&
            candidate_predecessor_bound;
    }
    return false;
}

bool GpuPaintCanonicalPageReceipt::rebind_cold_archive(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    GpuPaintCanonicalPageReceipt& out) const noexcept
{
    try {
        if (!archive || !valid() || !archive->verified_exact_cold_rebind_of(m_archive) ||
            archive->cold_origin.lock() != m_archive ||
            archive->source_root_count != m_root_count ||
            archive->canonical_source == nullptr ||
            archive->page_semantic_tree != m_page_semantic_tree ||
            !archive->page_semantic_tree ||
            archive->page_semantic_tree->identity != m_page_semantic_identity ||
            archive->canonical_source != m_archive->canonical_source)
            return false;
        GpuPaintCanonicalPageReceipt rebound(*this);
        rebound.m_archive = archive;
        if (!rebound.valid())
            return false;
        out = std::move(rebound);
        return true;
    } catch (...) {
        return false;
    }
}

bool GpuPaintCanonicalPageReceipt::matches(
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint32_t root_count,
    SurfacePaintState default_state) const noexcept
{
    return m_compatibility_identity_available && valid() &&
        m_revision == revision && m_identity == identity &&
        m_root_count == root_count && m_default_state == default_state;
}

bool GpuPaintCanonicalPageReceipt::matches_page_semantic(
    const SurfacePaintRevision& revision,
    const GpuPaintPageSemanticIdentityV2& identity,
    uint32_t root_count,
    SurfacePaintState default_state) const noexcept
{
    return valid() && m_revision == revision &&
        m_page_semantic_identity == identity &&
        m_root_count == root_count && m_default_state == default_state;
}

} // namespace Slic3r::GUI
