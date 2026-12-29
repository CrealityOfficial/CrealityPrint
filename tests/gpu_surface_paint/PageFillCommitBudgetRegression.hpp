#pragma once
#include "DirectPageRegionEditRegression.hpp"

namespace page_fill_commit_budget_regression {
using namespace Slic3r;
using namespace Slic3r::GUI;
using direct_page_edit_regression::require;
using direct_page_edit_regression::state;

inline uint32_t selected_position(uint32_t index)
{
    uint32_t hash = index + 1u;
    hash ^= hash >> 16u; hash *= 0x7feb352du;
    hash ^= hash >> 15u; hash *= 0x846ca68bu;
    hash ^= hash >> 16u;
    return (index << 10u) | (hash & 1023u);
}

inline void cold_read_rejection_regression()
{
    constexpr uint64_t kib = 1ull << 10u;
    auto& memory = surface_paint_host_memory();
    const auto original_limit = memory.stats().limit_bytes;
    struct Restore { uint64_t limit; ~Restore() { surface_paint_host_memory().set_limit(limit); } } restore{original_limit};
    memory.set_limit(4ull << 30u);
    const auto source = CanonicalPageSource::create_default(2, SurfacePaintState(1));
    SurfacePaintRevision revision; revision.mesh_revision = 1; revision.domain_revision = 1;
    const auto baseline = GpuPaintCanonicalPageBaseline::from_implicit_default(source, revision);
    auto target = revision; target.commit_revision = 1; target.stroke_id = 1;
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    GpuPaintRegionEdit edit; edit.validated_source_facets = 2; edit.base_revision = revision;
    edit.cells = {{{0,2,1},2},{{1,2,2},3}};
    const auto painted = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel);
    require(bool(painted.receipt), "cold fill diagnostic fixture");
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold;
    require(GpuPaintWorkingPageArchive::prepare_cold_history({painted.receipt->archive()},{},cold), "cold fill fixture archive");
    auto cold_receipt = surface_paint_host_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        cold.front(), target, 2, baseline.default_state, revision.commit_revision, 1,
        baseline.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::RegionCells, *cold_receipt) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "cold receipt qualification");
    const auto cold_base = GpuPaintCanonicalPageBaseline::from_receipt(cold_receipt, target);
    edit.base_revision = target; ++target.commit_revision; ++target.stroke_id;
    edit.cells = {{{0,2,5},4}};
    const auto private_denied = gpu_paint_prepare_page_region_edit(cold_base, edit, target, cancel, 128u * kib);
    const auto owned = memory.stats().used_bytes;
    memory.set_limit(owned + 128u * kib);
    const auto global_denied = gpu_paint_prepare_page_region_edit(cold_base, edit, target, cancel);
    memory.set_limit(4ull << 30u);
    GpuPaintArchiveInput input;
    input.base_page_capacity = cold.front()->source_page_capacity + cold.front()->page_capacity();
    input.facets = {0}; input.roots = {cold.front()->root(0)->node};
    GpuPaintArchivePrepareOptions options;
    options.max_workers = 1; options.stable_page_addresses = true;
    options.addressing = GpuPaintArchiveAddressing::BlockPaged;
    GpuPaintArchivePrepareReport report;
    {
        SurfacePaintHostMemoryScope scope(256u * kib);
        const auto denied = GpuPaintWorkingPageArchive::prepare(cold.front(), 2, cold.front()->source_page_capacity, {input}, options, &report);
        require(!denied && scope.valid && scope.used_bytes == 0, "cold digest denial published or leaked an archive");
    }
    const bool private_ok = private_denied.status == GpuPaintTerminalPageCandidateStatus::Rejected &&
        !private_denied.receipt && private_denied.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
        private_denied.memory_rejection.snapshot_valid && private_denied.memory_rejection.limit_bytes == 128u * kib &&
        private_denied.memory_rejection.requested_bytes == kGpuPaintArchivePagesPerBlock * sizeof(GpuPaintArchivePage) + 32u;
    const bool global_ok = global_denied.status == GpuPaintTerminalPageCandidateStatus::Rejected &&
        !global_denied.receipt && global_denied.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::HostBudget &&
        global_denied.memory_rejection.snapshot_valid && global_denied.memory_rejection.limit_bytes == owned + 128u * kib;
    const bool archive_ok = report.failure == GpuPaintArchivePrepareFailure::HostMemory &&
        report.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
        report.memory_rejection.snapshot_valid && std::string(report.stage) == "digest_dependencies";
    std::cout << "ColdFillDiagnostic private=" << private_ok << " global=" << global_ok << " archive=" << archive_ok
              << " private_error=" << private_denied.error << " global_error=" << global_denied.error
              << " archive_stage=" << report.stage << " archive_reason=" << gpu_paint_archive_prepare_failure_name(report.failure) << '\n';
    require(private_ok && global_ok && archive_ok, "required cold reads lost the actual rejecting memory ledger");
    {
        GpuPaintArchiveReadCursor reader(*cold.front());
        GpuPaintArchivePage page;
        memory.set_limit(memory.stats().used_bytes + 128u * kib);
        require(!reader.read_query_page(cold.front()->root(0)->node[2], page), "cold read bypassed Host cap");
        bool denied = false;
        try { reader.rethrow_read_allocation_failure(); }
        catch (const SurfacePaintHostMemoryExceeded& error) { denied = error.rejection.snapshot_valid; }
        require(denied, "required cold reader did not retain its allocation snapshot");
        memory.set_limit(4ull << 30u);
        require(reader.read_query_page(cold.front()->root(0)->node[2], page), "cold reader did not recover");
        reader.rethrow_read_allocation_failure();
        require(!reader.read_query_page(UINT32_MAX, page), "invalid cold address accepted");
        reader.rethrow_read_allocation_failure(); // No stale memory error on an unrelated invalid read.
    }
    const auto admitted = gpu_paint_prepare_page_region_edit(cold_base, edit, target, cancel);
    require(admitted.status == GpuPaintTerminalPageCandidateStatus::Prepared && admitted.receipt &&
        admitted.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::None &&
        state(admitted.receipt->archive(),{0,2,5}) == 4 && state(cold.front(),{0,2,5}) == 1 &&
        state(cold.front(),{0,2,1}) == 2, "cold read recovery changed previous painting");
}

inline void run()
{
    cold_read_rejection_regression();
    constexpr uint64_t mib = 1ull << 20u;
    constexpr uint32_t members = 2'800'000u;
    auto& memory = surface_paint_host_memory();
    struct RestoreLimit {
        uint64_t limit;
        ~RestoreLimit() { surface_paint_host_memory().set_limit(limit); }
    } restore{memory.stats().limit_bytes};
    memory.set_limit(4ull << 30u);
    const auto source = CanonicalPageSource::create_default(2, SurfacePaintState(1));
    require(bool(source), "fill budget source");
    SurfacePaintRevision revision;
    revision.mesh_revision = 1; revision.domain_revision = 1;
    const auto baseline = GpuPaintCanonicalPageBaseline::from_implicit_default(source, revision);
    auto target = revision; target.commit_revision = 1; target.stroke_id = 1;
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    GpuPaintRegionEdit edit;
    edit.validated_source_facets = 2; edit.base_revision = revision;
    // Retain real vector spare capacity, as a geometrically grown selection does.
    edit.cells.reserve(members + members / 2u);
    for (uint32_t i = 0; i < members; ++i)
        edit.cells.push_back({{0, 16, gpu_paint_region_morton_lo(selected_position(i))}, 2});

    const auto old = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel, 256u * mib);
    std::cout << "FillCommitBudget old_status=" << int(old.status)
              << " members=" << old.stats.members << " new_pages=" << old.stats.new_pages
              << " peak_bytes=" << old.peak_bytes << " error=" << old.error << '\n';
    require(old.status == GpuPaintTerminalPageCandidateStatus::Rejected && !old.receipt,
            "dense fill must exceed the old real producer quota");
    require(old.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
            old.memory_rejection.snapshot_valid && old.memory_rejection.limit_bytes == 256u * mib &&
            old.memory_rejection.used_bytes <= old.memory_rejection.limit_bytes &&
            old.memory_rejection.requested_bytes > old.memory_rejection.limit_bytes - old.memory_rejection.used_bytes &&
            std::string(old.failure_stage) == "remap_pages",
            "archive rejection lost the allocation-time private ledger or phase");
    require(old.stats.members == members && old.stats.changed_roots == 1,
            "old rejection must occur after edit traversal, inside archive preparation");
    require(state(source, {0, 0, 0}) == 1 && state(source, {1, 0, 0}) == 1,
            "rejected fill mutated predecessor");

    const auto explicit_large = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel, 1024u * mib);
    std::cout << "FillCommitBudget explicit_status=" << int(explicit_large.status)
              << " peak_bytes=" << explicit_large.peak_bytes
              << " error=" << explicit_large.error << '\n';
    require(explicit_large.status == GpuPaintTerminalPageCandidateStatus::Prepared && explicit_large.receipt,
            "1 GiB must admit the real dense Page producer");
    require(explicit_large.peak_bytes > 256u * mib && explicit_large.peak_bytes <= 1024u * mib,
            "regression must exercise actual producer overlap above 256 MiB");
    for (uint32_t i : {0u, 1u, 1023u, 987654u, members - 1u}) {
        const uint32_t position = selected_position(i);
        require(state(explicit_large.receipt->archive(), {0, 16, gpu_paint_region_morton_lo(position)}) == 2,
                "dense fill lost a selected leaf");
        require(state(explicit_large.receipt->archive(), {0, 16, gpu_paint_region_morton_lo(position ^ 1u)}) == 1,
                "dense fill changed an unselected neighbor");
    }
    const auto normal = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel);
    std::cout << "FillCommitBudget default_status=" << int(normal.status)
              << " peak_bytes=" << normal.peak_bytes << " error=" << normal.error << '\n';
    const bool default_admitted = normal.status == GpuPaintTerminalPageCandidateStatus::Prepared && normal.receipt;
    const bool specific_private_error = old.error.find("private") != std::string::npos;
    std::cout << "FillCommitBudget default_admitted=" << default_admitted
              << " specific_private_error=" << specific_private_error << '\n';
    require(default_admitted && specific_private_error,
            "commit default must independently admit 3 GiB and preserve private-budget diagnostics");
    require(normal.receipt->archive()->page_semantic_tree->identity ==
            explicit_large.receipt->archive()->page_semantic_tree->identity,
            "default and explicit budget changed final Page semantics");
    require(PageFill::cpu_sparse::kFillHostLimitBytes == 1024u * mib,
            "click preparation must retain its independent 1 GiB budget");
    require(normal.peak_bytes <= 1024u * mib,
            "raising the commit ceiling must not preallocate the enlarged budget");
    require(normal.limit_bytes == 3072u * mib &&
            normal.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::None &&
            std::string(normal.failure_stage) == "none", "successful commit retained a failure diagnostic");

    const auto before_global = memory.stats().used_bytes;
    memory.set_limit(before_global + 160u * mib);
    const auto global_denied = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel);
    memory.set_limit(4ull << 30u);
    std::cout << "FillCommitBudget global_status=" << int(global_denied.status)
              << " members=" << global_denied.stats.members << " stage=" << global_denied.failure_stage
              << " used=" << global_denied.memory_rejection.used_bytes
              << " requested=" << global_denied.memory_rejection.requested_bytes << '\n';
    require(global_denied.status == GpuPaintTerminalPageCandidateStatus::Rejected && !global_denied.receipt &&
            global_denied.stats.members == members && global_denied.stats.changed_roots == 1 &&
            std::string(global_denied.failure_stage) == "remap_pages" &&
            global_denied.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::HostBudget &&
            global_denied.memory_rejection.snapshot_valid &&
            global_denied.memory_rejection.limit_bytes == before_global + 160u * mib &&
            global_denied.memory_rejection.requested_bytes > global_denied.memory_rejection.limit_bytes -
                global_denied.memory_rejection.used_bytes && memory.stats().used_bytes == before_global,
            "larger commit bypassed global archive admission or lost its rejection snapshot");
    {
        SurfacePaintHostMemoryScope outer(1);
        const auto nested = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel);
        require(nested.status == GpuPaintTerminalPageCandidateStatus::Rejected && !nested.receipt &&
                nested.limit_bytes == 3072u * mib && nested.memory_rejection.snapshot_valid &&
                nested.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::PrivateScope &&
                nested.memory_rejection.limit_bytes == 1 && nested.memory_rejection.used_bytes == 0 &&
                nested.memory_rejection.requested_bytes == edit.cells.capacity() * sizeof(GpuPaintRegionCell) &&
                outer.valid && outer.used_bytes == 0,
                "nested rejection must describe the rejecting outer scope, not the commit ceiling");
    }
    // Boundary contract only: the dense case above provides the real >256MiB producer.
    struct OverLimitMembers final : GpuPaintRegionCellSource {
        size_t size() const noexcept override { return 1; }
        uint64_t retained_bytes() const noexcept override { return (3ull << 30u) + 1; }
        GpuPaintRegionCell at(size_t) const override { throw std::runtime_error("over-limit members traversed"); }
    };
    GpuPaintRegionEdit excessive;
    excessive.base_revision = revision; excessive.validated_source_facets = 2;
    excessive.member_source = std::make_shared<OverLimitMembers>();
    const auto capped = gpu_paint_prepare_page_region_edit(baseline, excessive, target, cancel, UINT64_MAX);
    require(capped.status == GpuPaintTerminalPageCandidateStatus::Rejected && !capped.receipt &&
            capped.limit_bytes == 3072u * mib && capped.memory_rejection.snapshot_valid &&
            capped.memory_rejection.limit_bytes == 3072u * mib &&
            capped.memory_rejection.requested_bytes == 3072u * mib + 1u && capped.stats.members == 0,
            "explicit caller override bypassed the 3GiB hard ceiling");
    cancel->store(true);
    const auto cancelled = gpu_paint_prepare_page_region_edit(baseline, edit, target, cancel);
    cancel->store(false);
    require(cancelled.status == GpuPaintTerminalPageCandidateStatus::Rejected && !cancelled.receipt &&
            cancelled.memory_rejection.kind == SurfacePaintHostMemoryRejectionKind::None &&
            memory.stats().used_bytes == before_global, "cancelled fill exposed or leaked a candidate");
    require(state(source, {0, 0, 0}) == 1, "successful or rejected candidate mutated predecessor");
    std::cout << "Page fill commit budget regression passed\n";
}
}
