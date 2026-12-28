#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalRootProjectionCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include <algorithm>
#include <atomic>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
GpuPaintArchiveNode uniform(uint32_t state) { return {state, 1u, UINT32_MAX, 0u}; }
GpuPaintArchiveNode branch(uint32_t slot) { return {255u, 3u, slot, 7u}; }
GpuPaintCanonicalPageReceipt receipt(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
    const GpuPaintPageSemanticIdentityV2& origin)
{
    GpuPaintCanonicalPageReceipt value;
    check(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,
        {1u, 1u, 2u, 1u}, archive->source_root_count, SurfacePaintState::Unpainted,
        1u, 1u, origin, GpuPaintCanonicalPageAuthorityOperation::Brush, value) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "cold reader receipt");
    return value;
}
void run(uint32_t roots = 12u)
{
    // Twelve interleaved BFS trees each visit all four physical cold blocks.
    // A two-slot DFS reader repeatedly evicts parents and sibling subtrees.
    constexpr uint32_t depth = 6u, pages_per_root = 1365u;
    auto origin = CanonicalPageSource::create_default(roots + 1u, SurfacePaintState::Unpainted);
    const auto source = origin->source_page_capacity;
    GpuPaintArchiveInput input;
    input.base_page_capacity = source;
    input.pages.resize(roots * pages_per_root);
    for (uint32_t facet = 0u; facet < roots; ++facet) {
        input.facets.push_back(facet); input.roots.push_back(branch(source + facet));
        uint32_t level_begin = 0u, level_count = 1u;
        for (uint32_t level = 0u; level < depth; ++level) {
            const auto next_begin = level_begin + level_count;
            for (uint32_t path = 0u; path < level_count; ++path) {
                auto& page = input.pages[(level_begin + path) * roots + facet];
                page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
                for (uint32_t child = 0u; child < 4u; ++child) {
                    const auto node = level + 1u == depth ? uniform(1u + (child & 1u)) :
                        branch(source + (next_begin + path * 4u + child) * roots + facet);
                    std::copy(node.begin(), node.end(), page.begin() + 4u * child);
                }
            }
            level_begin = next_begin; level_count *= 4u;
        }
    }
    GpuPaintArchivePrepareOptions stable;
    stable.stable_page_addresses = true;
    auto raw = GpuPaintWorkingPageArchive::prepare(origin, roots + 1u, source, {input}, stable);
    check(bool(raw), "interleaved archive");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    check(GpuPaintWorkingPageArchive::prepare_cold_history({raw}, {}, cold) && cold.size() == 1u,
        "interleaved cold migration");
    raw.reset(); input.pages.clear(); input.pages.shrink_to_fit();
    auto cache = cold[0]->canonical_source->root_projection_cache();
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    GpuPaintPageCompatibilityArtifactOptions options;
    options.retain_artifacts = false;
    options.reader_cache_blocks = 2u;
    GpuPaintPageCompatibilityArtifactReport small, adaptive, limited;
    SurfacePaintSparseStructuralIdentity expected, actual;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> small_result, adaptive_result, limited_result;
    auto first = receipt(cold[0], origin->page_semantic_tree->identity);
    cache->clear();
    check(first.materialize_compatibility_data(budget, small_result, expected, small, nullptr, nullptr, options),
        "two-slot baseline encoding");
    std::cout << "BASELINE cold_bytes=" << small.reader_cold_read_bytes << " reloads=" << small.reader_cold_reload_blocks << " blocks=" << small.reader_cache_selected_blocks << " diagnostics=" << small.reader_cold_diagnostics_complete << " scope=" << small.scope_valid << "\n";
    check(small.reader_cache_selected_blocks == 2u && small.reader_cold_reload_blocks > 0u &&
        small.reader_cold_diagnostics_complete && small.scope_valid, "fixture must reproduce two-slot reloads");
    cache->clear();
    options.reader_cache_blocks = GpuPaintArchiveReadCursor::compact_cached_blocks;
    uint64_t progress_count = 0u;
    bool progress_valid = true;
    options.progress_interval_us = 0u;
    options.progress = [&](const auto& progress) {
        ++progress_count;
        progress_valid &= progress.scratch_peak_bytes <= options.scratch_limit_bytes;
    };
    auto second = receipt(cold[0], origin->page_semantic_tree->identity);
    cache->clear();
    check(second.materialize_compatibility_data(budget, adaptive_result, actual, adaptive, nullptr, nullptr, options) &&
        actual == expected && adaptive_result->data() == small_result->data(), "adaptive exact output");
    check(adaptive.reader_cache_selected_blocks > 2u && adaptive.reader_cold_unique_blocks == (uint64_t(roots) * pages_per_root + 4095u) / 4096u &&
        adaptive.reader_cold_reload_blocks == 0u &&
        adaptive.reader_cold_read_bytes * 8u < small.reader_cold_read_bytes &&
        adaptive.scope_valid && adaptive.scratch_peak_bytes <= options.scratch_limit_bytes && progress_count > 1u && progress_valid,
        "bounded adaptive window did not remove cold thrashing");
    cache->clear();
    options.scratch_limit_bytes = 2u << 20u;
    auto third = receipt(cold[0], origin->page_semantic_tree->identity);
    cache->clear();
    check(third.materialize_compatibility_data(budget, limited_result, actual, limited, nullptr, nullptr, options) &&
        actual == expected && limited_result->data() == small_result->data() &&
        limited.reader_cache_selected_blocks < adaptive.reader_cache_selected_blocks && limited.scope_valid &&
        limited.scratch_peak_bytes <= options.scratch_limit_bytes, "small quota must shrink the window without changing output");
    cache->clear();
    options.scratch_limit_bytes = 24u << 20u;
    const auto memory = surface_paint_host_memory().stats();
    surface_paint_host_memory().set_limit(memory.used_bytes + (4u << 20u));
    auto fourth = receipt(cold[0], origin->page_semantic_tree->identity);
    cache->clear();
    GpuPaintPageCompatibilityArtifactReport constrained;
    const bool headroom_ok = fourth.materialize_compatibility_data(budget, limited_result, actual, constrained, nullptr, nullptr, options);
    std::cout << "HEADROOM success=" << headroom_ok << " failure=" << constrained.page_failure
        << " encoding=" << int(constrained.encoding_result) << " stage=" << constrained.stage
        << " selected=" << constrained.reader_cache_selected_blocks << " allocated=" << constrained.reader_cache_allocated_blocks
        << " scratch=" << constrained.scratch_peak_bytes << " scope=" << constrained.scope_valid
        << " reserve=" << constrained.reader_root_reserve_bytes << " ledger=" << surface_paint_host_memory().stats().used_bytes
        << " limit=" << surface_paint_host_memory().stats().limit_bytes << '\n';
    check(headroom_ok && actual == expected && constrained.reader_cache_selected_blocks < adaptive.reader_cache_selected_blocks &&
        constrained.scope_valid, "global headroom must reduce optional read window");
    surface_paint_host_memory().set_limit(memory.limit_bytes);
    cache->clear();
    std::atomic<bool> cancel{false};
    options.progress = [&](const auto& progress) { if (progress.projected_roots) cancel.store(true); };
    GpuPaintPageCompatibilityArtifactReport cancelled;
    const auto* preserved = limited_result.get();
    check(!fourth.materialize_compatibility_data(budget, limited_result, actual, cancelled, &cancel, nullptr, options) &&
        cancelled.scope_valid && cancelled.page_failure == uint32_t(GpuPaintPageMaterializationFailure::Cancelled) &&
        preserved == limited_result.get(), "cold traversal cancellation must retain previous output");
    std::cout << "PASS cold window roots=" << roots << " two_slot_bytes=" << small.reader_cold_read_bytes
        << " two_slot_reloads=" << small.reader_cold_reload_blocks
        << " adaptive_bytes=" << adaptive.reader_cold_read_bytes
        << " adaptive_reloads=" << adaptive.reader_cold_reload_blocks
        << " selected_blocks=" << adaptive.reader_cache_selected_blocks
        << " scratch_peak=" << adaptive.scratch_peak_bytes
        << " limited_blocks=" << limited.reader_cache_selected_blocks
        << " limited_scratch=" << limited.scratch_peak_bytes
        << " headroom_blocks=" << constrained.reader_cache_selected_blocks
        << " old_us=" << small.elapsed_us << " adaptive_us=" << adaptive.elapsed_us << '\n';
}
}
int main(int argc, char**)
{
    try { run(argc > 1 ? 192u : 12u); std::cout << "PASS bounded cold reader regression\n"; return 0; }
    catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
