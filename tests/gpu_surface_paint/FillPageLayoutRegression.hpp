#pragma once
#include "DirectPageRegionEditRegression.hpp"

namespace fill_page_layout_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
using direct_page_edit_regression::require;
using direct_page_edit_regression::state;

inline std::shared_ptr<const GpuPaintWorkingPageArchive> scattered_archive(uint32_t source_pages = 32u)
{
    const auto blank = CanonicalPageSource::create_default(3u, SurfacePaintState(1u), source_pages);
    const uint32_t base = source_pages + blank->page_capacity();
    const auto address = [=](uint32_t index) { return base + index * 6u * kGpuPaintArchivePagesPerBlock; };
    std::vector<GpuPaintArchiveInput> inputs;
    // Five-level exact tree: 341 live Pages, each in a separate block. Holes
    // retain a >512 MiB virtual directory, as accumulated Brush windows do.
    for (uint32_t i = 0u; i < 341u; ++i) {
        GpuPaintArchiveInput input;
        input.base_page_capacity = address(i);
        GpuPaintArchivePage page{};
        for (uint32_t c = 0u; c < 4u; ++c) {
            GpuPaintArchiveNode node{c + 1u, 1u, UINT32_MAX, 0u};
            if (i >= 256u) {
                const uint32_t child = i == 340u ? 336u + c :
                    i >= 336u ? 320u + (i - 336u) * 4u + c :
                    i >= 320u ? 256u + (i - 320u) * 4u + c : (i - 256u) * 4u + c;
                node = {255u, 3u, address(child), 1u};
            }
            std::copy(node.begin(), node.end(), page.begin() + 4u * c);
        }
        page[16] = UINT32_MAX; page[17] = 1u; page[18] = 3u;
        input.pages.push_back(page);
        if (i == 0u) { input.facets = {1u}; input.roots = {{6u,1u,UINT32_MAX,0u}}; }
        if (i == 340u) { input.facets = {0u}; input.roots = {{255u,3u,address(i),1u}}; }
        inputs.push_back(std::move(input));
    }
    GpuPaintArchivePrepareOptions options;
    options.stable_page_addresses = true;
    options.addressing = GpuPaintArchiveAddressing::BlockPaged;
    auto result = GpuPaintWorkingPageArchive::prepare(blank, 3u, source_pages, std::move(inputs), options);
    require(result && result->max_root_block_references == 341u && result->blocks.size() > 1638u,
        "scattered Fill layout fixture must exceed both bounded-root and adaptive-display thresholds");
    return result;
}

inline GpuPaintCanonicalPageBaseline baseline(const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive)
{
    SurfacePaintRevision revision; revision.mesh_revision = 1u; revision.domain_revision = 1u;
    const auto blank = CanonicalPageSource::create_default(3u, SurfacePaintState(1u), archive->source_page_capacity);
    const auto original = GpuPaintCanonicalPageBaseline::from_implicit_default(blank, revision);
    ++revision.commit_revision; ++revision.stroke_id;
    auto receipt = surface_paint_host_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(archive,
        revision, 3u, SurfacePaintState(1u), 0u, 1u, original.semantic_identity,
        GpuPaintCanonicalPageAuthorityOperation::RegionCells, *receipt) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "scattered Page baseline receipt");
    return GpuPaintCanonicalPageBaseline::from_receipt(receipt, revision);
}

inline GpuPaintPageRegionEditResult produce(const GpuPaintCanonicalPageBaseline& source,
    uint64_t limit = 1ull << 30u, bool cancelled = false)
{
    GpuPaintRegionEdit edit;
    edit.base_revision = source.revision; edit.validated_source_facets = 3u;
    edit.cells = {{{0u,5u,0u},5u}};
    auto target = source.revision; ++target.commit_revision; ++target.stroke_id;
    return gpu_paint_prepare_page_region_edit(source, edit, target,
        std::make_shared<std::atomic<bool>>(cancelled), limit);
}

inline void verify_states(const GpuPaintCanonicalPageBaseline& source,
    const GpuPaintPageRegionEditResult& result)
{
    require(result.status == GpuPaintTerminalPageCandidateStatus::Prepared && result.receipt,
        "fragmented Fill producer did not produce a receipt");
    const auto& edited = result.receipt->archive();
    for (uint32_t i = 0u; i < 1024u; ++i) {
        uint64_t path = 0u;
        for (uint32_t d = 0u; d < 5u; ++d) path |= uint64_t((i >> (2u*(4u-d))) & 3u) << (2u*d);
        require(state(edited, {0u,5u,path}) == (i == 0u ? 5u : (i & 3u) + 1u), "Fill layout changed exact selected/unselected leaf");
        require(state(source.archive, {0u,5u,path}) == (i & 3u) + 1u, "Fill layout mutated predecessor");
    }
    require(state(edited,{1u,0u,0u}) == 6u && state(edited,{2u,0u,0u}) == 1u,
        "Fill layout changed untouched roots");
    require(edited->roots[0].facet == source.archive->roots[0].facet,
        "Fill layout lost root ordering");
}

inline void run()
{
    auto& memory = surface_paint_host_memory();
    const auto old_limit = memory.stats().limit_bytes;
    struct Restore { uint64_t limit; ~Restore() { surface_paint_host_memory().set_limit(limit); } } restore{old_limit};
    memory.set_limit(4ull << 30u);
    const auto source = baseline(scattered_archive());
    const auto result = produce(source);
    verify_states(source, result);
    std::cout << "FillLayout before_blocks=" << source.archive->max_root_block_references
              << " after_blocks=" << result.receipt->archive()->max_root_block_references
              << " directory_blocks=" << result.receipt->archive()->blocks.size()
              << " peak_bytes=" << result.peak_bytes << '\n';
    require(result.receipt->archive()->max_root_block_references <= kGpuPaintArchiveWorkingPinGuarantee,
        "Fill candidate retained scattered dependencies that the production bounded cache rejects");
    GpuPaintArchivePrepareOptions repair_options;
    repair_options.addressing = GpuPaintArchiveAddressing::BlockPaged;
    repair_options.max_workers = 1u;
    const auto repair_cancel = std::make_shared<std::atomic<bool>>(false);
    repair_options.cancel = repair_cancel;
    GpuPaintArchivePrepareReport repair_report;
    {
        SurfacePaintHostMemoryScope quota(1u);
        require(!GpuPaintWorkingPageArchive::repair_prefetched_layout(source.archive, repair_options, nullptr, &repair_report)
            && quota.valid && quota.used_bytes == 0u &&
            repair_report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
            repair_report.memory_rejection.snapshot_valid && repair_report.memory_rejection.limit_bytes == 1u,
            "layout repair swallowed the allocation-time private quota rejection");
    }
    {
        SurfacePaintHostMemoryScope quota(1024u);
        require(!GpuPaintWorkingPageArchive::repair_prefetched_layout(source.archive, repair_options, nullptr, &repair_report)
            && quota.valid && quota.used_bytes == 0u &&
            repair_report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
            repair_report.memory_rejection.snapshot_valid && repair_report.memory_rejection.limit_bytes == 1024u &&
            std::string(repair_report.stage) != "layout_selection",
            "nested archive prepare lost its layout failure stage or original private quota snapshot");
    }
    const auto repair_before = memory.stats().used_bytes;
    memory.set_limit(repair_before + 1u);
    const auto host_denied = GpuPaintWorkingPageArchive::repair_prefetched_layout(source.archive, repair_options, nullptr, &repair_report);
    memory.set_limit(4ull << 30u);
    require(!host_denied && repair_report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::HostBudget &&
        repair_report.memory_rejection.snapshot_valid && repair_report.memory_rejection.limit_bytes == repair_before + 1u &&
        memory.stats().used_bytes == repair_before, "layout repair swallowed Host denial or leaked private ownership");
    repair_cancel->store(true);
    require(!GpuPaintWorkingPageArchive::repair_prefetched_layout(source.archive, repair_options, nullptr, &repair_report) &&
        repair_report.failure == GpuPaintArchivePrepareFailure::Cancelled,
        "cancelled layout preparation must report cancellation and preserve source");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({source.archive},{},cold), "cold layout fixture");
    const auto from_cold = baseline(cold.front());
    const auto cold_result = produce(from_cold);
    verify_states(from_cold, cold_result);
    require(cold_result.receipt->archive()->page_semantic_tree->identity == result.receipt->archive()->page_semantic_tree->identity,
        "cold layout repair changed exact Page semantics");
    const auto before = memory.stats().used_bytes;
    const auto denied = produce(source, 1u);
    const auto cancelled = produce(source, 1ull << 30u, true);
    require(!denied.receipt && !cancelled.receipt && memory.stats().used_bytes == before,
        "failed/cancelled Fill layout published or leaked a candidate");
    std::cout << "Fill layout exact leaves, cold input, predecessor, budget and cancellation passed\n";
}
}
