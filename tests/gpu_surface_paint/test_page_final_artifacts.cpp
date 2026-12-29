#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalRootProjectionCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/PageCompatibilityArtifacts.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include <algorithm>
#include <array>
#include <vector>
#include <chrono>
#include <iostream>
#include <future>
#include <string>
#include <stdexcept>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
using Result = SurfacePaintCompatibilityResult;
void check(bool value, const char* text) { if (!value) throw std::runtime_error(text); }
GpuPaintArchiveNode uniform(uint32_t state) { return {state, 1u, UINT32_MAX, 0u}; }
GpuPaintArchiveNode branch(uint32_t slot) { return {255u, 3u, slot, 7u}; }
void tree(GpuPaintArchiveInput& input, uint32_t source, uint32_t facet, uint32_t depth, uint32_t color = 1u)
{
    uint32_t leaves = 1u;
    for (uint32_t i = 0u; i < depth; ++i) leaves *= 4u;
    const auto begin = uint32_t(input.pages.size());
    input.facets.push_back(facet); input.roots.push_back(branch(source + begin));
    input.pages.resize(begin + (leaves - 1u) / 3u);
    uint32_t level_begin = 0u, level_count = 1u;
    for (uint32_t level = 0u; level < depth; ++level) {
        const auto next_begin = level_begin + level_count;
        for (uint32_t path = 0u; path < level_count; ++path) {
            auto& page = input.pages[begin + level_begin + path];
            page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
            for (uint32_t child = 0u; child < 4u; ++child) {
                const auto node = level + 1u == depth ? uniform(color + (child & 1u)) :
                    branch(source + begin + next_begin + path * 4u + child);
                std::copy(node.begin(), node.end(), page.begin() + child * 4u);
            }
        }
        level_begin = next_begin; level_count *= 4u;
    }
}
GpuPaintCanonicalPageReceipt receipt(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const GpuPaintPageSemanticIdentityV2& predecessor, uint64_t revision)
{
    GpuPaintCanonicalPageReceipt result;
    check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,
        {1u, 1u, revision, revision - 1u}, archive->source_root_count, SurfacePaintState::Unpainted,
        revision - 1u, revision - 1u, predecessor, GpuPaintCanonicalPageAuthorityOperation::Brush,
        result) == GpuPaintTerminalPageCandidateStatus::Prepared, "Page receipt fixture");
    return result;
}
void oracle(const GpuPaintCanonicalPageReceipt& page, const SurfacePaintCompatibilityEncodedReceipt& encoded,
    const SurfacePaintSparseStructuralIdentity& identity)
{
    const auto started = std::chrono::steady_clock::now();
    SurfacePaintSparseStructuralStore store;
    GpuPaintPageMaterializationReport report;
    check(page.materialize_store(200000u, store, nullptr, 200000u, &report, true, nullptr, false), "old Store oracle");
    check(store.identity() == identity, "direct Page exact Store identity differs");
    const auto projected = std::chrono::steady_clock::now();
    SurfacePaintCompatibilityBuildReport validation;
    check(surface_paint_validate_compatibility_encoded_receipt(store.snapshot_receipt().snapshot(), encoded,
        validation) == Result::Success, "direct Page legacy bits differ from independent oracle");
    const auto finished = std::chrono::steady_clock::now();
    std::cout << "BENCH old_store nodes=" << identity.explicit_node_count
        << " projection_us=" << std::chrono::duration_cast<std::chrono::microseconds>(projected - started).count()
        << " independent_reference_validation_us=" << std::chrono::duration_cast<std::chrono::microseconds>(finished - projected).count()
        << " snapshot_payload_capacity_lower=" << store.snapshot_receipt().snapshot().nodes.size() * sizeof(SurfacePaintHierarchyNodeSnapshot)
        << '\n';
}
// Opt-in CPU benchmark of the actual Archive -> folded root production path.
// Every sample retires optional folded/packed artifacts before measuring. The
// reference is independently checked through the existing Store/legacy oracle;
// timed calls must preserve the exact sealed bits, proof and canonical identity.
// This mode is intentionally independent of any proposed borrowed-page API so
// the identical test can capture native Before and After on real production code.
void raw_page_projection_benchmark()
{
    constexpr uint32_t facets = 2u, depth = 8u;
    constexpr uint64_t logical_nodes = 87381u, physical_pages = 21845u;
    constexpr unsigned samples = 15u, repetitions = 16u;
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    check(bool(origin), "projection benchmark origin");
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 0u, depth);
    auto raw = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    check(bool(raw) && raw->root(0u) &&
        raw->root(0u)->logical_digest.explicit_node_count == logical_nodes,
        "projection benchmark must retain its complete 87k-node root");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold) && cold.size() == 1u,
        "projection benchmark production cold migration");
    check(raw->blocks.size() >= 3u && raw->blocks.front() &&
        !cold.front()->blocks.front() && cold.front()->cold_blocks.front(),
        "projection benchmark must exercise real cold provider blocks");
    // Same immutable addresses/bytes, with only the root's raw block retained.
    // Descendants in other blocks still take the checked cold/private-LRU path.
    auto mixed = std::make_shared<GpuPaintWorkingPageArchive>(*cold.front());
    mixed->blocks.front() = raw->blocks.front();
    input.pages.clear(); input.pages.shrink_to_fit();
    const auto root_cache = raw->canonical_source->root_projection_cache();
    const auto artifacts = raw->canonical_source->compatibility_artifacts();
    check(bool(root_cache) && bool(artifacts), "projection benchmark optional caches");
    const auto clear_optional = [&] {
        root_cache->clear();
        artifacts->release_for_pressure();
    };
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    GpuPaintPageCompatibilityArtifactOptions options;
    options.retain_artifacts = false;
    options.reader_cache_blocks = GpuPaintArchiveReadCursor::cached_blocks;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> expected;
    SurfacePaintSparseStructuralIdentity expected_identity;
    GpuPaintPageCompatibilityArtifactReport reference_report;
    auto reference = receipt(raw, origin->page_semantic_tree->identity, 2u);
    clear_optional();
    check(reference.materialize_compatibility_data(budget, expected, expected_identity,
        reference_report, nullptr, nullptr, options), "projection benchmark complete reference");
    check(expected && expected->valid() && expected_identity.explicit_node_count == logical_nodes &&
        reference_report.projected_nodes == logical_nodes && !reference_report.artifact_reused_roots,
        "projection benchmark reference reused an optional artifact");
    oracle(reference, *expected, expected_identity);
    const auto expected_proof = expected->proof_hash();
    const auto expected_output_hash = expected->output_hash();
    const auto expected_annotation = expected->annotation_token();
    const auto encoded_limit = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
    const auto hard_limit = surface_paint_host_memory().stats().limit_bytes;
    const std::shared_ptr<const GpuPaintWorkingPageArchive> archives[]{raw, cold.front(), mixed};
    const char* labels[]{"raw", "cold", "mixed"};
    for (unsigned variant = 0u; variant < 3u; ++variant) {
        const auto& archive = archives[variant];
        for (unsigned sample = 0u; sample < samples; ++sample) {
            uint64_t fragment_us = 0u, final_wall_us = 0u, final_projection_us = 0u;
            uint64_t encoding_us = 0u, source_pages = 0u, cold_bytes = 0u;
            uint64_t cold_misses = 0u, cold_evictions = 0u, scratch_peak = 0u;
            // Receipt construction and optional-cache retirement are outside
            // each measured production operation, identically Before/After.
            for (unsigned repeat = 0u; repeat < repetitions; ++repeat) {
                auto fragment = receipt(archive, origin->page_semantic_tree->identity, 2u);
                clear_optional();
                GpuPaintPageMaterializationReport fragment_report;
                const auto fragment_start = std::chrono::steady_clock::now();
                check(fragment.prewarm_root_fragments(0u, 1u, nullptr, 200000u,
                    &fragment_report), "projection benchmark real root fragment");
                fragment_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - fragment_start).count());
                check(fragment_report.failure == GpuPaintPageMaterializationFailure::None &&
                    fragment_report.root_fragment_projected == 1u &&
                    !fragment_report.root_cache_reused_roots &&
                    fragment_report.private_reader_used && !fragment_report.host_rejections,
                    "projection benchmark fragment skipped/reused/failed a root");
                source_pages += fragment_report.reader_materialized_pages;
                if (variant == 0u) check(fragment_report.reader_materialized_pages == physical_pages &&
                    !fragment_report.reader_cold_read_bytes && !fragment_report.reader_cache_allocated_blocks,
                    "raw projection benchmark did not traverse every raw Page");
                else check(fragment_report.reader_cold_read_bytes > 0u,
                    "deferred projection benchmark bypassed the cold provider");
                auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
                clear_optional();
                std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> actual;
                SurfacePaintSparseStructuralIdentity identity;
                GpuPaintPageCompatibilityArtifactReport report;
                const auto final_start = std::chrono::steady_clock::now();
                check(page.materialize_compatibility_data(budget, actual, identity, report,
                    nullptr, nullptr, options), "projection benchmark real final Page producer");
                final_wall_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - final_start).count());
                check(actual && actual->valid() && actual->data() == expected->data() &&
                    actual->proof_hash() == expected_proof && actual->output_hash() == expected_output_hash &&
                    actual->annotation_token() == expected_annotation && identity == expected_identity &&
                    report.complete && report.projected_roots == 1u && report.projected_nodes == logical_nodes &&
                    !report.artifact_reused_roots && !report.artifact_stored_roots &&
                    !report.identity_reused && report.identity_nodes == logical_nodes &&
                    report.scope_valid && !report.scope_rejected_bytes,
                    "projection benchmark changed the legacy stream, proof, identity or full production path");
                final_projection_us += report.page_projection_us;
                encoding_us += report.root_encoding_us;
                cold_bytes += report.reader_cold_read_bytes;
                cold_misses += report.reader_cache_misses;
                cold_evictions += report.reader_cache_evictions;
                scratch_peak = std::max(scratch_peak, report.scratch_peak_bytes);
                check(surface_paint_host_memory().stats().limit_bytes == hard_limit &&
                    SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= 512ull << 20u,
                    "projection benchmark changed a hard memory ceiling");
            }
            std::cout << "PAGE_PROJECTION_BENCH variant=" << labels[variant] << " sample=" << sample
                << " repetitions=" << repetitions << " logical_nodes=" << logical_nodes
                << " physical_pages=" << physical_pages << " fragment_us=" << fragment_us
                << " final_wall_us=" << final_wall_us << " final_projection_us=" << final_projection_us
                << " encoding_us=" << encoding_us << " raw_page_visits=" << source_pages
                << " cold_bytes=" << cold_bytes << " cold_misses=" << cold_misses
                << " cold_evictions=" << cold_evictions << " scratch_peak=" << scratch_peak
                << " proof_hash=" << expected_proof << " output_hash=" << expected_output_hash
                << " annotation_token=" << expected_annotation << '\n';
        }
    }
    clear_optional();
    check(SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == encoded_limit,
        "projection benchmark retained an extra encoded owner");
}

// A reference built from the independent physical input, before Archive remaps
// any address. Only this test uses std::sort; production Page projection must
// match every key/kind/state after immediate recursive uniform folding.
struct NormalizationReference {
    bool uniform = false;
    uint32_t state = UINT32_MAX;
};
NormalizationReference normalization_reference_walk(const GpuPaintArchiveInput& input,
    const GpuPaintArchiveNode& wire, uint32_t facet, uint16_t level, uint64_t path,
    std::vector<SurfacePaintHierarchyNodeSnapshot>& nodes)
{
    const auto begin = nodes.size();
    SurfacePaintHierarchyNodeSnapshot node;
    node.key = {facet, level, path};
    if (wire[1] == 1u) {
        node.state = static_cast<SurfacePaintState>(wire[0]);
        nodes.push_back(node);
        return {true, wire[0]};
    }
    check(wire[1] == 3u && level < 16u && wire[2] >= input.base_page_capacity,
        "normalization reference physical grammar");
    node.kind = SurfacePaintHierarchyNodeKind::Mixed;
    node.state = SurfacePaintState::Invalid;
    nodes.push_back(node);
    const auto& page = input.pages.at(wire[2] - input.base_page_capacity);
    bool all_equal = true;
    uint32_t state = UINT32_MAX;
    for (uint32_t child = 0u; child < 4u; ++child) {
        GpuPaintArchiveNode next{};
        std::copy_n(page.begin() + child * 4u, 4u, next.begin());
        const auto subtree = normalization_reference_walk(input, next, facet, uint16_t(level + 1u),
            path | (uint64_t(child) << (2u * level)), nodes);
        all_equal = all_equal && subtree.uniform && (state == UINT32_MAX || state == subtree.state);
        if (subtree.uniform && state == UINT32_MAX) state = subtree.state;
    }
    if (all_equal) {
        nodes.resize(begin);
        node.kind = SurfacePaintHierarchyNodeKind::Uniform;
        node.state = static_cast<SurfacePaintState>(state);
        nodes.push_back(node);
        return {true, state};
    }
    return {};
}
// A broad depth-5 prefix followed by 79 distinct spines through level 16.
// Every deep level has >128 nodes, crossing 8/16/24/32-bit path boundaries;
// this cannot accidentally exercise only the small-run comparator fallback.
GpuPaintArchiveNode normalization_deep_tree(GpuPaintArchiveInput& input,
    uint16_t level = 0u, uint64_t path = 0u)
{
    if (level == 16u || (level == 5u && path % 13u != 0u))
        return uniform(1u + uint32_t(path & 1u));
    const auto slot = uint32_t(input.pages.size());
    input.pages.emplace_back();
    GpuPaintArchivePage page{};
    page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
    const auto continuing_child = uint32_t((level + (path & 1023u)) & 3u);
    for (uint32_t child = 0u; child < 4u; ++child) {
        const auto next_path = path | (uint64_t(child) << (2u * level));
        const auto next = level < 5u || child == continuing_child ?
            normalization_deep_tree(input, uint16_t(level + 1u), next_path) : uniform(1u + (child & 1u));
        std::copy(next.begin(), next.end(), page.begin() + child * 4u);
    }
    input.pages[slot] = page;
    return branch(input.base_page_capacity + slot);
}
void normalization_property_regression()
{
    constexpr uint32_t facets = 6u;
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    check(bool(origin), "normalization origin");
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    // Deliberately noncanonical physical facet order and multiple archive blocks.
    tree(input, source, 3u, 8u);
    const auto folded_begin = uint32_t(input.pages.size());
    tree(input, source, 4u, 7u);
    const auto folded_end = uint32_t(input.pages.size());
    // Leaves in the root's first quarter all become state 2. This folds an
    // entire depth-6 physical subtree; the other three quarters remain dense.
    uint32_t level_begin = 0u, level_count = 1u;
    for (uint32_t level = 0u; level < 6u; ++level) {
        level_begin += level_count; level_count *= 4u;
    }
    for (uint32_t ordinal = 0u; ordinal < level_count / 4u; ++ordinal) {
        auto& page = input.pages[folded_begin + level_begin + ordinal];
        for (uint32_t child = 0u; child < 4u; ++child) {
            const auto next = uniform(2u);
            std::copy(next.begin(), next.end(), page.begin() + child * 4u);
        }
    }
    check(folded_end > folded_begin && input.pages.size() > kGpuPaintArchivePagesPerBlock,
        "normalization fixture must cross physical archive blocks");
    const auto deep = normalization_deep_tree(input);
    input.facets.push_back(0u); input.roots.push_back(deep);
    const auto omitted_begin = uint32_t(input.pages.size());
    tree(input, source, 1u, 4u);
    // A wholly default physical tree must disappear from canonical snapshots.
    for (size_t i = omitted_begin; i < input.pages.size(); ++i) {
        auto& page = input.pages[i];
        if (page[1] != 1u) continue;
        for (uint32_t child = 0u; child < 4u; ++child) {
            const auto next = uniform(0u);
            std::copy(next.begin(), next.end(), page.begin() + child * 4u);
        }
    }
    input.facets.push_back(2u); input.roots.push_back(uniform(63u));
    std::array<SurfacePaintHierarchySnapshot, facets> roots;
    SurfacePaintHierarchySnapshot expected_snapshot;
    uint64_t largest_physical_nodes = 0u;
    for (size_t i = 0u; i < input.facets.size(); ++i) {
        const auto facet = input.facets[i];
        std::vector<SurfacePaintHierarchyNodeSnapshot> independent_dfs;
        const auto root = normalization_reference_walk(input, input.roots[i], facet, 0u, 0u, independent_dfs);
        if (root.uniform && root.state == 0u) independent_dfs.clear();
        std::sort(independent_dfs.begin(), independent_dfs.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.key < rhs.key; });
        for (const auto& node : independent_dfs) roots[facet].nodes.push_back(node);
        check(surface_paint_hierarchy_snapshot_is_valid(roots[facet]), "independent normalization grammar");
    }
    std::array<uint32_t, 17u> deep_per_level{};
    bool high_path = false;
    for (const auto& node : roots[0].nodes) {
        ++deep_per_level[node.key.level];
        high_path |= node.key.child_path > UINT16_MAX;
    }
    for (uint32_t level = 6u; level <= 16u; ++level)
        check(deep_per_level[level] > 128u, "deep normalization missed a real radix run");
    check(high_path && roots[3].nodes.size() == 87381u && roots[4].nodes.size() > 1024u &&
        roots[4].nodes.size() < 21845u && roots[1].nodes.empty(),
        "normalization dense/deep/recursive-fold/default fixture shape");
    for (const auto& root : roots) for (const auto& node : root.nodes) expected_snapshot.nodes.push_back(node);
    SurfacePaintSparseStructuralIdentity expected_identity;
    check(surface_paint_sparse_structural_identity(expected_snapshot, expected_identity), "independent normalization identity");
    auto raw = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    check(bool(raw), "normalization archive");
    for (size_t root_index = 0u; root_index < raw->roots.size(); ++root_index) {
        const auto& root = raw->roots[root_index];
        uint64_t visits = 0u;
        if (root.blocks) for (const auto& dependency : *root.blocks) visits += dependency.page_visits;
        if ((root.node[1] & 7u) == 3u) largest_physical_nodes = std::max(largest_physical_nodes, visits * 4u + 1u);
    }
    check(largest_physical_nodes == 87381u, "normalization root physical bound");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold) && cold.size() == 1u,
        "normalization real cold migration");
    auto mixed = std::make_shared<GpuPaintWorkingPageArchive>(*cold.front());
    mixed->blocks.front() = raw->blocks.front();
    input = {};
    const auto cache = raw->canonical_source->root_projection_cache();
    const auto artifacts = raw->canonical_source->compatibility_artifacts();
    const auto clear = [&] { cache->clear(); artifacts->release_for_pressure(); };
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> reference_assembler;
    SurfacePaintCompatibilityBuildReport encoding;
    check(SurfacePaintCompatibilityEncodedAssembler::begin(facets, SurfacePaintState::Unpainted, budget,
        512ull << 20u, reference_assembler, encoding) == Result::Success, "normalization reference assembler");
    for (uint32_t facet = 0u; facet < facets; ++facet) {
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
        check(surface_paint_encode_compatibility_root(roots[facet], facets, facet, budget, encoded, encoding) ==
            Result::Success && reference_assembler->append_encoded(*encoded, encoding) == Result::Success,
            "normalization independent sorted root encoding");
    }
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> reference;
    check(reference_assembler->finish(reference, encoding) == Result::Success, "normalization reference seal");
    reference_assembler.reset();
    const auto host_limit = surface_paint_host_memory().stats().limit_bytes;
    const std::shared_ptr<const GpuPaintWorkingPageArchive> archives[]{raw, cold.front(), mixed};
    for (uint32_t variant = 0u; variant < 3u; ++variant) {
        auto page = receipt(archives[variant], origin->page_semantic_tree->identity, 2u);
        clear();
        std::array<bool, facets> seen{};
        bool identical = true;
        GpuPaintRootFragmentPrewarmOptions prewarm;
        // prepare() records these same roots in checkpoint and canonical
        // manifests. Visit both complete schedules, but intentionally skip the
        // duplicate entries instead of accidentally measuring a warm cache hit.
        prewarm.skip_checkpoint_duplicates = true;
        prewarm.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& actual, uint32_t facet, bool) {
            const bool same = facet < facets && actual == roots[facet];
            if (!same && identical) {
                std::cerr << "NORMALIZATION_FIRST_DIFF variant=" << variant << " facet=" << facet
                    << " actual_nodes=" << actual.nodes.size() << " expected_nodes="
                    << (facet < facets ? roots[facet].nodes.size() : 0u) << '\n';
                if (facet < facets) {
                    const auto& expected = roots[facet];
                    for (size_t i = 0u; i < std::min(actual.nodes.size(), expected.nodes.size()); ++i) {
                        const auto& a = actual.nodes[i]; const auto& e = expected.nodes[i];
                        if (a == e) continue;
                        std::cerr << "NORMALIZATION_NODE_DIFF index=" << i << " actual=" << a.key.facet_id << ','
                            << a.key.level << ',' << a.key.child_path << ',' << uint32_t(a.kind) << ',' << uint32_t(a.state)
                            << " expected=" << e.key.facet_id << ',' << e.key.level << ',' << e.key.child_path << ','
                            << uint32_t(e.kind) << ',' << uint32_t(e.state) << '\n';
                        break;
                    }
                }
            }
            identical = identical && same;
            if (facet < facets) seen[facet] = true;
            return identical;
        };
        GpuPaintPageMaterializationReport fragment_report;
        const bool fragments_ready = page.prewarm_root_fragments(0u, 2u * facets, nullptr, 200000u,
            &fragment_report, nullptr, {}, prewarm);
        const bool fragments_match = fragments_ready && identical && seen[0] && seen[2] && seen[3] && seen[4] &&
            !fragment_report.root_cache_reused_roots && fragment_report.failure == GpuPaintPageMaterializationFailure::None &&
            fragment_report.root_fragment_cursor == fragment_report.root_fragment_total;
        if (!fragments_match) {
            std::cerr << "NORMALIZATION_FRAGMENT_FAILURE variant=" << variant << " ready=" << fragments_ready
                << " identical=" << identical << " seen=";
            for (bool value : seen) std::cerr << unsigned(value);
            std::cerr << " failure=" << gpu_paint_page_materialization_failure_name(fragment_report.failure)
                << " detail=" << gpu_paint_page_materialization_failure_name(fragment_report.detail)
                << " stage=" << fragment_report.stage << " facet=" << fragment_report.facet
                << " projected=" << fragment_report.root_fragment_projected
                << " reused=" << fragment_report.root_cache_reused_roots << " visited=" << fragment_report.root_fragment_visited
                << " total=" << fragment_report.root_fragment_total << " skipped=" << fragment_report.root_fragment_skipped
                << " consumer_calls=" << fragment_report.root_fragment_consumer_calls
                << " consumer_succeeded=" << fragment_report.root_fragment_consumer_succeeded << '\n';
        }
        check(fragments_match, "real DFS/fold projection differs from independent numeric std::sort");
        clear();
        GpuPaintPageCompatibilityArtifactOptions options;
        options.retain_artifacts = false; options.reader_cache_blocks = 1u;
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> actual;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        check(page.materialize_compatibility_data(budget, actual, identity, report, nullptr, nullptr, options) &&
            actual->data() == reference->data() && actual->proof_hash() == reference->proof_hash() &&
            actual->output_hash() == reference->output_hash() && actual->annotation_token() == reference->annotation_token() &&
            identity == expected_identity && report.complete && !report.artifact_reused_roots &&
            !report.artifact_stored_roots && report.scope_valid && !report.scope_rejected_bytes &&
            report.scratch_peak_bytes <= 4ull << 20u,
            "normalization changed final bits/proof/identity or bounded scratch");
        constexpr uint64_t stack_reserve = 128ull << 10u;
        const uint64_t node_reserve = sizeof(GpuPaintRootProjectionNode) + sizeof(uint32_t);
        check(report.reader_root_reserve_bytes == largest_physical_nodes * node_reserve + stack_reserve &&
            surface_paint_host_memory().stats().limit_bytes == host_limit &&
            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= 512ull << 20u,
            "normalization enlarged existing 128 KiB root stack reservation or a hard budget");
        if (variant) check(report.reader_cold_read_bytes > 0u, "normalization cold fixture bypassed provider");
        check(surface_paint_validate_compatibility_encoded_receipt(expected_snapshot, *actual, encoding) == Result::Success,
            "normalization final output differs from independent legacy builder");
        // Cancel after the first completed mixed root, while more real roots
        // remain. The private normalized/encoded prefix must never replace a
        // previously sealed output, identity or immutable Page authority.
        const auto* old_output = actual.get();
        const auto old_identity = identity;
        const auto page_identity = page.page_semantic_identity();
        auto cancelled_page = receipt(archives[variant], origin->page_semantic_tree->identity, 2u);
        clear();
        std::atomic<bool> cancelled{false};
        SurfacePaintBackgroundWorkControl work;
        options.progress_interval_us = 0u;
        bool prefix_completed = false;
        options.progress = [&](const auto& progress) {
            if (progress.visited_facets >= 1u && !prefix_completed) {
                prefix_completed = true; work.pause_for_ms(60000u);
                cancelled.store(true, std::memory_order_relaxed);
            }
        };
        check(!cancelled_page.materialize_compatibility_data(budget, actual, identity, report, &cancelled, &work, options) &&
            prefix_completed && report.projected_roots >= 1u && !report.complete && actual.get() == old_output &&
            identity == old_identity && page.page_semantic_identity() == page_identity &&
            (report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) ||
             report.encoding_result == Result::PendingWork), "normalization cancel published a private root prefix");
        work.resume();
        cancelled.store(false, std::memory_order_relaxed);
        options.progress = {};
        clear();
        check(cancelled_page.materialize_compatibility_data(budget, actual, identity, report, &cancelled, &work, options) &&
            actual->data() == reference->data() && actual->proof_hash() == reference->proof_hash() &&
            identity == expected_identity && report.complete && report.scope_valid &&
            report.scratch_peak_bytes <= 4ull << 20u && !report.scope_rejected_bytes,
            "normalization retry retained a partially partitioned private root or corrupt identity prefix");
        std::cout << "PASS normalization property variant=" << variant << " deep_max_level=16 largest_root="
            << largest_physical_nodes << " independent_std_sort=1 recursive_fold=1 stack_reserve=" << stack_reserve << '\n';
    }
    clear();
}

void timing(const char* label, const GpuPaintPageCompatibilityArtifactReport& report)
{
    std::cout << "BENCH " << label << " elapsed_us=" << report.elapsed_us
        << " output_capacity=" << report.output_capacity_bytes << " scratch_peak=" << report.scratch_peak_bytes
        << " cache_process=" << report.artifact_process_bytes << " cold_read_bytes=" << report.reader_cold_read_bytes
        << " projected_roots=" << report.projected_roots << " reused_roots=" << report.artifact_reused_roots
        << " identity_nodes=" << report.identity_nodes << " packed_identity_us=" << report.artifact_identity_us
        << " packed_identity_nodes=" << report.artifact_identity_nodes << " packed_identity_roots=" << report.artifact_identity_roots
        << " packed_identity_scratch=" << report.artifact_identity_scratch_peak_bytes << " full_store_nodes=0 expanded_plan=0\n";
}
#include "test_page_artifact_admission.ipp"

void direct_page_regression()
{
    constexpr uint32_t facets = 13u;
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    check(bool(origin), "default source fixture");
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    // Intentionally unsorted physical roots, including a large root, explicit
    // extended state, implicit defaults and a physically Mixed folded default.
    tree(input, source, 7u, 8u);
    tree(input, source, 0u, 2u);
    input.facets.push_back(3u); input.roots.push_back(uniform(63u));
    input.facets.push_back(4u); input.roots.push_back(uniform(2u));
    const auto default_page = uint32_t(input.pages.size());
    input.facets.push_back(10u); input.roots.push_back(branch(source + default_page));
    GpuPaintArchivePage folded_default{};
    folded_default[16] = UINT32_MAX; folded_default[17] = 7u; folded_default[18] = 3u;
    for (uint32_t child = 0u; child < 4u; ++child) {
        const auto node = uniform(0u);
        std::copy(node.begin(), node.end(), folded_default.begin() + child * 4u);
    }
    input.pages.push_back(folded_default);
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    check(bool(archive), "initial archive fixture");
    auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
    auto budget = SurfacePaintCompatibilityBudget::unlimited();
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> first;
    SurfacePaintSparseStructuralIdentity identity;
    GpuPaintPageCompatibilityArtifactReport report;
    const auto node_bytes = surface_paint_host_memory().stats().by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)];
    check(page.materialize_compatibility_data(budget, first, identity, report), "first direct Page encoding");
    check(first && first->valid() && report.complete && report.visited_facets == facets &&
        report.projected_roots == 3u && report.artifact_stored_roots == 3u && !report.identity_reused &&
        report.scope_valid && report.scratch_peak_bytes <= 24ull << 20 &&
        surface_paint_host_memory().stats().by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)] == node_bytes,
        "direct Page retained a complete CPU hierarchy or exceeded scratch");
    // This root has (4^9-1)/3 = 87,381 logical nodes. The final
    // producer may own folded nodes plus a uint32 child index, but no converted
    // Snapshot. This production-path bound fails the previous double mirror.
    check(report.scratch_peak_bytes <= 32ull * 87381u + 4096u && report.identity_nodes == identity.explicit_node_count,
        "cold Page encoding retained a duplicate root Snapshot or skipped fused legacy identity");
    timing("direct_raw_page", report);
    oracle(page, *first, identity);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> second;
    SurfacePaintSparseStructuralIdentity identity2;
    check(page.materialize_compatibility_data(budget, second, identity2, report) && identity2 == identity &&
        second->data() == first->data() && report.identity_reused && report.identity_nodes == 0u &&
        report.artifact_reused_roots == 3u && report.projected_roots == 0u && report.reader_cold_read_bytes == 0u &&
        report.artifact_identity_roots == 0u && report.artifact_identity_nodes == 0u && report.artifact_decode_us == 0u,
        "same Page final artifacts/identity were rebuilt");
    timing("direct_same_receipt_warm", report);

    GpuPaintArchiveInput update{source + archive->page_capacity(), {4u}, {uniform(3u)}, {}};
    auto changed = GpuPaintWorkingPageArchive::prepare(archive, facets, source, {update});
    check(bool(changed), "cross revision fixture");
    auto changed_page = receipt(changed, archive->page_semantic_tree->identity, 3u);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> third;
    SurfacePaintSparseStructuralIdentity identity3;
    check(changed_page.materialize_compatibility_data(budget, third, identity3, report) &&
        !report.identity_reused && report.artifact_reused_roots == 3u && report.projected_roots == 0u &&
        report.reader_cold_read_bytes == 0u && identity3 != identity && report.identity_nodes == identity3.explicit_node_count &&
        report.artifact_identity_roots == 3u && report.artifact_identity_nodes + 2u == identity3.explicit_node_count &&
        report.artifact_decode_us == 0u && report.artifact_identity_scratch_peak_bytes <= 20u * report.artifact_identity_nodes + 96u,
        "cross revision artifacts require exact same immutable dependencies");
    timing("direct_cross_revision_warm", report);
    oracle(changed_page, *third, identity3);

    GpuPaintArchiveInput recolor; recolor.base_page_capacity = source + changed->page_capacity();
    tree(recolor, recolor.base_page_capacity, 0u, 2u, 3u);
    auto recolored = GpuPaintWorkingPageArchive::prepare(changed, facets, source, {recolor});
    check(bool(recolored), "recolor archive fixture");
    auto recolored_page = receipt(recolored, changed->page_semantic_tree->identity, 4u);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> fourth;
    SurfacePaintSparseStructuralIdentity identity4;
    check(recolored_page.materialize_compatibility_data(budget, fourth, identity4, report) &&
        report.projected_roots == 1u && report.artifact_reused_roots == 2u && identity4 != identity3,
        "changed root incorrectly reused old packed proof");
    oracle(recolored_page, *fourth, identity4);

    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({recolored}, {}, cold) && cold.size() == 1u,
        "real cold migration fixture");
    auto cold_page = receipt(cold.front(), changed->page_semantic_tree->identity, 4u);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> cold_first;
    SurfacePaintSparseStructuralIdentity cold_identity;
    check(cold_page.materialize_compatibility_data(budget, cold_first, cold_identity, report) &&
        cold_identity == identity4 && cold_first->data() == fourth->data() && report.projected_roots == 0u &&
        report.artifact_reused_roots == 3u && report.reader_cold_read_bytes == 0u,
        "verified exact cold migration rebuilt current packed artifacts");
    timing("direct_cold_page", report);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> cold_second;
    check(cold_page.materialize_compatibility_data(budget, cold_second, cold_identity, report) &&
        report.identity_reused && report.artifact_reused_roots == 3u && !report.projected_roots &&
        !report.reader_cold_read_bytes && report.scope_valid,
        "cold rewarm did not produce final-consumable artifacts");
    timing("direct_cold_rewarmed", report);
    oracle(cold_page, *cold_second, cold_identity);

    bool concurrent_ok[2]{};
    const auto concurrent = [&](size_t index) {
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity id;
        GpuPaintPageCompatibilityArtifactReport stats;
        concurrent_ok[index] = cold_page.materialize_compatibility_data(budget, encoded, id, stats) &&
            stats.scope_valid && stats.identity_reused && stats.artifact_reused_roots == 3u &&
            id == cold_identity && encoded->data() == cold_second->data();
    };
    std::thread first_reader(concurrent, 0u), second_reader(concurrent, 1u);
    first_reader.join(); second_reader.join();
    check(concurrent_ok[0] && concurrent_ok[1], "concurrent exact current Page artifact consumption");

    const auto* preserved = cold_second.get();
    const auto preserved_identity = cold_identity;
    std::atomic<bool> cancelled{true};
    check(!cold_page.materialize_compatibility_data(budget, cold_second, cold_identity, report, &cancelled) &&
        report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) &&
        cold_second.get() == preserved && cold_identity == preserved_identity, "cancel replaced a complete candidate");
    cancelled.store(false);
    SurfacePaintBackgroundWorkControl work;
    work.pause_for_ms(2000u);
    std::thread cancel_thread([&] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); cancelled.store(true); });
    const auto start = std::chrono::steady_clock::now();
    const bool paused = cold_page.materialize_compatibility_data(budget, cold_second, cold_identity, report, &cancelled, &work);
    cancel_thread.join(); work.resume();
    check(!paused && report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) &&
        std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500) && report.scope_valid &&
        cold_second.get() == preserved, "paused provider cancellation did not finish promptly");
    cancelled.store(false);
    GpuPaintPageCompatibilityArtifactOptions tiny; tiny.scratch_limit_bytes = 1u;
    // A new exact archive has no whole-value identity seal, so the cached root
    // decoder must request transient Nodes and fail within the one-byte quota.
    auto unsealed = receipt(cold.front(), changed->page_semantic_tree->identity, 4u);
    check(!unsealed.materialize_compatibility_data(budget, cold_second, cold_identity, report, nullptr, nullptr, tiny) &&
        report.scope_valid && cold_second.get() == preserved && report.scope_rejected_bytes > 0u,
        "private scratch rejection was hidden or replaced output");
    GpuPaintPageCompatibilityArtifactOptions limited; limited.max_root_scratch_nodes = 1u;
    check(!unsealed.materialize_compatibility_data(budget, cold_second, cold_identity, report, nullptr, nullptr, limited) &&
        report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::RootScratchLimit) &&
        report.scope_valid && cold_second.get() == preserved, "root scratch rejection was not typed/atomic");
    check(GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes() <= 256ull << 20 &&
        SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= 512ull << 20,
        "packed artifacts escaped process byte ceilings");
    std::cout << "PASS direct Page artifacts nodes=" << identity.explicit_node_count
        << " cache_bytes=" << GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes() << '\n';
}
// Cancel only after a complete root has been encoded and appended. This
// exercises the optional-worker -> mandatory-worker boundary without a timed
// race or a partially consumed root masquerading as an identity prefix.
GpuPaintPageCompatibilityArtifactOptions cancel_after_root(
    uint32_t facet, std::atomic<bool>& cancel, bool& observed)
{
    GpuPaintPageCompatibilityArtifactOptions options;
    options.progress_interval_us = 0u;
    options.progress = [facet, &cancel, &observed](const auto& progress) {
        if (progress.facet == facet && progress.visited_facets == uint64_t(facet) + 1u &&
            (std::string(progress.stage) == "encoded_root_append" ||
             std::string(progress.stage) == "encoded_cached_append")) {
            observed = true;
            cancel.store(true);
        }
    };
    return options;
}
void priority_artifact_preparation_regression()
{
    constexpr uint32_t facets = 8192u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 0u, 5u);     // Existing prefix: 1365 nodes.
    tree(input, source, 3u, 2u);     // A cheap miss before the expensive suffix.
    tree(input, source, 7000u, 6u);  // 5461 nodes, must run first among misses.
    tree(input, source, 7010u, 3u);
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    check(bool(archive), "priority preparation fixture");
    auto reference_page = receipt(archive, origin->page_semantic_tree->identity, 2u);
    GpuPaintPageCompatibilityArtifactOptions no_retention; no_retention.retain_artifacts = false;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    SurfacePaintSparseStructuralIdentity identity;
    GpuPaintPageCompatibilityArtifactReport report;
    check(reference_page.materialize_compatibility_data(budget, encoded, identity, report,
        nullptr, nullptr, no_retention), "priority independent reference");
    const auto expected_data = encoded->data();
    const auto expected_identity = identity;
    const auto* previous = encoded.get();
    auto page = std::make_shared<GpuPaintCanonicalPageReceipt>(receipt(archive,
        origin->page_semantic_tree->identity, 2u));
    GpuPaintCanonicalStoreOwner owner;
    GpuPaintCanonicalStoreShadowReport shadow;
    check(owner.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin, {1u, 1u, 1u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "priority cold owner seed");
    auto retention = owner.preflight_page_publication(page, page->revision(), page->page_semantic_identity());
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        check(owner.publish_terminal_page_transaction(page, page->revision(), page->page_semantic_identity(),
            8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
            owner.commit_page_publication(transaction), "priority cold owner publish");
    }
    std::atomic<bool> cancel{false}; bool observed = false;
    auto prefix_options = cancel_after_root(0u, cancel, observed);
    check(!page->materialize_compatibility_data(budget, encoded, identity, report, &cancel,
        nullptr, prefix_options) && observed && report.identity_checkpoint_nodes == 1365u &&
        report.identity_checkpoint_facets == 1u && encoded.get() == previous,
        "priority fixture did not retain the existing identity/artifact prefix");
    const auto run_priority_until = [&](const GpuPaintCanonicalPageReceipt& current, uint32_t target,
        uint64_t expected_nodes, uint64_t minimum_hits) {
        cancel.store(false); observed = false;
        GpuPaintPageCompatibilityArtifactOptions options;
        options.prioritize_unconverted_roots = true;
        options.progress_interval_us = 0u;
        options.progress = [&](const auto& progress) {
            if (std::string(progress.stage) == "encoded_priority_root_retained" && progress.facet == target) {
                observed = true; cancel.store(true);
            }
        };
        const bool complete = current.materialize_compatibility_data(budget, encoded, identity, report,
            &cancel, nullptr, options);
        std::cout << "BENCH priority target=" << target << " complete=" << complete << " observed=" << observed
            << " failure=" << report.page_failure << " encoding_result=" << unsigned(report.encoding_result)
            << " stage=" << report.stage << " scanned=" << report.priority_scanned_roots
            << " hits=" << report.priority_cache_hits << " misses=" << report.priority_cache_misses
            << " projected=" << report.priority_projected_roots << " nodes=" << report.priority_projected_nodes
            << " admitted=" << report.priority_cache_admitted << " decode_us=" << report.artifact_decode_us
            << " identity_nodes=" << report.identity_nodes << " append_us=" << report.output_append_us << '\n';
        check(!complete && observed && report.scope_valid &&
            report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) &&
            report.priority_scanned_roots == 4u && report.priority_projected_roots == 1u &&
            report.priority_projected_nodes == expected_nodes && report.priority_cache_admitted == 1u &&
            report.priority_cache_hits >= minimum_hits && report.artifact_decode_us == 0u &&
            report.identity_nodes == 0u && report.output_append_us == 0u &&
            encoded.get() == previous && identity == expected_identity &&
            report.scratch_peak_bytes <= 24ull << 20u && !report.priority_complete,
            "priority worker decoded a cached prefix, used facet order, or replaced complete output");
        std::cout << "PASS priority slice facet=" << target << " projected_nodes=" << report.priority_projected_nodes
            << " skipped_decode_nodes=" << report.priority_decode_skipped_nodes
            << " explicit_scanned=" << report.priority_scanned_roots << " implicit_facets=" << facets << '\n';
    };
    run_priority_until(*page, 7000u, 5461u, 1u);
    check(report.priority_decode_skipped_nodes == 1365u && report.identity_checkpoint_nodes == 1365u,
        "priority scheduling mutated the canonical identity checkpoint");
    // The scheduling checkpoint shares the exact receipt/cold-rebind domain.
    // It keeps no Page payload owner and resumes after the completed expensive
    // root, even once every old raw archive owner has retired.
    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    auto completed = std::make_shared<std::promise<void>>(); auto completion = completed->get_future();
    auto preparation = owner.prepare_cold_history(cold_report, [completed] { completed->set_value(); });
    check(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
        owner.poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
        "priority physical cold preparation");
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        check(owner.adopt_cold_history(preparation, transaction, cold_report) && owner.commit_page_publication(transaction),
            "priority exact cold rebind");
    }
    const std::weak_ptr<const GpuPaintWorkingPageArchive> old_archive = archive;
    const auto block = archive->root(7000u)->blocks->front().block;
    const std::weak_ptr<const GpuPaintWorkingPageArchive::Block> old_block = archive->blocks[block];
    const auto retiring = preparation->retirement_slot(); preparation.reset();
    archive.reset(); page.reset(); reference_page = {}; retention = {};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!retiring.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    check(retiring.expired() && old_archive.expired() && old_block.expired(), "priority checkpoint pinned raw input");
    const auto cold = owner.current_page_baseline();
    check(cold.valid() && cold.receipt && cold.archive, "priority current cold baseline");
    run_priority_until(*cold.receipt, 7010u, 85u, 1u);
    cancel.store(false);
    check(cold.receipt->materialize_compatibility_data(budget, encoded, identity, report) &&
        report.priority_scanned_roots == 0u && report.priority_elapsed_us == 0u &&
        report.artifact_reused_roots == 3u && report.projected_roots == 1u &&
        report.identity_prefix_reused_nodes == 1365u &&
        report.artifact_identity_roots == 2u && report.artifact_identity_nodes == 5546u && report.artifact_decode_us == 0u &&
        report.identity_nodes + report.identity_prefix_reused_nodes == identity.explicit_node_count &&
        encoded->data() == expected_data && identity == expected_identity && report.scope_valid,
        "priority order changed mandatory final encoding or exact Store identity");
    oracle(*cold.receipt, *encoded, identity);
    // Across a state edit, the source cache's cursor is a hint only. Neither
    // scheduling completion nor the old same-count root can authorize reuse.
    GpuPaintArchiveInput recolor; recolor.base_page_capacity = source + cold.archive->page_capacity();
    tree(recolor, recolor.base_page_capacity, 7000u, 6u, 3u);
    const auto changed = GpuPaintWorkingPageArchive::prepare(cold.archive, facets, source, {recolor});
    check(bool(changed), "priority cross-revision edit");
    auto changed_page = receipt(changed, cold.archive->page_semantic_tree->identity, 3u);
    previous = encoded.get();
    run_priority_until(changed_page, 7000u, 5461u, 3u);
    check(report.identity_prefix_reused_nodes == 0u && report.identity_checkpoint_nodes == 0u,
        "new immutable revision inherited a priority/identity checkpoint proof");
    cancel.store(false);
    GpuPaintPageCompatibilityArtifactOptions ordered_optional;
    ordered_optional.prioritize_unconverted_roots = true;
    check(changed_page.materialize_compatibility_data(budget, encoded, identity, report,
        nullptr, nullptr, ordered_optional) && report.priority_complete &&
        report.priority_projected_roots == 0u && report.projected_roots == 0u &&
        identity != expected_identity && identity.explicit_node_count == expected_identity.explicit_node_count,
        "optional preparation could not finish ordered output after a priority slice");
    oracle(changed_page, *encoded, identity);
    auto undo_branch = receipt(cold.archive, origin->page_semantic_tree->identity, 2u);
    check(undo_branch.materialize_compatibility_data(budget, encoded, identity, report) &&
        report.identity_prefix_reused_nodes == 0u && !report.identity_reused &&
        report.projected_roots == 1u && encoded->data() == expected_data && identity == expected_identity,
        "priority hint authorized changed cached bytes on a new Undo branch");
    oracle(undo_branch, *encoded, identity);
    std::cout << "PASS priority cold/resume/state/Undo mandatory_reference_equal=1\n";
}
void identity_checkpoint_regression()
{
    constexpr uint32_t facets = 5013u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 2u, 5u); tree(input, source, 7u, 6u); tree(input, source, 5000u, 2u);
    input.facets.push_back(4u); input.roots.push_back(uniform(63u));
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    check(bool(archive), "identity checkpoint fixture");
    // Produce the independent previous complete output through another private
    // receipt domain, without populating the optional artifact cache.
    auto reference_page = receipt(archive, origin->page_semantic_tree->identity, 2u);
    GpuPaintPageCompatibilityArtifactOptions no_retention; no_retention.retain_artifacts = false;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    SurfacePaintSparseStructuralIdentity identity;
    GpuPaintPageCompatibilityArtifactReport report;
    check(reference_page.materialize_compatibility_data(budget, encoded, identity, report,
        nullptr, nullptr, no_retention), "identity checkpoint previous complete output");
    const auto expected_data = encoded->data();
    const auto expected_identity = identity;
    const auto* previous = encoded.get();
    auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
    std::atomic<bool> cancel{false}; bool observed = false;
    auto options = cancel_after_root(2u, cancel, observed);
    check(!page.materialize_compatibility_data(budget, encoded, identity, report, &cancel, nullptr, options) &&
        observed && (report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) ||
            report.encoding_result == Result::PendingWork) &&
        report.scope_valid && report.identity_checkpoint_nodes > 0u && report.identity_checkpoint_facets == 3u &&
        encoded.get() == previous && identity == expected_identity,
        "complete-root cancellation failed to retain an atomic identity checkpoint");
    const auto prefix = report.identity_checkpoint_nodes;
    cancel.store(false);
    // The next mixed root is larger than this node ceiling. Its source identity
    // may have been visited, but failed root encoding must not commit that hash
    // suffix as a resumable checkpoint.
    auto root_failure_budget = budget; root_failure_budget.max_nodes = prefix + 1u;
    check(!page.materialize_compatibility_data(root_failure_budget, encoded, identity, report) &&
        report.identity_prefix_reused_nodes == prefix && report.identity_nodes > 0u &&
        report.identity_checkpoint_nodes == prefix && report.identity_checkpoint_facets == 3u &&
        encoded.get() == previous && identity == expected_identity && report.scope_valid,
        "failed root encoding committed a partial identity suffix or replaced complete output");
    check(page.materialize_compatibility_data(budget, encoded, identity, report) &&
        !report.identity_reused && report.identity_prefix_reused_nodes == prefix &&
        report.identity_prefix_reused_facets == 3u &&
        report.identity_nodes + report.identity_prefix_reused_nodes == identity.explicit_node_count &&
        report.artifact_reused_roots == 1u && report.projected_roots == 2u &&
        identity == expected_identity && encoded->data() == expected_data && report.scope_valid,
        "same immutable Page did not resume the exact completed-root identity prefix");
    oracle(page, *encoded, identity);
    timing("identity_checkpoint_resume", report);
    check(page.materialize_compatibility_data(budget, encoded, identity, report) &&
        report.identity_reused && report.identity_nodes == 0u && encoded->data() == expected_data,
        "completed prefix was not replaced by an exact whole-value identity seal");
    // An independent factory call, even for the same Archive, is deliberately
    // outside the original receipt's private checkpoint domain.
    auto independent = receipt(archive, origin->page_semantic_tree->identity, 2u);
    check(independent.materialize_compatibility_data(budget, encoded, identity, report) &&
        !report.identity_reused && report.identity_prefix_reused_nodes == 0u &&
        report.identity_nodes == expected_identity.explicit_node_count && identity == expected_identity &&
        report.artifact_identity_roots == 3u && report.artifact_identity_nodes + 1u == identity.explicit_node_count &&
        report.artifact_decode_us == 0u,
        "an independent receipt inherited another private identity checkpoint or rebuilt cached Snapshot");
    // Changing a state leaves the count unchanged; changing a mixed root shape
    // changes the count. Neither may inherit the predecessor's prefix or seal.
    GpuPaintArchiveInput recolor{source + archive->page_capacity(), {4u}, {uniform(2u)}, {}};
    auto changed = GpuPaintWorkingPageArchive::prepare(archive, facets, source, {recolor});
    auto changed_page = receipt(changed, archive->page_semantic_tree->identity, 3u);
    check(changed_page.materialize_compatibility_data(budget, encoded, identity, report) &&
        !report.identity_reused && report.identity_prefix_reused_nodes == 0u &&
        identity.explicit_node_count == expected_identity.explicit_node_count && identity != expected_identity &&
        report.identity_nodes == identity.explicit_node_count, "same-count state edit inherited old identity proof");
    oracle(changed_page, *encoded, identity);
    // A diagnostic shadow can be valid while its complete comparison found a
    // same-count state mismatch. Its target Store identity grants no shortcut.
    SurfacePaintSparseStructuralStore target_store;
    GpuPaintPageMaterializationReport projection;
    check(reference_page.materialize_store(200000u, target_store, nullptr, 200000u, &projection,
        true, nullptr, false), "noncanonical shadow target Store fixture");
    GpuPaintCanonicalPageReceipt shadow;
    check(GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(changed, target_store.snapshot_receipt(),
        {1u, 1u, 3u, 2u}, target_store.identity(), facets, SurfacePaintState::Unpainted, 2u, 1u,
        GpuPaintCanonicalPageAuthorityOperation::Brush, shadow) && shadow.valid() &&
        !shadow.canonical_shadow_matches_store(), "same-count noncanonical shadow fixture");
    const auto* before_shadow = encoded.get(); const auto before_shadow_identity = identity;
    check(!shadow.materialize_compatibility_data(budget, encoded, identity, report) && !report.identity_reused &&
        report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::CompatibilityIdentity) &&
        report.identity_nodes == expected_identity.explicit_node_count &&
        encoded.get() == before_shadow && identity == before_shadow_identity && report.scope_valid,
        "noncanonical terminal shadow trusted a same-count target identity or replaced complete output");
    GpuPaintArchiveInput reshape; reshape.base_page_capacity = source + changed->page_capacity();
    tree(reshape, reshape.base_page_capacity, 7u, 3u, 3u);
    auto reshaped = GpuPaintWorkingPageArchive::prepare(changed, facets, source, {reshape});
    auto reshaped_page = receipt(reshaped, changed->page_semantic_tree->identity, 4u);
    check(reshaped_page.materialize_compatibility_data(budget, encoded, identity, report) &&
        !report.identity_reused && report.identity_prefix_reused_nodes == 0u &&
        identity.explicit_node_count != expected_identity.explicit_node_count &&
        report.identity_nodes == identity.explicit_node_count, "changed-count root inherited old identity prefix");
    oracle(reshaped_page, *encoded, identity);
    auto undo_branch = receipt(archive, origin->page_semantic_tree->identity, 2u);
    check(undo_branch.materialize_compatibility_data(budget, encoded, identity, report) &&
        !report.identity_reused && report.identity_prefix_reused_nodes == 0u &&
        identity == expected_identity && encoded->data() == expected_data,
        "new Undo branch inherited a different revision's identity checkpoint");
    oracle(undo_branch, *encoded, identity);
    std::cout << "PASS identity checkpoint prefix=" << prefix << " nodes=" << expected_identity.explicit_node_count
        << " state_count_branch_rejected=1\n";
}
void cold_identity_checkpoint_regression(bool complete_before_cold, bool evict_artifacts)
{
    constexpr uint32_t facets = 9u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 2u, 6u); tree(input, source, 7u, 2u);
    input.facets.push_back(4u); input.roots.push_back(uniform(63u));
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    auto page = std::make_shared<GpuPaintCanonicalPageReceipt>(receipt(archive, origin->page_semantic_tree->identity, 2u));
    GpuPaintCanonicalStoreOwner owner;
    GpuPaintCanonicalStoreShadowReport shadow;
    check(owner.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin, {1u, 1u, 1u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "cold identity owner seed");
    auto retention = owner.preflight_page_publication(page, page->revision(), page->page_semantic_identity());
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        check(owner.publish_terminal_page_transaction(page, page->revision(), page->page_semantic_identity(),
            8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
            owner.commit_page_publication(transaction), "cold identity owner publish");
    }
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    SurfacePaintSparseStructuralIdentity identity;
    GpuPaintPageCompatibilityArtifactReport report;
    uint64_t prefix = 0u;
    if (complete_before_cold) {
        check(page->materialize_compatibility_data(budget, encoded, identity, report) && !report.identity_reused,
            "cold whole-identity source encoding");
    } else {
        std::atomic<bool> cancel{false}; bool observed = false;
        auto options = cancel_after_root(2u, cancel, observed);
        check(!page->materialize_compatibility_data(budget, encoded, identity, report, &cancel, nullptr, options) &&
            observed && report.identity_checkpoint_facets == 3u && report.identity_checkpoint_nodes > 0u &&
            report.scope_valid && !encoded,
            "cold partial-identity source checkpoint");
        prefix = report.identity_checkpoint_nodes;
    }
    auto artifacts = archive->canonical_source->compatibility_artifacts();
    if (evict_artifacts) check(artifacts->release_for_pressure() > 0u, "prefix fixture artifact eviction");
    const std::weak_ptr<const GpuPaintWorkingPageArchive> old_archive = archive;
    const auto block = archive->root(2u)->blocks->front().block;
    const std::weak_ptr<const GpuPaintWorkingPageArchive::Block> old_owner = archive->blocks[block];
    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    auto completed = std::make_shared<std::promise<void>>(); auto completion = completed->get_future();
    auto preparation = owner.prepare_cold_history(cold_report, [completed] { completed->set_value(); });
    check(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
        owner.poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
        "identity checkpoint physical cold preparation");
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        check(owner.adopt_cold_history(preparation, transaction, cold_report) && owner.commit_page_publication(transaction),
            "identity checkpoint verified cold rebind");
    }
    const auto retiring = preparation->retirement_slot(); preparation.reset();
    page.reset(); archive.reset(); retention = {};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!retiring.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    check(retiring.expired() && old_archive.expired() && old_owner.expired(),
        "identity checkpoint pinned the retired raw archive/payload");
    const auto cold = owner.current_page_baseline();
    check(cold.valid() && cold.receipt && cold.archive && !owner.current()->cpu_backed() &&
        cold.receipt->materialize_compatibility_data(budget, encoded, identity, report) && report.scope_valid &&
        report.identity_reused == complete_before_cold,
        "exact cold rebind lost the private identity checkpoint domain");
    if (complete_before_cold) check(report.identity_nodes == 0u, "cold whole seal was rehashed");
    else check(report.identity_prefix_reused_nodes == prefix && report.identity_prefix_reused_facets == 3u &&
        report.identity_nodes + prefix == identity.explicit_node_count,
        "cold-rebound partial identity prefix was rehashed or misassembled");
    if (evict_artifacts) check(report.projected_roots == 2u && report.artifact_reused_roots == 0u &&
        report.reader_cold_read_bytes > 0u, "identity prefix skipped current encoding proof after artifact eviction");
    oracle(*cold.receipt, *encoded, identity);
    std::cout << "PASS cold identity checkpoint whole=" << complete_before_cold << " evicted=" << evict_artifacts
        << " prefix=" << report.identity_prefix_reused_nodes << " hash_nodes=" << report.identity_nodes << '\n';
}
void verified_identity_cold_rebind_rejections(
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& raw,
    const std::shared_ptr<const GpuPaintWorkingPageArchive>& cold)
{
    check(cold->verified_exact_cold_rebind_of(raw), "real cold writer lost the exact whole-value rebind proof");
    const auto reject_change = [&](const auto& change, const char* reason) {
        auto copy = std::make_shared<GpuPaintWorkingPageArchive>(*cold);
        change(*copy);
        check(!copy->verified_exact_cold_rebind_of(raw), reason);
    };
    reject_change([](auto& value) { value.roots[0u].node[0u] ^= 1u; },
        "cold rebind accepted a changed/COW root owner");
    reject_change([](auto& value) {
        value.root_directory[0u] = std::make_shared<GpuPaintArchiveRootDirectoryPage>(*value.root_directory[0u]);
    }, "cold rebind accepted an equal-byte foreign lookup directory owner");
    reject_change([](auto& value) {
        auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>(*value.root_directory[0u]);
        (*directory)[0u] = UINT32_MAX; value.root_directory[0u] = std::move(directory);
    }, "cold rebind accepted a changed root lookup index");
    reject_change([](auto& value) { ++value.source_page_capacity; }, "cold rebind accepted another source page base");
    reject_change([](auto& value) { ++value.revision; }, "cold rebind accepted another archive revision");
    reject_change([](auto& value) { ++value.stable_page_end; }, "cold rebind accepted another physical page end");
    reject_change([](auto& value) {
        if (value.canonical_live_blocks.empty()) value.canonical_live_blocks.push_back(1u);
        else value.canonical_live_blocks[0u] ^= 1u;
    }, "cold rebind accepted changed lazy block liveness");
    reject_change([&](auto& value) {
        auto alias = std::shared_ptr<const GpuPaintWorkingPageArchive>(raw.get(), [](const auto*) {});
        value.cold_origin = alias;
        check(!value.verified_exact_cold_rebind_of(raw), "cold rebind trusted pointer equality across owner generations");
    }, "cold rebind accepted an expired unrelated origin control block");
    std::vector<size_t> descriptors;
    for (size_t i = 0u; i < cold->cold_blocks.size(); ++i) if (cold->cold_blocks[i]) descriptors.push_back(i);
    check(descriptors.size() >= 2u, "cold rebind fixture must contain multiple physical blocks");
    reject_change([&](auto& value) {
        std::swap(value.cold_blocks[descriptors[0u]], value.cold_blocks[descriptors[1u]]);
    }, "cold rebind accepted a descriptor from another physical block");
    check(!cold->verified_exact_cold_rebind_of({}) && !raw->verified_exact_cold_rebind_of(raw),
        "cold rebind accepted a missing origin or self proof");
}
void verified_cold_artifact_regression()
{
    constexpr uint32_t facets = 6u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 0u, 7u); tree(input, source, 1u, 3u); tree(input, source, 2u, 2u);
    auto raw = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
    auto raw_page = receipt(raw, origin->page_semantic_tree->identity, 2u);
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> expected, encoded;
    SurfacePaintSparseStructuralIdentity identity, actual;
    GpuPaintPageCompatibilityArtifactReport report;
    check(raw_page.materialize_compatibility_data(budget, expected, identity, report) &&
        report.artifact_stored_roots == 3u, "verified cold fixture artifact encoding");
    auto cache = raw->canonical_source->compatibility_artifacts();
    const auto block_index = raw->root(0u)->blocks->front().block;
    std::weak_ptr<const GpuPaintWorkingPageArchive::Block> raw_owner = raw->blocks[block_index];
    const auto* raw_address = raw->blocks[block_index].get();
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold) && cold.size() == 1u,
        "verified cold fixture migration");
    verified_identity_cold_rebind_rejections(raw, cold.front());
    const auto& descriptor = cold.front()->cold_blocks[block_index];
    check(descriptor && descriptor->verified_exact_raw_origin(raw_owner, raw_address),
        "cold descriptor lacks complete-byte verified owner proof");
    auto fake_generation = std::shared_ptr<const GpuPaintWorkingPageArchive::Block>(raw_address,
        [](const GpuPaintWorkingPageArchive::Block*) {});
    GpuPaintWorkingPageArchive::Block different_address;
    check(!descriptor->verified_exact_raw_origin(fake_generation, raw_address) &&
        !descriptor->verified_exact_raw_origin(raw_owner, &different_address) &&
        !descriptor->verified_exact_raw_origin({}, raw_address) &&
        !GpuPaintColdArchiveBlock{}.verified_exact_raw_origin(raw_owner, raw_address),
        "cold proof accepted another generation/address, empty or unverified owner");
    fake_generation.reset();
    {
        // The pointer and all bytes are identical, but the owner control block
        // belongs to another allocation generation and cannot inherit proof.
        auto same_address = std::make_shared<GpuPaintWorkingPageArchive>(*raw);
        for (auto& block : same_address->blocks) if (block) {
            block = std::shared_ptr<const GpuPaintWorkingPageArchive::Block>(block.get(),
                [](const GpuPaintWorkingPageArchive::Block*) {});
        }
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> same_address_cold;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({same_address}, {}, same_address_cold) &&
            !cache->find(*same_address_cold.front(), *same_address_cold.front()->root(0u)),
            "cold descriptor reused a same-address different-control-block proof");
    }
    {
        auto foreign_origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
        auto foreign = std::make_shared<GpuPaintWorkingPageArchive>(*cold.front());
        foreign->canonical_source = foreign_origin->canonical_source;
        check(!cache->find(*foreign, *foreign->root(0u)), "artifact crossed a canonical source lineage");
        foreign->canonical_source = cold.front()->canonical_source;
        foreign->canonical_origin_token = foreign_origin->canonical_origin_token;
        check(!cache->find(*foreign, *foreign->root(0u)), "artifact crossed a canonical origin token");
        foreign->canonical_origin_token = cold.front()->canonical_origin_token;
        ++foreign->source_root_count;
        check(!cache->find(*foreign, *foreign->root(0u)), "artifact crossed the source facet domain");
        --foreign->source_root_count; ++foreign->source_page_capacity;
        check(!cache->find(*foreign, *foreign->root(0u)), "artifact crossed the physical address base");
    }
    // The mismatch probes deliberately retire the queried facet under the
    // cache's current find() contract. Restore that facet from the true raw
    // provider before testing the separate expired-raw cold proof boundary.
    check(cache->stats().proof_mismatch_roots > 0u &&
        raw_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        report.projected_roots == 1u && report.artifact_reused_roots == 2u &&
        actual == identity && encoded->data() == expected->data(),
        "negative cache probes did not restore the exact raw artifacts");
    auto cold_page = receipt(cold.front(), origin->page_semantic_tree->identity, 2u);
    raw_page = {}; raw.reset();
    check(raw_owner.expired() && descriptor->verified_exact_raw_origin(raw_owner, raw_address),
        "cold proof pinned raw pages or forgot a retired owner generation");
    const bool consumed_cold = cold_page.materialize_compatibility_data(budget, encoded, actual, report);
    if (!consumed_cold || report.artifact_reused_roots != 3u || report.projected_roots || report.reader_cold_read_bytes)
        std::cout << "DIAG verified cold ready=" << consumed_cold << " reused=" << report.artifact_reused_roots
            << " projected=" << report.projected_roots << " reads=" << report.reader_cold_read_bytes
            << " failure=" << report.page_failure << " cache=" << cache->stats().entry_count << '\n';
    check(consumed_cold && actual == identity && encoded->data() == expected->data() && report.artifact_reused_roots == 3u &&
        report.projected_roots == 0u && report.reader_cold_read_bytes == 0u && report.scope_valid,
        "expired raw owner prevented exact zero-read cold artifact reuse");
    timing("verified_cold_expired_raw_zero_read", report);
    oracle(cold_page, *encoded, actual);

    GpuPaintArchiveInput recolor; recolor.base_page_capacity = source + cold.front()->page_capacity();
    tree(recolor, recolor.base_page_capacity, 1u, 3u, 3u);
    auto changed = GpuPaintWorkingPageArchive::prepare(cold.front(), facets, source, {recolor});
    auto changed_page = receipt(changed, cold.front()->page_semantic_tree->identity, 3u);
    check(changed_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        actual != identity && report.artifact_reused_roots == 2u && report.projected_roots == 1u &&
        report.reader_cold_read_bytes == 0u, "cold edit reread unchanged roots or reused a changed root");
    oracle(changed_page, *encoded, actual);
    GpuPaintArchiveInput clear{source + changed->page_capacity(), {2u}, {uniform(0u)}, {}};
    auto erased = GpuPaintWorkingPageArchive::prepare(changed, facets, source, {clear});
    auto erased_page = receipt(erased, changed->page_semantic_tree->identity, 4u);
    check(erased_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        report.artifact_reused_roots == 2u && !report.projected_roots && !report.reader_cold_read_bytes,
        "cold erase rebuilt unchanged roots");
    oracle(erased_page, *encoded, actual);
    GpuPaintArchiveInput add; add.base_page_capacity = source + erased->page_capacity();
    tree(add, add.base_page_capacity, 4u, 2u, 4u);
    auto added = GpuPaintWorkingPageArchive::prepare(erased, facets, source, {add});
    auto added_page = receipt(added, erased->page_semantic_tree->identity, 5u);
    check(added_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        report.artifact_reused_roots == 2u && report.projected_roots == 1u && !report.reader_cold_read_bytes,
        "cold new-root edit rebuilt unchanged roots");
    oracle(added_page, *encoded, actual);
    // Current-snapshot pruning retired the cleared facet's old artifact.
    // Returning to the old branch must rebuild both that facet and the recolored
    // facet, while retaining the one root whose current proof never changed.
    check(cold_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        actual == identity && encoded->data() == expected->data() && report.artifact_reused_roots == 1u &&
        report.projected_roots == 2u && report.reader_cold_read_bytes > 0u,
        "Undo branch reused changed output or failed to rebuild pruned root artifacts");
    std::cout << "PASS pruned Undo artifacts reused=" << report.artifact_reused_roots
        << " projected=" << report.projected_roots << " cold_read_bytes=" << report.reader_cold_read_bytes << '\n';
    oracle(cold_page, *encoded, actual);

    // Equal bytes do not grant another raw owner generation the old proof.
    auto copied = std::make_shared<GpuPaintWorkingPageArchive>(*cold.front());
    for (size_t i = 0u; i < copied->cold_blocks.size(); ++i) {
        if (!copied->cold_blocks[i]) continue;
        auto payload = copied->cold_blocks[i]->load_block();
        check(bool(payload), "different-generation fixture cold read");
        copied->blocks[i] = std::make_shared<GpuPaintWorkingPageArchive::Block>(*payload);
        copied->cold_blocks[i].reset();
    }
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> copied_cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({copied}, {}, copied_cold) &&
        !cache->find(*copied_cold.front(), *copied_cold.front()->root(0u)),
        "same-byte different-generation cold owner reused an unrelated proof");
    auto copied_page = receipt(copied_cold.front(), origin->page_semantic_tree->identity, 2u);
    check(copied_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        report.projected_roots == 3u && !report.artifact_reused_roots && report.reader_cold_read_bytes > 0u &&
        actual == identity && encoded->data() == expected->data(),
        "different owner generation did not take the exact reprojection fallback");
    oracle(copied_page, *encoded, actual);

    // Keep old logical metadata deliberately: changed bytes must fail, never
    // inherit the verified proof of an earlier immutable payload generation.
    auto corrupted = std::make_shared<GpuPaintWorkingPageArchive>(*copied);
    bool modified = false;
    for (size_t i = 0u; i < corrupted->blocks.size() && !modified; ++i) {
        if (!corrupted->blocks[i]) continue;
        auto payload = std::make_shared<GpuPaintWorkingPageArchive::Block>(*corrupted->blocks[i]);
        for (auto& page : *payload) {
            for (size_t child = 0u; child < 4u; ++child) if ((page[child * 4u + 1u] & 7u) == 1u) {
                page[child * 4u] = page[child * 4u] == 1u ? 2u : 1u;
                modified = true; break;
            }
            if (modified) break;
        }
        if (modified) corrupted->blocks[i] = std::move(payload);
    }
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> corrupt_cold;
    check(modified && GpuPaintWorkingPageArchive::prepare_cold_history({corrupted}, {}, corrupt_cold) &&
        !cache->find(*corrupt_cold.front(), *corrupt_cold.front()->root(0u)), "modified bytes inherited packed proof");
    auto corrupt_page = receipt(corrupt_cold.front(), origin->page_semantic_tree->identity, 2u);
    const auto* previous = encoded.get(); const auto previous_identity = actual;
    check(!corrupt_page.materialize_compatibility_data(budget, encoded, actual, report) &&
        encoded.get() == previous && actual == previous_identity && report.scope_valid,
        "modified cold bytes were published or replaced the previous complete output");
    check(cache->globally_retained_bytes() <= 256ull << 20u &&
        SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= 512ull << 20u,
        "verified cold reuse escaped the existing packed byte ceilings");
    std::cout << "PASS verified cold artifacts expired_raw=1 zero_read=1 delta_only=1 generation_reject=1 changed_reject=1\n";
}
void partial_warm_final_consumption_regression()
{
    auto origin = CanonicalPageSource::create_default(7000u, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input; input.base_page_capacity = source;
    tree(input, source, 5000u, 3u); tree(input, source, 6500u, 4u);
    auto archive = GpuPaintWorkingPageArchive::prepare(origin, 7000u, source, {input});
    auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
    GpuPaintRootFragmentWorkerOptions worker;
    worker.root_limit = 1u; worker.slice_time_us = worker.progress_interval_us = 1u;
    GpuPaintRootFragmentPrewarmOptions scheduling;
    scheduling.skip_uniform_roots = scheduling.skip_checkpoint_duplicates = true;
    scheduling.max_metadata_visits = 1u;
    std::atomic<bool> cancel{false};
    GpuPaintPageMaterializationReport work_report;
    GpuPaintPageCompatibilityArtifactReport warm_report;
    check(!page.prewarm_compatibility_artifacts_continuous(0u, 32768u, work_report, warm_report,
        &cancel, nullptr, scheduling, worker, [&](const auto& progress) {
            if (progress.root_fragment_projected) cancel.store(true);
        }) && work_report.failure == GpuPaintPageMaterializationFailure::Cancelled &&
        warm_report.artifact_stored_roots == 1u && warm_report.scope_valid &&
        warm_report.scratch_peak_bytes <= 24ull << 20u,
        "cancelled partial final warm lost its completed artifact or scratch charge");
    cancel.store(false);
    SurfacePaintSparseStructuralIdentity identity;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    GpuPaintPageCompatibilityArtifactReport final;
    check(page.materialize_compatibility_data(SurfacePaintCompatibilityBudget::unlimited(), encoded,
        identity, final) && final.artifact_reused_roots == 1u && final.projected_roots == 1u &&
        final.visited_facets == 7000u && final.scope_valid,
        "partial warm packed output was not consumed by complete direct Page encoding");
    oracle(page, *encoded, identity);
    std::cout << "PASS partial warm final consumption cached=" << final.artifact_reused_roots
        << " projected=" << final.projected_roots << " scratch_peak=" << final.scratch_peak_bytes << '\n';
}
void weak_owner_and_lease_regression()
{
    std::shared_ptr<GpuPaintPageCompatibilityArtifacts> cache;
    std::weak_ptr<const GpuPaintWorkingPageArchive::Block> old_owner;
    GpuPaintPageCompatibilityArtifacts::Lease lease;
    uint64_t retained = 0u;
    {
        auto origin = CanonicalPageSource::create_default(1u, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input; input.base_page_capacity = source; tree(input, source, 0u, 2u);
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, 1u, source, {input});
        auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> output;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        check(page.materialize_compatibility_data(SurfacePaintCompatibilityBudget::unlimited(), output, identity, report),
            "lease fixture encoding");
        cache = archive->canonical_source->compatibility_artifacts();
        lease = cache->find(*archive, *archive->root(0u));
        check(bool(lease), "artifact lease missing");
        old_owner = archive->blocks[archive->root(0u)->blocks->front().block];
        retained = cache->globally_retained_bytes();
        GpuPaintArchiveInput clear{source + archive->page_capacity(), {0u}, {uniform(0u)}, {}};
        auto empty = GpuPaintWorkingPageArchive::prepare(archive, 1u, source, {clear});
        cache->forget_mismatch(*empty, 0u);
        check(cache->globally_retained_bytes() == retained, "retired leased artifact lost byte charge early");
    }
    check(old_owner.expired(), "packed cache/lease strongly retained old Page raw owner");
    {
        SurfacePaintHostMemoryScope scope(1024u);
        lease = {};
        check(scope.valid && scope.used_bytes == 0u && cache->globally_retained_bytes() < retained,
            "cross scope artifact last-owner release invalidated quota or leaked retained bytes");
    }
}

// A required assembler must reclaim disposable packed-root artifacts without
// discarding its already appended prefix. Use a real production pool lease to
// leave a tiny headroom after the first root; no large raw fixture is needed.
void artifact_append_pressure_regression()
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t facets = 32u;
        auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
        check(bool(origin), "append pressure origin");
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input; input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < facets; ++facet)
            tree(input, source, facet, 4u, 3u);
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
        check(bool(archive), "append pressure archive");
        auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
        const auto semantic = archive->page_semantic_tree->identity;
        const auto budget = SurfacePaintCompatibilityBudget::unlimited();
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> expected, output;
        SurfacePaintSparseStructuralIdentity expected_identity, identity;
        GpuPaintPageCompatibilityArtifactReport report;
        check(page.materialize_compatibility_data(budget, expected, expected_identity, report) &&
            expected && expected->valid() && report.artifact_stored_roots == facets,
            "append pressure warm cache");
        const auto expected_hash = expected->output_hash();
        const auto cache = archive->canonical_source->compatibility_artifacts();
        oracle(page, *expected, expected_identity);
        for (bool cancel_after_reclaim : {false, true}) {
            if (cache->stats().entry_count != facets) {
                std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> warm;
                SurfacePaintSparseStructuralIdentity warm_identity;
                check(page.materialize_compatibility_data(budget, warm, warm_identity, report) &&
                    warm_identity == expected_identity && cache->stats().entry_count == facets,
                    "append pressure cache rewarm");
            }
            auto* previous_output = output.get();
            const auto previous_identity = identity;
            const auto cache_before = cache->stats().retained_bytes;
            std::atomic<bool> cancel{false};
            std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> reservation;
            bool armed = false, reclaimed = false, pool_bounded = true;
            uint64_t pool_reserved = 0u;
            GpuPaintPageCompatibilityArtifactOptions options;
            options.progress_interval_us = 0u;
            options.progress = [&](const auto& progress) {
                const auto used = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
                const auto limit = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
                pool_bounded = pool_bounded && used <= limit;
                if (!armed && progress.visited_facets == 1u && used + 128u < limit) {
                    pool_reserved = limit - used - 128u;
                    reservation = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(pool_reserved);
                    armed = bool(reservation);
                }
                if (armed && reservation && !progress.artifact_cache_entry_count) {
                    reclaimed = true;
                    reservation.reset();
                    if (cancel_after_reclaim) cancel.store(true, std::memory_order_relaxed);
                }
            };
            const bool complete = page.materialize_compatibility_data(budget, output, identity, report,
                &cancel, nullptr, options);
            reservation.reset();
            pool_bounded = pool_bounded &&
                SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <=
                    SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
            if (!complete && !cancel_after_reclaim)
                std::cerr << "append pressure first call failed stage=" << report.stage
                          << " encoding_result=" << int(report.encoding_result)
                          << " retained_output=" << report.encoding.retained_output_bytes
                          << " visited=" << report.visited_facets
                          << " cache_before=" << cache_before << " pool_reserved=" << pool_reserved << '\n';
            if (!cancel_after_reclaim) {
                check(complete, "mandatory output growth discarded its prefix instead of reclaiming optional artifacts in place");
                check(armed && reclaimed && pool_bounded && cache_before &&
                    !cache->stats().retained_bytes && report.visited_facets == facets &&
                    report.artifact_reused_roots >= 2u &&
                    report.projected_roots + report.artifact_reused_roots == facets &&
                    report.projected_nodes + report.artifact_reused_nodes == expected_identity.explicit_node_count,
                    "append pressure replayed a root, refilled disposable cache or escaped the encoded cap");
                check(output && output->valid() && identity == expected_identity &&
                    output->data() == expected->data() && output->output_hash() == expected_hash &&
                    report.identity_reused && !report.identity_nodes && report.scope_valid &&
                    archive->page_semantic_tree->identity == semantic,
                    "append pressure changed exact output, identity, scratch ownership or the Page authority");
                oracle(page, *output, identity);
            } else {
                check(!complete && armed && reclaimed && pool_bounded &&
                    report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) &&
                    output.get() == previous_output && identity == previous_identity &&
                    output->data() == expected->data() && expected->output_hash() == expected_hash &&
                    archive->page_semantic_tree->identity == semantic && report.scope_valid,
                    "cancelled in-place append recovery changed prior output or authoritative paint");
            }
        }
        std::cout << "PASS single-call append pressure recovery roots=" << facets
                  << " cancellation_preserved=1 encoded_limit_unchanged=1\n";
    }
    check(surface_paint_host_memory().stats().used_bytes == initial &&
        !SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes(),
        "append pressure recovery leaked pool reservations or Page owners");
}

void artifact_pressure_recovery_regression()
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    {
        auto origin = CanonicalPageSource::create_default(2u, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input; input.base_page_capacity = source;
        tree(input, source, 0u, 2u); tree(input, source, 1u, 3u);
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, 2u, source, {input});
        auto page = receipt(archive, origin->page_semantic_tree->identity, 2u);
        const auto budget = SurfacePaintCompatibilityBudget::unlimited();
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        check(page.materialize_compatibility_data(budget, encoded, identity, report) &&
            report.artifact_stored_roots == 2u, "pressure fixture cache admission");
        const auto expected_hash = encoded->output_hash();
        const auto cache = archive->canonical_source->compatibility_artifacts();
        auto lease0 = cache->find(*archive, *archive->root(0u));
        auto lease1 = cache->find(*archive, *archive->root(1u));
        check(bool(lease0) && bool(lease1), "pressure fixture exact leases");
        encoded.reset();
        const auto before = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
        check(before && cache->release_for_pressure() == 0u &&
            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == before &&
            cache->globally_retained_bytes() == before && !cache->find(*archive, *archive->root(0u)) &&
            lease0.encoded().source_node_count() == 21u && lease1.encoded().source_node_count() == 85u,
            "pressure trim revoked a reader or credited leased storage before actual release");
        {
            SurfacePaintHostMemoryScope scope(1024u);
            lease0 = {}; lease1 = {};
            check(scope.valid && scope.used_bytes == 0u && !cache->globally_retained_bytes() &&
                !SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes(),
                "retired pressure leases leaked two-level charges or invalidated a foreign scope");
        }
        GpuPaintPageCompatibilityArtifactOptions pressure;
        pressure.retain_artifacts = false;
        check(page.materialize_compatibility_data(budget, encoded, identity, report, nullptr, nullptr, pressure) &&
            report.projected_roots == 2u && !report.artifact_stored_roots && !report.artifact_rejected_roots &&
            !cache->globally_retained_bytes() && encoded->output_hash() == expected_hash && report.scope_valid,
            "pressure retry refilled optional artifacts or changed exact final output");
        oracle(page, *encoded, identity);
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> retained;
        check(page.materialize_compatibility_data(budget, retained, identity, report) && report.artifact_stored_roots == 2u,
            "default retained-artifact policy changed after pressure retry");
        const auto retained_bytes = cache->globally_retained_bytes();
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> consumed;
        check(page.materialize_compatibility_data(budget, consumed, identity, report, nullptr, nullptr, pressure) &&
            report.artifact_reused_roots == 2u && !report.artifact_stored_roots &&
            cache->globally_retained_bytes() == retained_bytes && consumed->data() == encoded->data(),
            "disabled retention prevented surviving exact cache consumption or grew retention");
        const auto pool_before = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
        const auto released = cache->release_for_pressure();
        check(released == retained_bytes && !cache->globally_retained_bytes() &&
            pool_before - SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == released,
            "pressure trim did not reclaim the actual unleased metadata and packed payload bytes");
        std::cout << "PASS artifact pressure trim released=" << released << " leased_credit=0 disabled_retention=1\n";
    }
    check(surface_paint_host_memory().stats().used_bytes == initial &&
        !SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes(), "pressure recovery owner leak");
}

// The UI can commit a root larger than the old 262,144-node producer cap.
// Publication must encode it within the unchanged byte quota before export.
void large_root_export_regression()
{
    constexpr uint32_t facets = 3u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    for (const uint32_t depth : {9u, 10u}) {
        auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input; input.base_page_capacity = source;
        tree(input, source, 0u, 3u);
        input.pages.resize(kGpuPaintArchivePagesPerBlock);
        tree(input, source, 1u, depth);
        if (depth == 9u) {
            // Physical repair nodes at depth 17 all fold back to the original
            // uniform leaf; compact projection must preserve the wide path.
            const uint32_t start = uint32_t(input.pages.size());
            auto replacement = branch(source + start);
            std::copy(replacement.begin(), replacement.end(), input.pages.back().begin());
            input.pages.resize(start + 8u);
            for (uint32_t i = 0u; i < 8u; ++i) {
                auto& page = input.pages[start + i];
                page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
                for (uint32_t child = 0u; child < 4u; ++child) {
                    auto node = child == 0u && i != 7u ? branch(source + start + i + 1u) : uniform(1u);
                    std::copy(node.begin(), node.end(), page.begin() + child * 4u);
                }
            }
        }
        auto raw = GpuPaintWorkingPageArchive::prepare(origin, facets, source, {input});
        check(bool(raw) && raw->root(1u)->logical_digest.explicit_node_count > 262144u,
            "large export fixture did not cross old per-root limit");
        input.pages.clear(); input.pages.shrink_to_fit();
        auto page = receipt(raw, origin->page_semantic_tree->identity, 2u);
        SurfacePaintSparseStructuralStore reference;
        GpuPaintPageMaterializationReport projected;
        check(page.materialize_store(2000000u, reference, nullptr, 2000000u, &projected, true, nullptr, false),
            "large export independent Store projection");
        const auto expected_identity = reference.identity();
        raw->canonical_source->root_projection_cache()->clear();
        raw->canonical_source->compatibility_artifacts()->release_for_pressure();
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        const bool ready = page.materialize_compatibility_data(budget, encoded, identity, report);
        std::cout << "LARGE_EXPORT depth=" << depth << " nodes=" << expected_identity.explicit_node_count
            << " ready=" << ready << " failure=" << report.page_failure << " stage=" << report.stage
            << " scratch_peak=" << report.scratch_peak_bytes << " rejected=" << report.scope_rejected_bytes << '\n';
        check(ready && encoded && encoded->valid(), "large committed root could not publish for generic 3MF export");
        SurfacePaintCompatibilityBuildReport validation;
        check(identity == expected_identity && surface_paint_validate_compatibility_encoded_receipt(
            reference.snapshot_receipt().snapshot(), *encoded, validation) == Result::Success,
            "large root publication differs from independent legacy data/identity");
        check(report.scope_valid && !report.scope_rejected_bytes && report.scratch_peak_bytes <= (24ull << 20),
            "large root raised or exceeded the existing scratch ceiling");
        auto fresh = receipt(raw, origin->page_semantic_tree->identity, 2u);
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> reused;
        check(fresh.materialize_compatibility_data(budget, reused, identity, report) &&
            report.artifact_reused_roots == 2u && report.artifact_identity_roots == 2u &&
            identity == expected_identity && reused->data() == encoded->data() && reused->proof_hash() == encoded->proof_hash(),
            "large packed artifact reuse changed identity or final bits");
        const auto cached_peak = report.scratch_peak_bytes;
        // Only the first root changes. At depth 10 its retained compact
        // projection plus the cached root's identity would exceed 24 MiB.
        GpuPaintArchiveInput changed; changed.base_page_capacity = source + raw->page_capacity();
        tree(changed, changed.base_page_capacity, 0u, depth == 10u ? 10u : 3u, 3u);
        auto mixed = GpuPaintWorkingPageArchive::prepare(raw, facets, source, {changed});
        check(bool(mixed), "mixed cached export fixture");
        auto mixed_page = receipt(mixed, raw->page_semantic_tree->identity, 3u);
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> mixed_output;
        check(mixed_page.materialize_compatibility_data(budget, mixed_output, identity, report) &&
            report.projected_roots == 1u && report.artifact_identity_roots == 1u && report.scope_valid &&
            !report.scope_rejected_bytes && report.scratch_peak_bytes <= (24ull << 20),
            "prior projection blocked following large cached identity");
        SurfacePaintSparseStructuralStore mixed_reference;
        check(mixed_page.materialize_store(4000000u, mixed_reference, nullptr, 4000000u, &projected, true, nullptr, false) &&
            identity == mixed_reference.identity() && surface_paint_validate_compatibility_encoded_receipt(
                mixed_reference.snapshot_receipt().snapshot(), *mixed_output, validation) == Result::Success,
            "mixed large cached publication changed annotation");
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold) && cold.size() == 1u,
            "large export cold history");
        raw->canonical_source->root_projection_cache()->clear();
        raw->canonical_source->compatibility_artifacts()->release_for_pressure();
        auto cold_page = receipt(cold.front(), origin->page_semantic_tree->identity, 2u);
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> cold_encoded;
        check(cold_page.materialize_compatibility_data(budget, cold_encoded, identity, report) &&
            report.reader_cold_read_bytes && identity == expected_identity &&
            cold_encoded->data() == encoded->data() && cold_encoded->proof_hash() == encoded->proof_hash() &&
            report.scratch_peak_bytes <= (24ull << 20) && !report.scope_rejected_bytes,
            "large cold root failed exact publication within scratch quota");
        std::cout << "LARGE_EXPORT_COLD depth=" << depth << " scratch_peak=" << report.scratch_peak_bytes
            << " cached_identity_peak=" << cached_peak << " read_bytes=" << report.reader_cold_read_bytes << '\n';
        const auto* retained = cold_encoded.get();
        const auto authority = cold_page.page_semantic_identity();
        GpuPaintPageCompatibilityArtifactOptions limited;
        limited.max_root_scratch_nodes = 262144u;
        auto limited_page = receipt(raw, origin->page_semantic_tree->identity, 2u);
        check(!limited_page.materialize_compatibility_data(budget, cold_encoded, identity, report, nullptr, nullptr, limited) &&
            report.page_failure == uint32_t(GpuPaintPageMaterializationFailure::RootScratchLimit) &&
            retained == cold_encoded.get() && identity == expected_identity && cold_page.page_semantic_identity() == authority,
            "explicit caller node cap was bypassed or previous output changed");
        GpuPaintPageCompatibilityArtifactOptions tiny;
        tiny.scratch_limit_bytes = 1ull << 20;
        auto tiny_page = receipt(raw, origin->page_semantic_tree->identity, 2u);
        check(!tiny_page.materialize_compatibility_data(budget, cold_encoded, identity, report, nullptr, nullptr, tiny) &&
            retained == cold_encoded.get() && identity == expected_identity && report.scratch_peak_bytes <= tiny.scratch_limit_bytes,
            "reduced scratch byte budget was bypassed or corrupted retained painting");
        std::atomic<bool> cancelled{true};
        check(!limited_page.materialize_compatibility_data(budget, cold_encoded, identity, report, &cancelled) &&
            retained == cold_encoded.get() && identity == expected_identity,
            "large cancelled publication replaced retained output");
    }
}

} // namespace
int main(int argc, char** argv)
{
    try {
        // SparseStore has a process-static empty hierarchy; initialize it
        // before comparing last-owner release with the constant baseline.
        SurfacePaintSparseStructuralStore sentinel;
        const auto before = surface_paint_host_memory().stats().used_bytes;
        if (argc == 2 && std::string(argv[1]) == "--page-projection-benchmark") {
            raw_page_projection_benchmark();
            check(surface_paint_host_memory().stats().used_bytes == before,
                "projection benchmark owner leak");
            check(!GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes() &&
                !SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes(),
                "projection benchmark encoded/cache owner leak");
            std::cout << "PASS actual Page projection benchmark with independent legacy reference\n";
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--large-root-export-only") {
            large_root_export_regression();
            check(surface_paint_host_memory().stats().used_bytes == before, "large export owner leak");
            return 0;
        }
        large_root_export_regression();
        normalization_property_regression();
        artifact_append_pressure_regression();
        run_page_artifact_admission_regressions();
        direct_page_regression();
        priority_artifact_preparation_regression();
        identity_checkpoint_regression();
        cold_identity_checkpoint_regression(false, false);
        cold_identity_checkpoint_regression(false, true);
        cold_identity_checkpoint_regression(true, false);
        verified_cold_artifact_regression();
        partial_warm_final_consumption_regression();
        weak_owner_and_lease_regression();
        artifact_pressure_recovery_regression();
        check(surface_paint_host_memory().stats().used_bytes == before, "Page artifact/provider owner leak");
        check(GpuPaintCanonicalPageReceipt::compatibility_artifact_process_bytes() == 0u &&
            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == 0u, "encoded pool did not return to zero");
        std::cout << "PASS all Page final artifact tests; ledger=" << before << '\n';
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
