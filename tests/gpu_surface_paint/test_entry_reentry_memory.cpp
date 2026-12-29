#include "PublishedPageFixture.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryBoundary.hpp"
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/LegacyAnnotationConsumerAdmission.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityEntryImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/CpuModeAdmission.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayPreparationPolicy.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <string>
#include <thread>

using GpuPaintTest::CaseMetrics;

namespace {
constexpr uint64_t mib = 1ull << 20u;
constexpr uint64_t gib = 1ull << 30u;
constexpr uint32_t facets = 12u;
// Restoring a candidate may construct bounded empty-Store control metadata.
// The retained data payload and its identity must still be shared unchanged.
constexpr uint64_t restore_metadata_limit = 64u << 10u;

void sample_host(CaseMetrics& metrics, const char* phase)
{
    metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
}

struct LedgerLimitGuard {
    uint64_t previous = surface_paint_host_memory().stats().limit_bytes;
    explicit LedgerLimitGuard(uint64_t limit) { surface_paint_host_memory().set_limit(limit); }
    ~LedgerLimitGuard() { surface_paint_host_memory().set_limit(previous); }
};

SurfacePaintHostMemoryTelemetry ample_ram()
{
    SurfacePaintHostMemoryTelemetry value;
    value.total_bytes = 16u * gib; value.available_bytes = 12u * gib; value.available_valid = true;
    return value;
}

SurfacePaintHostMemoryStats available_ledger(uint64_t limit = 4u * gib)
{
    SurfacePaintHostMemoryStats value;
    value.limit_bytes = limit;
    return value;
}

uint64_t source_nodes(unsigned depth)
{
    uint64_t count = 1u;
    for (unsigned level = 0u; level < depth; ++level) count = count * 4u + 1u;
    return count;
}

TriangleSelector::TriangleSplittingData encoded_root(unsigned depth, bool uniform)
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    data.used_states.resize(3u, false);
    const auto nibble = [&](unsigned value) {
        for (unsigned bit = 0u; bit < 4u; ++bit) data.bitstream.push_back((value >> bit) & 1u);
    };
    const auto encode = [&](auto&& self, unsigned remaining, unsigned state) -> void {
        if (remaining == 0u) {
            nibble(state << 2u); data.used_states[state] = true;
            return;
        }
        nibble(3u);
        for (unsigned child = 0u; child < 4u; ++child)
            self(self, remaining - 1u, uniform ? 1u : 1u + child % 2u);
    };
    encode(encode, depth, 1u);
    return data;
}

uint64_t input_charge(const TriangleSelector::TriangleSplittingData& data)
{
    return 4096u + data.triangles_to_split.size() * sizeof(TriangleSelector::TriangleBitStreamMapping) +
        (data.bitstream.size() + 7u) / 8u + (data.used_states.size() + 7u) / 8u;
}

GpuPaintAuthorityReloadImportRequest import_request(uint64_t nodes)
{
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id = 19u; request.facet_count = facets;
    request.new_epoch_revision = {7u, 8u, 0u, 0u};
    request.structural_node_budget = size_t(nodes);
    request.max_output_bytes = 32u * mib;
    return request;
}

GpuPaintAuthorityModelVolumeKey import_key()
{
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = 3u; key.object_id = 5u; key.volume_id = 19u; key.mesh_hash = 31u;
    return key;
}

GpuPaintEntryBudgetPlan decode_plan(const TriangleSelector::TriangleSplittingData& data,
    const SurfacePaintHostMemoryStats& ledger, uint64_t gpu_headroom)
{
    const uint64_t nodes = data.bitstream.size() / 4u;
    return gpu_paint_plan_entry_preparation(ample_ram(), ledger, input_charge(data), facets,
        data.triangles_to_split.size(), nodes, sizeof(SurfacePaintHierarchyNodeSnapshot), nodes,
        kGpuPaintEntryTaskCap, gpu_headroom);
}

GpuPaintAuthorityReloadImportReport decode(const TriangleSelector::TriangleSplittingData& data,
    GpuPaintAuthorityReloadImportRequest request, GpuPaintSparseHierarchyStoreOwner& owner)
{
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(data, request, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported, "bounded real annotation decode must succeed");
    return report;
}

void exact_nonminimal_decode(CaseMetrics& metrics)
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    const auto data = encoded_root(5u, true);
    const auto preserved = data;
    {
        GpuPaintSparseHierarchyStoreOwner owner;
        const auto report = decode(data, import_request(1u), owner);
        require(report.legacy_source_node_count == source_nodes(5u) && report.explicit_node_count == 1u &&
            report.explicit_root_count == 1u && report.semantic_equivalence_verified &&
            owner.store.identity().explicit_node_count == 1u && owner.store.undo_depth() == 0u &&
            owner.store.redo_depth() == 0u && data == preserved,
            "1365 nonminimal source nodes must fold to one exact canonical root without changing wire or history");
        sample_host(metrics, "folded_store_retained");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "folded decode owner leaked ledger bytes");
    sample_host(metrics, "folded_store_released");
}

void folded_tight_gpu(CaseMetrics& metrics)
{
    const auto data = encoded_root(5u, true);
    const auto ledger = available_ledger();
    const auto exact = gpu_paint_plan_entry_publication(ample_ram(), ledger, facets, {1u, 1u, 0u});
    const auto plan = decode_plan(data, ledger, exact.downstream_gpu_reserve);
    require(plan.admitted(),
        "nonminimal wire size must not reject GPU entry when its one-node canonical projection fits exactly");
    GpuPaintSparseHierarchyStoreOwner owner;
    auto request = import_request(1u); request.max_output_bytes = plan.private_limit;
    const auto report = decode(data, request, owner);
    const auto publication = gpu_paint_plan_entry_publication(ample_ram(), ledger, facets,
        report.retained_counts(), exact.downstream_gpu_reserve);
    require(publication.admitted() && publication.downstream_gpu_reserve == exact.downstream_gpu_reserve &&
        report.private_peak_bytes <= plan.private_limit,
        "real folded output must fit the exact GPU publication bound and finite decoder quota");
    sample_host(metrics, "exact_gpu_boundary_folded_owner");

    // Exercise the production worker's successful post-check and ownership
    // move as well as the pure planning boundary above.
    const auto before_worker = surface_paint_host_memory().stats().used_bytes;
    uint64_t token = 0u;
    require(gpu_paint_authority_annotation_token(data, token), "folded worker annotation token");
    {
        request.gpu_headroom_bytes = exact.downstream_gpu_reserve;
        GpuPaintAuthorityEntryImport task(import_key(), request, 1u, token);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool done = task.advance(data);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            done = task.advance(data);
        }
        require(done, "folded asynchronous entry did not retire within five seconds");
        GpuPaintSparseHierarchyStoreOwner worker_owner;
        GpuPaintAuthorityReloadImportReport worker_report;
        task.take(worker_owner, worker_report);
        require(worker_report.status == GpuPaintAuthorityReloadImportStatus::Imported &&
            worker_report.failure == GpuPaintEntryFailure::None && worker_owner.initialized &&
            worker_report.legacy_source_node_count == source_nodes(5u) &&
            worker_report.explicit_node_count == 1u && worker_report.explicit_root_count == 1u &&
            worker_report.downstream_gpu_reserve == exact.downstream_gpu_reserve &&
            worker_report.private_peak_bytes != 0u &&
            worker_owner.store.identity() == owner.store.identity() &&
            worker_owner.store.revision() == request.new_epoch_revision &&
            worker_owner.store.undo_depth() == 0u && worker_owner.store.redo_depth() == 0u,
            "actual folded worker must pass post-admission and transfer the exact history-free owner");
        sample_host(metrics, "actual_folded_worker_owner_transferred");
    }
    require(surface_paint_host_memory().stats().used_bytes == before_worker,
        "successful folded worker or its transferred owner leaked ledger bytes");
    sample_host(metrics, "actual_folded_worker_owner_released");
}

void folded_tight_host(CaseMetrics& metrics)
{
    const auto data = encoded_root(5u, true);
    const auto exact = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), facets, {1u, 1u, 0u});
    const auto ledger = available_ledger(exact.downstream_host_reserve + input_charge(data) + 8u * mib);
    const auto plan = decode_plan(data, ledger, UINT64_MAX);
    require(plan.admitted() && plan.private_limit >= 8u * mib &&
        plan.private_limit + plan.input_bytes + plan.downstream_host_reserve <= plan.host_headroom,
        "finite host decoder grant must reserve actual-phase minimum instead of unretained wire-derived output");
    GpuPaintSparseHierarchyStoreOwner owner;
    auto request = import_request(1u); request.max_output_bytes = plan.private_limit;
    const auto report = decode(data, request, owner);
    auto post_ledger = ledger;
    post_ledger.used_bytes = report.private_live_bytes;
    require(gpu_paint_plan_entry_publication(ample_ram(), post_ledger, facets,
        report.retained_counts()).admitted(),
        "retained decoded bytes and true canonical publication must both fit the tight host plan");
    sample_host(metrics, "tight_host_folded_owner");
}

void actual_worker_post_gpu_rejection(CaseMetrics& metrics)
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    const auto data = encoded_root(4u, false);
    const auto preserved = data;
    const uint64_t nodes = source_nodes(4u);
    const auto exact = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), facets, {1u, nodes, (nodes - 1u) / 4u});
    auto request = import_request(nodes);
    request.gpu_headroom_bytes = exact.downstream_gpu_reserve - 1u;
    uint64_t token = 0u;
    require(gpu_paint_authority_annotation_token(data, token), "worker input token");
    {
        GpuPaintAuthorityEntryImport task(import_key(), request, 1u, token);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool done = task.advance(data);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            done = task.advance(data);
        }
        require(done, "bounded asynchronous decode did not retire within five seconds");
        GpuPaintSparseHierarchyStoreOwner owner;
        GpuPaintAuthorityReloadImportReport report;
        task.take(owner, report);
        require(report.status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded &&
            report.failure == GpuPaintEntryFailure::GpuAdmission && report.completed_root_count == 1u &&
            report.explicit_node_count == nodes && report.explicit_root_count == 1u &&
            report.private_peak_bytes != 0u && report.private_live_bytes == 0u && !owner.initialized &&
            data == preserved,
            "true nonfolded GPU shortfall must reject after actual decode, release its private candidate and preserve annotation");
        sample_host(metrics, "post_gpu_rejected_and_candidate_released");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "post-GPU rejected worker leaked ledger bytes");
}

void adaptive_compact_publication(CaseMetrics& metrics)
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    // Three different binary parents with four distinct materials. The last
    // material-1 subtree is redundant and folds before publication.
    for (unsigned code : {1u, 5u, 12u, 1u, 12u, 0u, 9u, 8u, 1u, 4u, 4u})
        for (unsigned bit = 0; bit < 4; ++bit) data.bitstream.push_back((code >> bit) & 1u);
    for (unsigned state = 1; state <= 4; ++state) data.used_states[state] = true;
    const auto wire = data;
    const uint64_t row_bytes = 3u * 4u * sizeof(uint32_t);
    const uint64_t host = 576u * mib + 256u + facets * 4u + row_bytes + 8u + 7u / 4u;
    const uint64_t gpu = 576u * mib + facets * 8u + 24u + row_bytes + 8u;
    uint64_t token = 0;
    require(gpu_paint_authority_annotation_token(data, token), "adaptive entry token");
    GpuPaintSparseHierarchyStoreOwner expected;
    const auto decoded = decode(data, import_request(7u), expected);
    require(decoded.explicit_node_count == 7u && decoded.legacy_source_node_count == 9u,
        "adaptive test must retain seven logical nodes from nine wire nodes");
    require(decoded.retained_mixed_parent_count == 3u, "folded parent counted as a physical compact row");
    const std::array<uint64_t,4> paths{0u, 4u, 1u, 5u};
    for (size_t leaf = 0; leaf < paths.size(); ++leaf) {
        SurfacePaintState material = SurfacePaintState::Invalid;
        require(expected.store.hierarchy().resolve_visible_state({0u, 2u, paths[leaf]}, material) &&
            uint32_t(material) == leaf + 1u, "adaptive compact rows must retain four distinct materials");
    }
    const auto retained = decoded.retained_counts();
    const auto exact = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(host), facets, retained, gpu);
    const auto identity = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(64u * mib), facets, retained, 0u, true);
    require(identity.admitted() && identity.downstream_host_reserve == 64u * mib && identity.downstream_gpu_reserve == 0u &&
        identity.reserve.physical_compact_row_bytes == 0u, "adaptive identity-only restore reserved a compact projection");
    const auto short_host = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(host - 1u), facets, retained, gpu);
    require(exact.admitted() && exact.reserve.physical_compact_row_bytes == row_bytes &&
        exact.reserve.compact_row_reserve_bytes == row_bytes && !short_host.host_admitted && short_host.gpu_admitted,
        "decoded adaptive entry must require the exact physical host row reserve");
    std::cout << "AdaptiveRows retained_parents=" << decoded.retained_mixed_parent_count
        << " physical=" << exact.reserve.physical_compact_row_bytes << " reserve=" << exact.reserve.compact_row_reserve_bytes
        << " host_exact=" << exact.host_admitted << " host_one_short=" << short_host.host_admitted << '\n';
    for (const uint64_t room : {gpu - 1u, gpu}) {
        auto request = import_request(7u);
        request.gpu_headroom_bytes = room;
        GpuPaintAuthorityEntryImport task(import_key(), request, 1u, token);
        GpuPaintSparseHierarchyStoreOwner prior;
        decode(encoded_root(1u,true), import_request(1u), prior);
        const auto previous = prior.store.identity();
        const auto previous_hierarchy = prior.store.hierarchy_shared();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!task.advance(data)) {
            require(std::chrono::steady_clock::now() < deadline, "adaptive entry deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        GpuPaintAuthorityReloadImportReport report;
        task.take(prior, report);
        std::cout << "AdaptiveEntry logical=" << report.explicit_node_count << " wire=" << report.legacy_source_node_count
            << " host=" << report.downstream_host_reserve << " gpu=" << report.downstream_gpu_reserve
            << " headroom=" << room << " status=" << gpu_paint_authority_reload_import_status_name(report.status) << '\n';
        require(report.downstream_host_reserve == host && report.downstream_gpu_reserve == gpu &&
            data == wire, "three retained binary parents must reserve 48 compact row bytes on host and GPU");
        if (room == gpu)
            require(report.status == GpuPaintAuthorityReloadImportStatus::Imported && prior.initialized &&
                prior.store.identity() == expected.store.identity(), "exact adaptive entry did not retain the painting");
        else
            require(report.status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded &&
                report.failure == GpuPaintEntryFailure::GpuAdmission && prior.store.identity() == previous &&
                prior.store.hierarchy_shared() == previous_hierarchy &&
                report.private_live_bytes == 0u, "short adaptive entry substituted its candidate or cleared the predecessor");
    }
    sample_host(metrics, "adaptive_publication_worker");
}

void check_entry_budget_diagnostics()
{
    // Pure policy controls do not inject OS state into the worker or establish
    // that the real large asset fits a machine with less physical RAM.
    auto telemetry = ample_ram(); telemetry.available_bytes = 6u * gib;
    auto ledger = available_ledger(UINT64_MAX); ledger.used_bytes = 3u * mib;
    const uint64_t dynamic_headroom = 15u * gib / 4u;
    const uint64_t dynamic_limit = ledger.used_bytes + dynamic_headroom;
    const auto check_sample = [&](const GpuPaintEntryBudgetPlan& plan, uint64_t limit, const char* binding) {
        require(plan.host_budget.telemetry.total_bytes == telemetry.total_bytes &&
            plan.host_budget.telemetry.available_bytes == telemetry.available_bytes &&
            plan.host_budget.telemetry.available_valid && plan.host_budget.owned_bytes == ledger.used_bytes &&
            plan.host_budget.reserve_bytes == gib && plan.host_budget.cap_bytes == 8u * gib &&
            plan.host_budget.headroom_bytes == dynamic_headroom && plan.host_budget.limit_bytes == dynamic_limit &&
            plan.host_used_bytes == ledger.used_bytes && plan.host_ledger_limit_bytes == limit &&
            plan.host_selected_limit_bytes == std::min(dynamic_limit, limit) &&
            plan.host_headroom == std::min(dynamic_limit, limit) - ledger.used_bytes &&
            std::string(gpu_paint_entry_host_limit_binding_name(plan)) == binding,
            "budget diagnostics must preserve the exact decision sample and actual binding limit");
    };
    check_sample(gpu_paint_plan_entry_publication(telemetry, ledger, facets, {1u, 85u, 21u}), UINT64_MAX, "dynamic_os");
    ledger.limit_bytes = dynamic_limit - 1u;
    check_sample(gpu_paint_plan_entry_publication(telemetry, ledger, facets, {1u, 85u, 21u}), dynamic_limit - 1u, "ledger");
    ledger.limit_bytes = dynamic_limit;
    check_sample(gpu_paint_plan_entry_publication(telemetry, ledger, facets, {1u, 85u, 21u}), dynamic_limit, "equal");
    // These recorded asset counts check policy arithmetic without loading it.
    const auto large = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), 8461756u, {2420040u, 99472248u, 24263052u});
    require(large.reserve.host_fixed_bytes == 603979776u && large.reserve.root_records_bytes == 619530240u &&
        large.reserve.source_facet_bytes == 33847024u && large.reserve.compact_row_reserve_bytes == 397888992u &&
        large.reserve.compact_root_bytes == 19360320u && large.reserve.rank_bytes == 24868062u &&
        large.reserve.gpu_fixed_bytes == 603979776u && large.reserve.gpu_facet_bytes == 67694048u &&
        large.reserve.gpu_root_bytes == 58080960u && large.downstream_host_reserve == 1699474414u &&
        large.downstream_gpu_reserve == 1147004096u &&
        large.downstream_host_reserve == large.reserve.host_fixed_bytes + large.reserve.root_records_bytes +
            large.reserve.source_facet_bytes + large.reserve.compact_row_reserve_bytes + large.reserve.compact_root_bytes + large.reserve.rank_bytes &&
        large.downstream_gpu_reserve == large.reserve.gpu_fixed_bytes + large.reserve.gpu_facet_bytes +
            large.reserve.gpu_root_bytes + large.reserve.compact_row_reserve_bytes + large.reserve.compact_root_bytes,
        "reserve components must preserve every unchanged host/GPU term and recorded-count policy total");
    const auto preparation = gpu_paint_plan_entry_preparation(telemetry, ledger, 4096u, facets,
        1u, 85u, sizeof(SurfacePaintHierarchyNodeSnapshot), 85u, kGpuPaintEntryTaskCap);
    check_sample(preparation, dynamic_limit, "equal");
    require(preparation.input_bytes == 4096u && preparation.private_limit != 0u &&
        preparation.reserve.host_fixed_bytes == 576u * mib && preparation.reserve.source_facet_bytes == facets * 4u &&
        preparation.reserve.root_records_bytes == 0u && preparation.reserve.compact_row_reserve_bytes == 0u &&
        preparation.reserve.compact_root_bytes == 0u && preparation.reserve.rank_bytes == 0u &&
        preparation.downstream_host_reserve == 576u * mib + facets * 4u,
        "preparation diagnostics must preserve minimum-canonical reserve and sampled limits");
    const auto history = gpu_paint_plan_entry_publication(telemetry, ledger, 8461756u, {2420040u, 99472248u, 24263052u}, UINT64_MAX, true);
    check_sample(history, dynamic_limit, "equal");
    require(history.reserve.host_fixed_bytes == 64u * mib && history.reserve.root_records_bytes == 0u &&
        history.reserve.source_facet_bytes == 0u && history.reserve.compact_row_reserve_bytes == 0u &&
        history.reserve.compact_root_bytes == 0u && history.reserve.rank_bytes == 0u &&
        history.reserve.gpu_fixed_bytes == 0u && history.reserve.gpu_facet_bytes == 0u && history.reserve.gpu_root_bytes == 0u &&
        history.downstream_host_reserve == 64u * mib && history.downstream_gpu_reserve == 0u,
        "history-only diagnostics must clear projection terms instead of reporting unused reserve");
    const auto overflow = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), UINT64_MAX, {UINT64_MAX, UINT64_MAX, UINT64_MAX});
    require(overflow.reserve.root_records_bytes == UINT64_MAX && overflow.reserve.source_facet_bytes == UINT64_MAX &&
        overflow.reserve.physical_compact_row_bytes == UINT64_MAX &&
        overflow.reserve.compact_row_reserve_bytes == UINT64_MAX && overflow.reserve.compact_root_bytes == UINT64_MAX &&
        overflow.reserve.gpu_facet_bytes == UINT64_MAX && overflow.reserve.gpu_root_bytes == UINT64_MAX &&
        overflow.reserve.rank_bytes == UINT64_MAX / 4u && overflow.downstream_host_reserve == UINT64_MAX &&
        overflow.downstream_gpu_reserve == UINT64_MAX && !overflow.host_admitted,
        "overflow diagnostics must preserve saturation and original fail-closed admission");
    std::cout << "EntryBudgetDiagnostics binding_dynamic_os=1 binding_ledger=1 binding_equal=1 captured_decision_sample=1"
        << " reserve_components_exact=1 history_components_cleared=1 overflow_fail_closed=1 policy_only=1 actual_large_asset_loaded=0\n";
}

void publication_host_and_gpu_boundaries(CaseMetrics& metrics)
{
    check_entry_budget_diagnostics();
    GpuPaintSparseHierarchyStoreOwner owner;
    const auto report = decode(encoded_root(3u, false), import_request(source_nodes(3u)), owner);
    const auto exact = gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), facets,
        report.retained_counts());
    auto ledger = available_ledger(exact.downstream_host_reserve + 1234u);
    ledger.used_bytes = 1234u;
    require(gpu_paint_plan_entry_publication(ample_ram(), ledger, facets,
        report.retained_counts(), exact.downstream_gpu_reserve).admitted(),
        "post-decode policy must count existing owners once and accept the exact remaining host/GPU boundary");
    --ledger.limit_bytes;
    const auto host_short = gpu_paint_plan_entry_publication(ample_ram(), ledger, facets,
        report.retained_counts(), exact.downstream_gpu_reserve);
    require(!host_short.admitted() && !host_short.host_admitted && host_short.gpu_admitted,
        "one byte of true post-decode host shortfall must still reject");
    ++ledger.limit_bytes;
    const auto gpu_short = gpu_paint_plan_entry_publication(ample_ram(), ledger, facets,
        report.retained_counts(), exact.downstream_gpu_reserve - 1u);
    require(!gpu_short.admitted() && gpu_short.host_admitted && !gpu_short.gpu_admitted,
        "one byte of true post-decode GPU shortfall must still reject");
    sample_host(metrics, "real_nonfolded_store_and_simulated_policy_boundaries");
}

void known_zero_gpu_pre_rejection(CaseMetrics& metrics)
{
    const auto data = encoded_root(3u, true);
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    uint64_t token = 0u;
    require(gpu_paint_authority_annotation_token(data, token), "zero-GPU annotation token");
    {
        auto request = import_request(1u); request.gpu_headroom_bytes = 0u;
        GpuPaintAuthorityEntryImport task(import_key(), request, 1u, token);
        GpuPaintSparseHierarchyStoreOwner owner;
        const auto before_advance = surface_paint_host_memory().stats().used_bytes;
        // A preceding completed worker may still be dropping its final lane
        // lease. Wait for lane ownership, while keeping pre-copy assertions.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool done = task.advance(data);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            done = task.advance(data);
        }
        require(done, "known zero GPU headroom must reject before input freeze once the worker lane is available");
        require(surface_paint_host_memory().stats().used_bytes == before_advance,
            "zero-GPU advance must not charge input or decoded data beyond preexisting control metadata");
        GpuPaintAuthorityReloadImportReport report;
        task.take(owner, report);
        require(report.status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded &&
            report.failure == GpuPaintEntryFailure::GpuAdmission && report.completed_root_count == 0u &&
            report.private_peak_bytes == 0u && !owner.initialized,
            "pre-admission GPU failure must create no decoded owner, input-copy charge or progress");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial,
        "zero-GPU rejected task control metadata must retire with its owners");
    sample_host(metrics, "zero_gpu_rejected_before_copy");
}

void low_ram_overflow_and_fallback_guards(CaseMetrics& metrics)
{
    const auto data = encoded_root(3u, true);
    auto low = ample_ram(); low.available_bytes = gib;
    const auto denied = gpu_paint_plan_entry_preparation(low, available_ledger(), input_charge(data), facets,
        1u, source_nodes(3u), sizeof(SurfacePaintHierarchyNodeSnapshot), source_nodes(3u), kGpuPaintEntryTaskCap);
    require(!denied.host_admitted && !denied.admitted(), "real low host headroom must reject before freezing input");
    require(!gpu_paint_plan_entry_preparation(ample_ram(), available_ledger(), UINT64_MAX, UINT64_MAX,
        UINT64_MAX, UINT64_MAX, 24u, UINT64_MAX, kGpuPaintEntryTaskCap).admitted() &&
        !gpu_paint_plan_entry_publication(ample_ram(), available_ledger(), UINT64_MAX,
            {UINT64_MAX, UINT64_MAX, UINT64_MAX}).admitted(), "overflow must fail closed in both preparation phases");
    require(!gpu_paint_plan_entry_fallback(ample_ram(), available_ledger(), 8461756u, 4244886u,
        122472852u, 8u * gib).admitted &&
        gpu_paint_plan_entry_fallback(ample_ram(), available_ledger(), 1440u, 722u, 10000u, gib).admitted,
        "failed large GPU entry must not trigger unbounded CPU expansion; modest admitted fallback remains available");
    const SurfacePaintHostMemoryTelemetry recovered_memory{50'544'685'056ull, 17'481'678'848ull, true};
    const auto recovery_ledger = available_ledger(16u * gib);
    require(gpu_paint_plan_entry_fallback(recovered_memory, recovery_ledger, 8461756u, 4244886u,
        5927248u, 8u * gib, true).admitted &&
        !gpu_paint_plan_entry_fallback(recovered_memory, recovery_ledger, 8461756u, 4244886u,
            5927248u, 8u * gib).admitted,
        "bounded asynchronous CPU recovery must admit the recorded large model without relaxing synchronous tool adapters");
    require(!gpu_paint_plan_entry_fallback(low, recovery_ledger, 8461756u, 4244886u,
        5927248u, 8u * gib, true).admitted &&
        !gpu_paint_plan_entry_fallback(recovered_memory, recovery_ledger, 8461756u, 4244886u,
            UINT64_MAX, 8u * gib, true).admitted,
        "large CPU recovery ignored real memory pressure or wire-work overflow");
    // #19068. Exact input from the failed support re-entry, first and last retries.
    const auto support_recovery = [&](uint64_t device, bool streaming) {
        return gpu_paint_plan_entry_fallback(recovered_memory, recovery_ledger,
            8461756u, 4244886u, 14040492u / 4u, device, true, streaming);
    };
    const auto streamed = support_recovery(225189888u, true);
    require(streamed.admitted && streamed.stream_display && streamed.gpu_bytes == (80ull << 20) &&
        streamed.host_bytes == 2118445856u && !support_recovery(225189888u, false).admitted,
        "only a bounded display may recover the large support selector at 215 MiB");
    require(support_recovery(streamed.gpu_bytes, true).admitted &&
        !support_recovery(streamed.gpu_bytes - 1, true).admitted &&
        !support_recovery(61140992u, true).gpu_admitted &&
        !support_recovery(UINT64_MAX, true).admitted &&
        !support_recovery(8u * gib, true).stream_display &&
        !gpu_paint_plan_entry_fallback(low, recovery_ledger, 8461756u, 4244886u,
            14040492u / 4u, 225189888u, true, true).admitted &&
        !gpu_paint_plan_entry_fallback(recovered_memory, recovery_ledger, UINT64_MAX, 4244886u,
            14040492u / 4u, 225189888u, true, true).admitted,
        "streaming must preserve the fixed display reserve, unknown-device, host and overflow guards");
    // Same geometry and paint, different available RAM. Direct entry may
    // attempt allocation, while mode changes still reserve the full peak.
    const auto check_cpu_entry = [](uint64_t count, uint64_t paint_bytes, uint64_t available, bool fits) {
        const SurfacePaintHostMemoryTelemetry memory{16u * gib, available, true};
        const auto entry = gpu_paint_admit_cpu_mode(memory, {}, count, count / 2u, paint_bytes * 2u,
            UINT64_MAX, GpuPaintCpuScope::DirectEntry, 1u);
        const auto mode = gpu_paint_admit_cpu_mode(memory, {}, count, count / 2u, paint_bytes * 2u, UINT64_MAX);
        require(entry.admitted && !entry.stream_display && mode.admitted == fits &&
            entry.host_bytes == mode.host_bytes && entry.host_headroom == mode.host_headroom,
            "CPU entry must not reject a model solely on its estimated host peak");
    };
    check_cpu_entry(5'000'000, 0, 3u * gib, true);
    check_cpu_entry(5'000'000, 0, 2560u * mib, false);
    check_cpu_entry(1'000'000, 0, 2u * gib, true);
    check_cpu_entry(1'000'000, mib, 2u * gib, false);
    check_cpu_entry(12, 0, 1100u * mib, false);
    require(gpu_paint_admit_cpu_mode({}, {}, 12u, 8u, 0u, UINT64_MAX, GpuPaintCpuScope::DirectEntry).admitted &&
        !gpu_paint_admit_cpu_mode({}, {}, 12u, 8u, 0u, UINT64_MAX).admitted,
        "Missing host telemetry may only be ignored for direct CPU entry");

    // #19315. Only direct CPU entry owns the selected object's bounded
    // display. Mode changes and scene rebuilds still need both full images.
    const auto direct_entry = [&](uint64_t room, uint64_t parts) {
        return gpu_paint_admit_cpu_mode(ample_ram(), available_ledger(), 1000000u, 500000u, 50000u,
            room, GpuPaintCpuScope::DirectEntry, parts);
    };
    const auto full = direct_entry(gib, 1u);
    const auto bounded = direct_entry(80u * mib, 1u);
    const auto multipart = direct_entry(96u * mib, 2u);
    require(full.admitted && !full.stream_display && full.gpu_bytes == 64u * mib + 192u * 1050000u &&
        bounded.admitted && bounded.stream_display && bounded.gpu_bytes == 80u * mib &&
        bounded.host_bytes == full.host_bytes && bounded.host_headroom == full.host_headroom &&
        multipart.admitted && multipart.stream_display && multipart.gpu_bytes == 96u * mib &&
        !direct_entry(80u * mib - 1u, 1u).admitted && !direct_entry(96u * mib - 1u, 2u).admitted &&
        !direct_entry(96u * mib, UINT64_MAX).admitted,
        "each live selector needs its own display batch; streaming must not discount host memory");
    const auto tiny = gpu_paint_admit_cpu_mode(ample_ram(), available_ledger(), 12u, 8u, 0u, 0u,
        GpuPaintCpuScope::DirectEntry, 1u);
    const auto unknown = direct_entry(UINT64_MAX, 1u);
    require(unknown.admitted && !unknown.stream_display && unknown.gpu_bytes == full.gpu_bytes &&
        !gpu_paint_admit_cpu_mode(ample_ram(), available_ledger(), 1000000u, 500000u, 50000u, 96u * mib).admitted &&
        !tiny.admitted && !tiny.stream_display && tiny.gpu_bytes == 64u * mib + 12u * 192u &&
        gpu_paint_admit_cpu_mode(low, available_ledger(), 1000000u, 500000u, 50000u, 96u * mib,
            GpuPaintCpuScope::DirectEntry, 1u).stream_display &&
        !gpu_paint_admit_cpu_mode(low, available_ledger(), 1000000u, 500000u, 50000u, 96u * mib).admitted &&
        !gpu_paint_admit_cpu_mode(ample_ram(), available_ledger(), UINT64_MAX, 8u, 0u, 96u * mib,
            GpuPaintCpuScope::DirectEntry, 1u).admitted,
        "CPU streaming must preserve mode-switch, device and overflow guards");
    sample_host(metrics, "pure_pre_and_fallback_guards");
}

void decoder_failure_preserves_previous_owner(CaseMetrics& metrics)
{
    const auto original_data = encoded_root(1u, false);
    GpuPaintSparseHierarchyStoreOwner owner;
    decode(original_data, import_request(5u), owner);
    SurfacePaintSparseStructuralStore history_store =
        static_cast<const SurfacePaintSparseStructuralStore&>(owner.store);
    SurfacePaintHierarchySnapshot empty_snapshot;
    SurfacePaintSparseStructuralTransaction clear;
    auto next = owner.store.revision(); ++next.commit_revision; ++next.stroke_id;
    require(surface_paint_build_sparse_structural_transaction(owner.store.hierarchy().snapshot(), empty_snapshot,
        owner.store.revision(), next, {surface_paint_root_cell_key(0u)}, clear) ==
            SurfacePaintSparseStructuralStoreStatus::Applied, "predecessor clear transaction");
    SurfacePaintSparseStructuralCandidate clear_candidate;
    require(history_store.prepare_verified_shared(clear, empty_snapshot,
        std::make_shared<const SurfacePaintSparseHierarchy>(), clear_candidate) ==
            SurfacePaintSparseStructuralStoreStatus::Applied &&
        history_store.publish(clear_candidate) == SurfacePaintSparseStructuralStoreStatus::Applied &&
        history_store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied && history_store.redo_depth() == 1u,
        "predecessor must retain a real Redo branch before the failed entry");
    owner.store = std::move(history_store);
    const auto identity = owner.store.identity();
    const auto hierarchy = owner.store.hierarchy_shared();
    const auto revision = owner.store.revision();
    const auto undo = owner.store.undo_depth(), redo = owner.store.redo_depth();
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    auto request = import_request(1u); request.max_output_bytes = 1u;
    GpuPaintAuthorityReloadImportReport report;
    const auto incoming = encoded_root(5u, true);
    const auto preserved = incoming;
    require(gpu_paint_import_authority_store_from_annotation(incoming, request, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::OutputQuota &&
        report.rejected_allocation_bytes != 0u && owner.store.identity() == identity &&
        owner.store.hierarchy_shared() == hierarchy && owner.store.revision() == revision &&
        owner.store.undo_depth() == undo && owner.store.redo_depth() == redo && incoming == preserved &&
        surface_paint_host_memory().stats().used_bytes == initial,
        "finite decode quota failure must retain original owner identity, history, annotation and ledger");
    sample_host(metrics, "previous_owner_survives_failed_decode");
}

struct StoreReentryFixture {
    Model model;
    ModelVolume* volume = nullptr;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityRuntimeRestoreRequest request;
    GpuPaintSparseHierarchyStoreOwner original;
    StoreReentryFixture()
    {
        volume = model.add_object()->add_volume(make_cube(2., 2., 2.));
        volume->mmu_segmentation_facets.set_serialized(encoded_root(3u, true));
        GpuPaintAuthorityProjectReport project;
        require(registry.reset_project(model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied, "Store project reset");
        request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        request.key.project_identity = model.id().id;
        request.key.object_id = model.objects.front()->id().id;
        request.key.volume_id = volume->id().id; request.key.mesh_hash = 31u;
        request.facet_count = facets; request.new_epoch_revision = {7u, 8u, 0u, 0u};
        request.structural_node_budget = 128u;
        GpuPaintAuthorityRuntimeRestoreCandidate candidate;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, volume->mesh(), volume->mmu_segmentation_facets,
            request, candidate, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported &&
            candidate.ready && candidate.private_registry, "initial exact Store publication");
        original = candidate.store;
        registry.swap(*candidate.private_registry);
    }
};

void retained_store_reentry_under_pressure(CaseMetrics& metrics)
{
    StoreReentryFixture f;
    const auto data = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto identity = f.original.store.identity();
    const auto hierarchy = f.original.store.hierarchy_shared();
    const auto used = surface_paint_host_memory().stats().used_bytes;
    f.request.import_gpu_headroom_bytes = 0u;
    {
        LedgerLimitGuard metadata_only(used + restore_metadata_limit);
        SurfacePaintHostMemoryScope no_decode(restore_metadata_limit);
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(f.registry, f.volume->mesh(),
            f.volume->mmu_segmentation_facets, f.request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            report.published_registry_proof && !report.imported_new_epoch && !restored.entry_import &&
            restored.store.store.identity() == identity && restored.store.store.hierarchy_shared() == hierarchy &&
            restored.store.store.undo_depth() == f.original.store.undo_depth() &&
            restored.store.store.redo_depth() == f.original.store.redo_depth() &&
            no_decode.valid && no_decode.peak_bytes <= restore_metadata_limit &&
            surface_paint_host_memory().stats().used_bytes <= used + restore_metadata_limit,
            "same-session Published Store reentry must reuse retained authority with only bounded control metadata");
    }
    require(surface_paint_host_memory().stats().used_bytes == used,
        "durable Store restore metadata must retire without accumulating paint-owned bytes");
    require(f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == data,
        "Store reentry under pressure changed persisted annotation");
    sample_host(metrics, "durable_store_reused_without_new_projection");
}

// The production whole-Model gate must inspect every annotation partition even
// when no painter and no project Page task exist. A genuine Store claim clears
// its registry Page owner; no fake observation or caller-provided permission is
// used here to reproduce the post-close non-MMU retained-authority case.
void legacy_annotation_consumers_check_all_store_targets(CaseMetrics& metrics)
{
    using Target = SurfacePaintAnnotationTarget;
    for (const Target target : {Target::FdmSupports, Target::Seam, Target::FuzzySkin}) {
        Model model;
        auto* object = model.add_object();
        auto* volume = object->add_volume(make_cube(2., 2., 2.));
        auto& annotation = volume->surface_paint_annotation(target);
        const auto old_data = annotation.get_data();
        const auto old_timestamp = annotation.timestamp();
        const auto old_mmu = volume->mmu_segmentation_facets.get_data();
        const auto old_mmu_timestamp = volume->mmu_segmentation_facets.timestamp();
        std::array<GpuPaintAuthorityProjectRegistry, 4> registries{
            GpuPaintAuthorityProjectRegistry(Target::MmuSegmentation),
            GpuPaintAuthorityProjectRegistry(Target::FdmSupports),
            GpuPaintAuthorityProjectRegistry(Target::Seam),
            GpuPaintAuthorityProjectRegistry(Target::FuzzySkin)};
        std::array<GpuPaintAuthorityProjectRegistry*, 4> references{
            &registries[0], &registries[1], &registries[2], &registries[3]};
        auto& registry = registries[size_t(target)];
        GpuPaintAuthorityProjectReport project;
        require(registries[0].reset_project(model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied &&
            registry.reset_project(model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
            "all-target consumer fixture binds empty MMU and a distinct non-MMU registry");

        GpuPaintSparseHierarchyStoreOwner owner;
        auto request = import_request(128u); request.volume_id = volume->id().id;
        decode(encoded_root(1u, true), request, owner);
        SurfacePaintSparseStructuralStore history = owner.store;
        SurfacePaintHierarchySnapshot empty_snapshot;
        SurfacePaintSparseStructuralTransaction clear;
        auto next = history.revision(); ++next.commit_revision; ++next.stroke_id;
        require(surface_paint_build_sparse_structural_transaction(history.hierarchy().snapshot(), empty_snapshot,
                history.revision(), next, {surface_paint_root_cell_key(0u)}, clear) ==
                SurfacePaintSparseStructuralStoreStatus::Applied,
            "non-MMU Store fixture builds a real clear transition");
        SurfacePaintSparseStructuralCandidate cleared;
        require(history.prepare_verified_shared(clear, empty_snapshot,
                std::make_shared<const SurfacePaintSparseHierarchy>(), cleared) == SurfacePaintSparseStructuralStoreStatus::Applied &&
            history.publish(cleared) == SurfacePaintSparseStructuralStoreStatus::Applied &&
            history.undo() == SurfacePaintSparseStructuralStoreStatus::Applied && history.redo_depth() == 1u,
            "non-MMU consumer fixture retains real Store history without a Page owner");
        owner.store = std::move(history); owner.last_stroke_id = owner.store.revision().stroke_id;
        const auto hierarchy = owner.store.hierarchy_shared();
        const auto identity = owner.store.identity(); const auto revision = owner.store.revision();
        const auto undo_depth = owner.store.undo_depth(), redo_depth = owner.store.redo_depth();
        uint64_t mesh_hash = 0u;
        require(gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), mesh_hash), "actual centered consumer mesh hash");
        GpuPaintAuthorityProjectClaim claim;
        claim.key.project_identity = model.id().id; claim.key.object_id = object->id().id;
        claim.key.volume_id = volume->id().id; claim.key.mesh_hash = mesh_hash; claim.key.annotation_target = target;
        claim.authority.volume_id = volume->id().id; claim.authority.mesh_hash = mesh_hash;
        claim.authority.store_revision = revision; claim.authority.store_identity = identity;
        require(registry.claim_canonical_store(claim, owner, project) == GpuPaintAuthorityProjectStatus::Applied &&
            registry.authority_volume_count() == 1u && registries[0].authority_volume_count() == 0u &&
            gpu_paint_project_page_state(model.id().id) == GpuPaintProjectPageState::NotRequired,
            "real pending Store-only authority must exist while the global Page gate and MMU registry are empty");
        const auto same_owner_and_history = [&] {
            require(owner.store.hierarchy_shared() == hierarchy && owner.store.identity() == identity &&
                owner.store.revision() == revision && owner.store.undo_depth() == undo_depth &&
                owner.store.redo_depth() == redo_depth && volume->mmu_segmentation_facets.get_data() == old_mmu &&
                volume->mmu_segmentation_facets.timestamp() == old_mmu_timestamp &&
                registries[0].project_identity() == model.id().id && registries[0].authority_volume_count() == 0u &&
                registry.project_identity() == model.id().id && registry.authority_volume_count() == 1u,
                "consumer admission changed Model/MMU scope, exact Store owner or retained history");
            for (size_t i = 1u; i < registries.size(); ++i)
                if (i != size_t(target))
                    require(registries[i].project_identity() == 0u && registries[i].authority_volume_count() == 0u,
                        "a consumer must skip unused unbound partitions without adopting its project");
        };
        const auto pending_proof = [&] {
            uint64_t token = 0u;
            require(gpu_paint_authority_annotation_token(annotation.get_data(), token), "actual current annotation token");
            GpuPaintAuthorityProjectObservation observation;
            SurfacePaintAuthorityAdmissionToken denied;
            require(registry.observe_volume(claim.key, token, false, observation, project) == GpuPaintAuthorityProjectStatus::Ready &&
                registry.admit_volume(observation, denied, project) == GpuPaintAuthorityProjectStatus::CoreRejected &&
                project.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired,
                "the exact non-MMU publication obligation must remain pending after a denied consumer");
            GpuPaintSparseHierarchyStoreOwner retained;
            require(registry.restore_canonical_store_for_pending_publication(claim.key, owner.facet_count,
                    revision.mesh_revision, revision.domain_revision, retained, project) == GpuPaintAuthorityProjectStatus::Ready &&
                retained.store.hierarchy_shared() == hierarchy && retained.store.identity() == identity &&
                retained.store.revision() == revision && retained.store.undo_depth() == undo_depth &&
                retained.store.redo_depth() == redo_depth,
                "denied consumer must preserve the registry's exact Store owner and full Undo/Redo branch");
        };
        GpuPaintHistoryBoundary pending_boundary;
        require(!pending_boundary.capture(model, references, {15u, 3u, true, true}),
            "pending non-MMU authority must block history rebase");
        for (unsigned repeat = 0u; repeat < 3u; ++repeat) {
            GpuPaintLegacyAnnotationConsumerReport denied;
            require(!gpu_paint_admit_model_legacy_annotations(model, references, denied) &&
                denied.annotation_target == target && std::string(denied.stage) == "admit_all" &&
                denied.project_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired &&
                annotation.get_data() == old_data && annotation.timestamp() == old_timestamp,
                "shared production consumer must reject every non-MMU Store obligation without relying on Page work");
            same_owner_and_history(); pending_proof();
        }

        SurfacePaintFacetTopology topology;
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(volume->mesh().its, topology, topology_report) ==
            PaintTopologyBuildResult::Success, "non-MMU consumer exact topology");
        auto raw = std::make_shared<SurfacePaintCompatibilityTopology>();
        auto canonical = std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
        SurfacePaintCompatibilityBuildReport topology_build;
        require(gpu_paint_build_hierarchy_compatibility_topology(volume->mesh(), topology, *raw) ==
                SurfacePaintCompatibilityResult::Success &&
            surface_paint_build_canonical_compatibility_topology(*raw, *canonical, topology_build) ==
                SurfacePaintCompatibilityResult::Success,
            "non-MMU consumer canonical compatibility topology");
        GpuPaintHierarchyCompatibilityOwner compatibility;
        GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;
        warm.status = GpuPaintHierarchyCompatibilityPrewarmStatus::Ready;
        warm.result = SurfacePaintCompatibilityResult::Success; warm.volume_id = volume->id().id;
        warm.mesh_hash = mesh_hash; warm.mesh_revision = revision.mesh_revision;
        warm.facet_count = owner.facet_count; warm.topology = raw; warm.canonical_topology = canonical;
        require(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility, warm) ==
            GpuPaintHierarchyCompatibilityStatus::Prepared, "non-MMU consumer installs exact topology");
        GpuPaintHierarchyCompatibilityPrepareRequest prepare;
        prepare.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        prepare.volume_id = volume->id().id; prepare.revision = revision; prepare.store_identity = identity;
        prepare.mesh_hash = mesh_hash; prepare.source_annotation_timestamp = annotation.timestamp();
        prepare.structural_store_published = true; prepare.has_pending_work = false;
        prepare.require_live_selector_repair = false; prepare.immutable_worker_inputs = true;
        prepare.preparation_byte_limit = 24u << 20u;
        prepare.budget.max_accounted_bytes = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport compatible;
        const auto missing_cancel_status = gpu_paint_prepare_hierarchy_compatibility_candidate(
            compatibility, owner.store, volume->mesh(), prepare, candidate, compatible);
        require(missing_cancel_status == GpuPaintHierarchyCompatibilityStatus::InvalidInput &&
            !candidate.ready() && annotation.get_data() == old_data && annotation.timestamp() == old_timestamp,
            "detached Store preparation without its owned cancellation flag must reject without publishing Model");
        same_owner_and_history(); pending_proof();
        std::cout << "LegacyAnnotationConsumerStorePrepareDenied target=" << surface_paint_annotation_target_name(target)
            << " status=" << gpu_paint_hierarchy_compatibility_status_name(missing_cancel_status)
            << " reason=missing_cancellation_flag model_owner_history_registry_unchanged=1\n";
        // Detached preparation requires a lifetime-owned cancellation flag
        // even when this synchronous fixture never requests cancellation.
        std::atomic<bool> cancel_prepare{false};
        prepare.cancellation_requested = &cancel_prepare;
        const auto prepared_status = gpu_paint_prepare_hierarchy_compatibility_candidate(
            compatibility, owner.store, volume->mesh(), prepare, candidate, compatible);
        std::cout << "LegacyAnnotationConsumerStorePrepare target=" << surface_paint_annotation_target_name(target)
            << " status=" << gpu_paint_hierarchy_compatibility_status_name(prepared_status)
            << " materialization_result=" << static_cast<unsigned>(compatible.materialization_result)
            << " cancellation_owned=1 immutable_worker_inputs=1\n";
        require(prepared_status == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "non-MMU Store compatibility must actually prepare before publication");
        const auto publication = publication_for(claim, candidate);
        const auto expected = candidate.selector_data();
        require(gpu_paint_publish_hierarchy_compatibility_candidate(compatibility, candidate, owner.store,
                volume->mesh(), annotation, nullptr, compatible) == GpuPaintHierarchyCompatibilityStatus::Published &&
            annotation.get_data() == expected && !annotation.empty(), "non-MMU annotation is actually published");
        GpuPaintLegacyAnnotationConsumerReport not_recorded;
        require(!gpu_paint_admit_model_legacy_annotations(model, references, not_recorded) &&
            not_recorded.annotation_target == target &&
            not_recorded.project_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired,
            "writing Model alone must not silently discharge the registry publication obligation");
        same_owner_and_history(); pending_proof();
        auto unpublished = registry;
        require(registry.publish(publication, project) == GpuPaintAuthorityProjectStatus::Applied,
            "exact non-MMU publication receipt must reach its real registry");
        GpuPaintLegacyAnnotationConsumerReport admitted;
        require(gpu_paint_admit_model_legacy_annotations(model, references, admitted) &&
            std::string(admitted.stage) == "ready" && admitted.authority_tokens == 1u &&
            admitted.checked_targets == 2u && admitted.skipped_unbound_targets == 2u &&
            annotation.get_data() == expected, "four-target consumer may resume only after exact Model and registry publication");
        same_owner_and_history();
        GpuPaintSparseHierarchyStoreOwner restored;
        require(registry.restore_canonical_store(claim.key, owner.facet_count, revision.mesh_revision,
                revision.domain_revision, publication.authority.annotation_token, restored, project) ==
                GpuPaintAuthorityProjectStatus::Ready && restored.store.hierarchy_shared() == hierarchy &&
            restored.store.undo_depth() == undo_depth && restored.store.redo_depth() == redo_depth,
            "successful consumer must preserve the Published Store and its history instead of replacing its owner");

        Model foreign_model;
        GpuPaintAuthorityProjectRegistry foreign(target);
        require(foreign.reset_project(foreign_model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
            "nonzero foreign project scope fixture");
        auto foreign_references = references; foreign_references[size_t(target)] = &foreign;
        const auto published_timestamp = annotation.timestamp();
        GpuPaintLegacyAnnotationConsumerReport wrong_project;
        require(!gpu_paint_admit_model_legacy_annotations(model, foreign_references, wrong_project) &&
            wrong_project.annotation_target == target && std::string(wrong_project.stage) == "project_scope" &&
            wrong_project.project_report.status == GpuPaintAuthorityProjectStatus::ProjectMismatch &&
            foreign.project_identity() == foreign_model.id().id && foreign.authority_volume_count() == 0u &&
            annotation.get_data() == expected && annotation.timestamp() == published_timestamp,
            "even an empty nonzero foreign registry must be rejected and must never adopt the current project");
        same_owner_and_history();
        // A foreign Model may contain no volumes at all. If scope preflight
        // adopted it or reconciled first, it would delete the genuine Store
        // obligation and its retained Redo history from the original project.
        GpuPaintAuthorityProjectRegistry unused_mmu(Target::MmuSegmentation);
        auto foreign_model_references = references;
        foreign_model_references[0] = &unused_mmu;
        GpuPaintLegacyAnnotationConsumerReport foreign_authority;
        require(!gpu_paint_admit_model_legacy_annotations(foreign_model, foreign_model_references, foreign_authority) &&
            foreign_authority.annotation_target == target && std::string(foreign_authority.stage) == "project_scope" &&
            foreign_authority.project_report.status == GpuPaintAuthorityProjectStatus::ProjectMismatch &&
            registry.project_identity() == model.id().id && registry.authority_volume_count() == 1u &&
            unused_mmu.project_identity() == 0u && unused_mmu.authority_volume_count() == 0u &&
            annotation.get_data() == expected && annotation.timestamp() == published_timestamp,
            "a different Model must not adopt or reconcile away a foreign registry containing actual authority");
        same_owner_and_history();
        GpuPaintSparseHierarchyStoreOwner after_foreign_scope;
        require(registry.restore_canonical_store(claim.key, owner.facet_count, revision.mesh_revision,
                revision.domain_revision, publication.authority.annotation_token, after_foreign_scope, project) ==
                GpuPaintAuthorityProjectStatus::Ready && after_foreign_scope.store.hierarchy_shared() == hierarchy &&
            after_foreign_scope.store.undo_depth() == undo_depth && after_foreign_scope.store.redo_depth() == redo_depth,
            "foreign Model scope denial must leave the exact registry Store and real history available");
        require(gpu_paint_admit_model_legacy_annotations(model, references, admitted),
            "rejected foreign observation must leave the original exact registry usable");
        auto before_undo = registry;
        GpuPaintHistoryBoundary navigation;
        require(navigation.capture(model, references, {15u, 3u, true, true}),
            "published non-MMU owner must be admitted before undo");
        annotation.set_serialized({});
        require(navigation.commit(model, 3u) && navigation.changed().size() == 1u &&
            navigation.changed().front().annotation_target == target &&
            gpu_paint_admit_model_legacy_annotations(model, references, admitted) &&
            admitted.authority_tokens == 0u, "non-MMU restored model must be saveable");
        // A failed entry can restore the pre-Undo registry after Model changed.
        registry.swap(before_undo);
        auto recovery = navigation.take_recovery();
        require(!gpu_paint_admit_model_legacy_annotations(model, references, admitted) &&
                admitted.project_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch,
            "reproduce stale non-MMU owner before mode switch");
        auto pending_references = references;
        pending_references[size_t(target)] = &unpublished;
        require(recovery.recover(model, 3u, pending_references) == GpuPaintHistoryRecovery::Result::NotApplicable &&
                unpublished.authority_volume_count() == 1u &&
                !gpu_paint_admit_model_legacy_annotations(model, pending_references, admitted) &&
                admitted.project_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired,
            "even the same Store with no publication receipt cannot be retired");
        require(recovery.recover(model, 4u, references) == GpuPaintHistoryRecovery::Result::NotApplicable &&
                registry.authority_volume_count() == 1u, "recovery must not authorize a different snapshot");
        require(recovery.recover(model, 3u, references) == GpuPaintHistoryRecovery::Result::Recovered &&
                gpu_paint_admit_model_legacy_annotations(model, references, admitted) &&
                admitted.authority_tokens == 0u && annotation.get_data().bitstream.empty(),
            "only the verified stale owner is retired before CPU admission");
        require(recovery.recover(model, 3u, references) == GpuPaintHistoryRecovery::Result::NotApplicable,
            "recovery is idempotent");
        std::cout << "LegacyAnnotationConsumerStoreTarget target=" << surface_paint_annotation_target_name(target)
            << " actual_store_claim=1 no_page_owner=1 mmu_authority_empty=1 pending_rejected=1"
            << " model_only_publication_still_rejected=1 exact_model_and_registry_publication=1"
            << " original_owner_history_preserved=1 unbound_unused_not_adopted=1 foreign_nonzero_rejected=1 foreign_authority_retained=1 actual_wx_event=0\n";
    }
    sample_host(metrics, "all_annotation_store_obligations_checked_by_shared_production_consumer");
}

void retained_page_reentry_under_pressure(CaseMetrics& metrics)
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied, "Page project reset");
    auto store = projection_for(f);
    publish_projection(f, registry, store);
    const auto candidate = candidate_for(f, store);
    const auto claim = claim_for(f, candidate);
    const auto value = f.page_owner->current();
    const auto cursor = f.page_owner->history_cursor(), history = f.page_owner->history_size();
    const auto data = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto used = surface_paint_host_memory().stats().used_bytes;
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key = claim.key; request.facet_count = store.facet_count;
    request.new_epoch_revision = f.baseline.revision; request.structural_node_budget = 1024u;
    request.import_gpu_headroom_bytes = 0u;
    {
        LedgerLimitGuard metadata_only(used + restore_metadata_limit);
        SurfacePaintHostMemoryScope no_projection(restore_metadata_limit);
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            report.published_registry_proof && restored.page_owner == f.page_owner &&
            restored.page_baseline.receipt == f.baseline.receipt && !restored.entry_import &&
            !restored.compatibility.requires_compatibility_publication() &&
            f.page_owner->current() == value && f.page_owner->history_cursor() == cursor &&
            f.page_owner->history_size() == history && no_projection.valid &&
            no_projection.peak_bytes <= restore_metadata_limit &&
            surface_paint_host_memory().stats().used_bytes <= used + restore_metadata_limit,
            "Published Page reentry must preserve exact owner/history and avoid a new projection admission");
    }
    require(surface_paint_host_memory().stats().used_bytes == used,
        "durable Page restore metadata must retire without accumulating paint-owned bytes");
    require(f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == data,
        "Page reentry under pressure changed persisted annotation");
    sample_host(metrics, "durable_page_reused_without_new_projection");
}

void repeated_entry_release(CaseMetrics& metrics)
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    const auto data = encoded_root(3u, true);
    for (unsigned repeat = 0u; repeat < 32u; ++repeat) {
        {
            GpuPaintSparseHierarchyStoreOwner owner;
            decode(data, import_request(1u), owner);
            const auto receipt = owner.store.snapshot_receipt();
            const auto archive = CanonicalPageSource::create(receipt, facets);
            auto page = std::make_shared<GpuPaintCanonicalPageReceipt>();
            require(archive && GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, receipt,
                owner.store.revision(), owner.store.identity(), facets, SurfacePaintState::Unpainted, *page),
                "repeated folded Store Page projection");
            GpuPaintCanonicalStoreOwner page_owner;
            GpuPaintCanonicalStoreShadowReport shadow;
            require(page_owner.seed_store_projection(page, owner.store.revision(), owner.store.identity(),
                receipt.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
                "repeated Page owner seed");
            require(page_owner.history_size() == 0u, "reentry seed must not manufacture Undo history");
            sample_host(metrics, "repeat_store_page_retained");
        }
        require(surface_paint_host_memory().stats().used_bytes == initial,
            "repeated Store/Page entry and complete owner release accumulated paint-owned bytes");
    }
    sample_host(metrics, "32_store_page_cycles_released");
}
// Add inside the existing entry/reentry test's anonymous namespace.
void serialization_deferred_entry_preserves_native_route(CaseMetrics& metrics)
{
    Model model;
    auto* volume=model.add_object()->add_volume(make_cube(2.,2.,2.));
    volume->mmu_segmentation_facets.set_serialized(encoded_root(6u,true));
    const auto annotation=volume->mmu_segmentation_facets.get_data();
    const auto epoch=volume->mmu_segmentation_facets.timestamp();
    GpuPaintAuthorityProjectRegistry registry;GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"serialization deferred project");
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key.project_identity=model.id().id;request.key.object_id=model.objects.front()->id().id;
    request.key.volume_id=volume->id().id;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(),request.key.mesh_hash),"serialization defer actual mesh");
    request.facet_count=uint32_t(volume->mesh().facets_count());request.new_epoch_revision={7u,8u,1u,0u};
    request.structural_node_budget=128u;request.defer_legacy_import=true;
    const auto used=surface_paint_host_memory().stats().used_bytes;
    bool deferred=false;
    {
        LedgerLimitGuard metadata_only(used+restore_metadata_limit);
        SurfacePaintHostMemoryScope scope(restore_metadata_limit);
        const auto fallback=gpu_paint_plan_entry_fallback(ample_ram(),surface_paint_host_memory().stats(),
            volume->mesh().facets_count(),volume->mesh().its.vertices.size(),annotation.bitstream.size()/4u,0u);
        require(!fallback.admitted,"a bounded deferred entry must not require an unaffordable new CPU selector");
        GpuPaintAuthorityRuntimeRestoreCandidate prepared;GpuPaintAuthorityRuntimeRestoreReport report;
        const auto status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
            request,prepared,report);
        require(status==GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable&&report.legacy_import_deferred&&
            !prepared.ready&&!prepared.entry_import&&!prepared.private_registry&&!report.imported_new_epoch&&
            registry.authority_volume_count()==0u&&volume->mmu_segmentation_facets.timestamp()==epoch&&
            volume->mmu_segmentation_facets.get_data()==annotation,
            "actual serialization-time deferral must leave the native entry and exact Model value intact");
        const auto disposition=gpu_paint_entry_selector_disposition(prepared.ready,bool(prepared.entry_import),report.legacy_import_deferred);
        require(disposition==GpuPaintEntrySelectorDisposition::SerializationDeferred&&
            !gpu_paint_entry_deferred_import_may_resume(report.legacy_import_deferred,false)&&
            gpu_paint_entry_deferred_import_may_resume(report.legacy_import_deferred,true),
            "shared production disposition must retain GPU deferral until the owner callback permits import");
        require(scope.valid&&scope.peak_bytes<=restore_metadata_limit,"deferred preparation must remain bounded control metadata");
        deferred=report.legacy_import_deferred;
        std::cout<<"SerializationDeferredEntry status="<<gpu_paint_authority_runtime_restore_status_name(status)
            <<" actual_restore_deferred=1 shared_disposition_deferred=1 legacy_fallback_admitted=0"
            <<" decoder_started=0 registry_authority_count=0 metadata_scope_peak_bytes="<<scope.peak_bytes<<'\n';
    }
    metrics.sample_host("actual_serialization_deferred_native_entry_retained",surface_paint_host_memory().stats().used_bytes);
    require(deferred&&surface_paint_host_memory().stats().used_bytes==used,"deferred control owners must retire without a paint ledger leak");
    request.defer_legacy_import=false;
    GpuPaintAuthorityRuntimeRestoreCandidate prepared;GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
        request,prepared,report)==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&prepared.ready&&prepared.private_registry&&
        report.legacy_exact_value_validated&&report.legacy_semantic_equivalence_verified&&
        gpu_paint_entry_selector_disposition(prepared.ready,bool(prepared.entry_import),report.legacy_import_deferred)==
            GpuPaintEntrySelectorDisposition::Restored&&volume->mmu_segmentation_facets.timestamp()==epoch&&
        volume->mmu_segmentation_facets.get_data()==annotation,
        "later permitted owner preparation must complete the genuine exact import without a CPU fallback");
    std::cout<<"SerializationDeferredEntryResult actual_restore_defer_then_import=1 original_epoch_preserved=1"
        <<" annotation_preserved=1 shared_entry_policy=1 cpu_fallback=0 actual_wx_heartbeat=0\n";
    metrics.sample_host("deferred_entry_resumed_by_real_exact_import",surface_paint_host_memory().stats().used_bytes);
}


GpuPaintAuthorityRuntimeRestoreRequest real_entry_request(const Model& model,const ModelVolume& volume)
{
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key.project_identity=model.id().id;request.key.object_id=model.objects.front()->id().id;
    request.key.volume_id=volume.id().id;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(volume.mesh(),request.key.mesh_hash),"empty entry actual mesh hash");
    request.facet_count=uint32_t(volume.mesh().facets_count());request.new_epoch_revision={7u,8u,1u,0u};
    request.structural_node_budget=1024u;
    return request;
}

void mixed_backend_boundary(CaseMetrics& metrics)
{
    using Target = SurfacePaintAnnotationTarget;
    Model model;
    auto* object = model.add_object();
    auto* first = object->add_volume(make_cube(2., 2., 2.));
    auto* second = object->add_volume(make_cube(3., 3., 3.));
    auto* untouched = object->add_volume(make_cube(4., 4., 4.));
    GpuPaintAuthorityProjectRegistry mmu, supports(Target::FdmSupports), seam(Target::Seam), fuzzy(Target::FuzzySkin);
    GpuPaintHistoryBoundary::Registries all{&mmu, &supports, &seam, &fuzzy};
    GpuPaintAuthorityProjectReport project;
    require(mmu.reset_project(model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied, "bind mixed session");
    const auto publish = [&](ModelVolume* volume) {
        GpuPaintAuthorityRuntimeRestoreCandidate prepared;
        GpuPaintAuthorityRuntimeRestoreReport report;
        const auto request = real_entry_request(model, *volume);
        require(gpu_paint_prepare_authority_runtime_restore(mmu, volume->mesh(), volume->mmu_segmentation_facets,
            request, prepared, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported &&
            prepared.private_registry && prepared.ready, "real imported publication");
        mmu.swap(*prepared.private_registry);
    };
    for (auto* part : {first, second, untouched}) {
        part->mmu_segmentation_facets.set_serialized(encoded_root(2u, true));
        publish(part);
    }
    GpuPaintLegacyAnnotationConsumerReport admission;
    require(gpu_paint_admit_model_legacy_annotations(model, all, admission) &&
        admission.authority_tokens == 3u, "clean CPU/GPU baseline before jump");
    const GpuPaintApplicationHistoryNavigation undo{15u, 3u, true, true};
    GpuPaintHistoryBoundary transaction;
    auto previous = mmu;
    require(!transaction.capture(model, all, {15u, 3u, true, false}) &&
        transaction.capture(model, all, undo), "only proven boundary navigation may start a rebase");
    first->mmu_segmentation_facets.set_serialized(encoded_root(1u, false));
    auto broken = encoded_root(1u, true);
    broken.triangles_to_split.front().triangle_idx = 999;
    second->mmu_segmentation_facets.set_serialized(broken);
    require(!gpu_paint_valid_model_projection(model) &&
        !transaction.commit(model, 3u) && mmu.authority_volume_count() == 3u,
        "invalid second part must not detach first owner");
    second->mmu_segmentation_facets.set_serialized({});
    require(!transaction.commit(model, 4u) && mmu.authority_volume_count() == 3u,
        "reject a different stack destination");
    GpuPaintHistoryBoundary stale;
    require(!stale.capture(model, all, undo) &&
        !gpu_paint_admit_model_legacy_annotations(model, all, admission),
        "unexplained mismatch cannot become a history receipt or be saved");
    require(transaction.commit(model, 3u) && transaction.changed().size() == 2u &&
        mmu.authority_volume_count() == 1u && !transaction.commit(model, 3u),
        "consume once, replace only restored values, preserve unaffected owner");
    require(gpu_paint_admit_model_legacy_annotations(model, all, admission) && admission.authority_tokens == 1u,
        "save permitted even before painter is rebuilt");
    auto recovery = transaction.take_recovery();
    auto late_copy = previous;
    mmu.swap(late_copy);
    auto invalidated = recovery;
    auto wrong_scope = all;
    wrong_scope[3] = &seam;
    require(recovery.recover(model, 3u, wrong_scope) == GpuPaintHistoryRecovery::Result::Rejected &&
            mmu.authority_volume_count() == 3u, "late channel rejection must not partially detach owners");
    require(recovery.recover(model, 3u, all) == GpuPaintHistoryRecovery::Result::Recovered &&
            mmu.authority_volume_count() == 1u && gpu_paint_admit_model_legacy_annotations(model, all, admission),
        "retire the two exact stale owners and retain the third");
    mmu.swap(previous);
    second->mmu_segmentation_facets.set_serialized(broken);
    require(invalidated.recover(model, 3u, all) == GpuPaintHistoryRecovery::Result::Rejected &&
            mmu.authority_volume_count() == 3u, "modified target must invalidate the whole candidate");
    second->mmu_segmentation_facets.set_serialized({});
    mmu.swap(previous);
    publish(first);
    require(gpu_paint_admit_model_legacy_annotations(model, all, admission) && admission.authority_tokens == 2u,
        "fresh import from restored Model is saveable");
    GpuPaintVerifiedProjection projection;
    projection.remember(model);
    require(projection.matches(model) && !projection.matches(Model{}), "receipt is project scoped");
    untouched->seam_facets.set_serialized(encoded_root(1u, true));
    require(!projection.matches(model), "a different channel invalidates the recovery witness");
    GpuPaintHistoryBoundary redo;
    require(redo.capture(model, all, {3u, 15u, true, true}), "redo starts from the new approved projection");
    first->mmu_segmentation_facets.set_serialized(encoded_root(2u, true));
    second->mmu_segmentation_facets.set_serialized(encoded_root(2u, true));
    require(redo.commit(model, 15u) && gpu_paint_admit_model_legacy_annotations(model, all, admission),
        "redo restores actual application values without stale owner");
    sample_host(metrics, "cross_session_rebase");
}

// A cleared Page is a retained native history value, even though its persisted
// annotation is empty. It must take the durable route without fresh-empty import
// permission or a new source projection budget.
void clear_all_empty_page_reentry_preserves_history(CaseMetrics& metrics)
{
    Fixture f;
    // add_volume centers its copy. Mesh coordinates belong to publication and
    // admission keys; Page semantic identity contains facet ids, categorical
    // state/tree and revision, not mesh coordinates or a geometry hash.
    const auto original_page=f.baseline;const auto original_value=f.page_owner->current();
    const auto original_facets=f.mesh.its.indices;
    f.mesh=f.volume->mesh();
    require(gpu_paint_hierarchy_compatibility_mesh_hash(f.mesh,f.mesh_hash),"ClearAll actual centered Model mesh hash");
    const auto page=f.page_owner->current_page_baseline();
    require(original_facets.size()==f.mesh.its.indices.size()&&std::equal(original_facets.begin(),original_facets.end(),
        f.mesh.its.indices.begin(),[](const auto& a,const auto& b){return (a.array()==b.array()).all();})&&
        f.page_owner->current()==original_value&&page.receipt==original_page.receipt&&page.archive==original_page.archive&&
        page.canonical_source==original_page.canonical_source&&page.root_count==f.mesh.facets_count()&&
        page.revision==original_page.revision&&page.semantic_identity==original_page.semantic_identity&&
        page.receipt->page_semantic_identity()==original_page.semantic_identity,
        "centering keeps every indexed facet and the complete original Page authority identity unchanged");
    SurfacePaintFacetTopology topology;PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(f.mesh.its,topology,topology_report)==PaintTopologyBuildResult::Success,
        "ClearAll actual centered Model topology");
    auto raw=std::make_shared<SurfacePaintCompatibilityTopology>();
    auto canonical=std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();SurfacePaintCompatibilityBuildReport build;
    require(gpu_paint_build_hierarchy_compatibility_topology(f.mesh,topology,*raw)==SurfacePaintCompatibilityResult::Success&&
        surface_paint_build_canonical_compatibility_topology(*raw,*canonical,build)==SurfacePaintCompatibilityResult::Success,
        "ClearAll actual Model compatibility topology");
    GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;warm.status=GpuPaintHierarchyCompatibilityPrewarmStatus::Ready;
    warm.result=SurfacePaintCompatibilityResult::Success;warm.volume_id=f.volume->id().id;warm.mesh_hash=f.mesh_hash;
    warm.mesh_revision=f.baseline.revision.mesh_revision;warm.facet_count=uint32_t(f.mesh.facets_count());
    warm.topology=std::move(raw);warm.canonical_topology=std::move(canonical);
    f.compatibility=GpuPaintHierarchyCompatibilityOwner{};
    require(gpu_paint_install_hierarchy_compatibility_prewarm(f.compatibility,warm)==GpuPaintHierarchyCompatibilityStatus::Prepared,
        "ClearAll publication cache is rebuilt for the same actual Model mesh used by restore");
    const auto owner=f.page_owner;
    GpuPaintHierarchyCompatibilityCandidate painted;GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility,f.baseline,f.mesh,f.request(),painted,compatibility)==
        GpuPaintHierarchyCompatibilityStatus::Prepared&&!painted.selector_data().bitstream.empty(),
        "ClearAll CPU lifecycle starts with an actual typed painted Page compatibility value");
    const auto painted_data=painted.selector_data();const auto predecessor=owner->current();
    auto revision=f.baseline.revision;++revision.commit_revision;++revision.stroke_id;
    auto clear=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision,f.baseline.semantic_identity,*clear)==
        GpuPaintTerminalPageCandidateStatus::Prepared,"ClearAll CPU lifecycle real terminal reset receipt");
    const auto retention=owner->preflight_page_publication(clear,revision,clear->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;GpuPaintCanonicalStoreShadowReport shadow;
    require(retention.valid&&retention.predecessor_available&&retention.predecessor_fits_budget&&
        owner->publish_terminal_page_transaction(clear,revision,clear->page_semantic_identity(),8u,retention,transaction,shadow)==
            GpuPaintCanonicalStoreShadowStatus::Published&&owner->commit_page_publication(transaction),
        "ClearAll CPU lifecycle atomically retains its exact painted Undo predecessor");
    f.baseline=owner->current_page_baseline();const auto cleared=owner->current();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility,f.baseline,f.mesh,f.request(),candidate,compatibility)==
        GpuPaintHierarchyCompatibilityStatus::Prepared&&candidate.selector_data().triangles_to_split.empty()&&
        candidate.selector_data().bitstream.empty(),"ClearAll prepares the actual empty legacy publication");
    const auto claim=claim_for(f,candidate);const auto publication=publication_for(claim,candidate);
    const auto annotation_token=candidate.annotation_token();GpuPaintAuthorityProjectRegistry registry;GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied&&
        registry.claim_canonical_page(claim,owner,f.baseline,candidate,project)==GpuPaintAuthorityProjectStatus::Applied&&
        gpu_paint_publish_page_final_compatibility(f.compatibility,candidate,f.baseline,f.mesh,
            f.volume->mmu_segmentation_facets,compatibility)==GpuPaintHierarchyCompatibilityStatus::Published&&
        registry.publish(publication,project)==GpuPaintAuthorityProjectStatus::Applied,
        "ClearAll empty value is really published to both Model annotation and durable Registry");
    const auto annotation=f.volume->mmu_segmentation_facets.get_data();const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    const auto history=owner->history_size(),cursor=owner->history_cursor();const auto used=surface_paint_host_memory().stats().used_bytes;
    auto request=real_entry_request(f.model,*f.volume);request.new_epoch_revision=f.baseline.revision;
    uint64_t restore_mesh_hash=0u;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(f.volume->mesh(),restore_mesh_hash)&&
        request.key.mesh_hash==claim.key.mesh_hash&&restore_mesh_hash==claim.key.mesh_hash,
        "ClearAll publication claim, entry request and actual restore mesh must share one exact geometry hash");
    request.import_gpu_headroom_bytes=0u;
    require(!request.allow_empty_annotation_import&&history==2u&&cursor==2u&&!cleared->cpu_backed()&&!predecessor->cpu_backed(),
        "cleared native entry is not permitted to manufacture a fresh empty history-free origin");
    {
        LedgerLimitGuard metadata_only(used+restore_metadata_limit);SurfacePaintHostMemoryScope no_projection(restore_metadata_limit);
        GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport report;
        const auto status=gpu_paint_prepare_authority_runtime_restore(registry,f.volume->mesh(),f.volume->mmu_segmentation_facets,
            request,restored,report);
        std::cout<<"ClearAllCpuRestorePreconditions status="<<gpu_paint_authority_runtime_restore_status_name(status)
            <<" claim_mesh_hash="<<claim.key.mesh_hash<<" request_mesh_hash="<<request.key.mesh_hash<<" restore_mesh_hash="<<restore_mesh_hash
            <<" durable_status="<<unsigned(report.durable_status)<<" core_status="<<unsigned(report.core_status)<<" registry_status="<<unsigned(report.registry_status)
            <<" ready="<<restored.ready<<" published_registry_proof="<<report.published_registry_proof
            <<" same_owner="<<(restored.page_owner==owner)<<" same_clear_receipt="<<(restored.page_baseline.receipt==clear)
            <<" store_initialized="<<restored.store.initialized<<" entry_import="<<bool(restored.entry_import)
            <<" candidate_new_epoch="<<restored.imported_new_epoch<<" report_new_epoch="<<report.imported_new_epoch
            <<" history_preflight="<<restored.page_history_preflight.armed()<<" private_registry="<<bool(restored.private_registry)
            <<" compatibility_publication_required="<<restored.compatibility.requires_compatibility_publication()
            <<" same_current="<<(owner->current()==cleared)<<" history="<<owner->history_size()<<" expected_history="<<history
            <<" cursor="<<owner->history_cursor()<<" expected_cursor="<<cursor<<" scope_valid="<<no_projection.valid
            <<" scope_peak_bytes="<<no_projection.peak_bytes<<" scope_limit_bytes="<<restore_metadata_limit<<std::endl;
        sample_host(metrics,"clear_all_empty_restore_preconditions_observed");
        require(status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.ready&&report.published_registry_proof&&
            restored.page_owner==owner&&restored.page_baseline.receipt==clear&&!restored.store.initialized&&!restored.entry_import&&
            !restored.imported_new_epoch&&!report.imported_new_epoch&&!restored.page_history_preflight.armed()&&!restored.private_registry&&
            !restored.compatibility.requires_compatibility_publication()&&owner->current()==cleared&&
            owner->history_size()==history&&owner->history_cursor()==cursor&&no_projection.valid&&
            no_projection.peak_bytes<=restore_metadata_limit,
            "published ClearAll reentry must reuse its exact Page/history with bounded control metadata and no empty reimport or CPU projection");
        std::cout<<"ClearAllEmptyPageCpuRestore status="<<gpu_paint_authority_runtime_restore_status_name(status)
            <<" same_owner=1 same_clear_receipt=1 history="<<history<<" cursor="<<cursor
            <<" explicit_empty_import_permission=0 gpu_headroom_bytes=0 new_projection=0 model_epoch_preserved=1\n";
    }
    require(surface_paint_host_memory().stats().used_bytes==used&&f.volume->mmu_segmentation_facets.get_data()==annotation&&
        f.volume->mmu_segmentation_facets.timestamp()==epoch,"ClearAll durable restore retires metadata without mutating persisted empty paint");
    GpuPaintCanonicalStoreHistoryPreflight undo,redo;GpuPaintCanonicalPageBaseline target;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,undo,target,shadow)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&owner->commit_history_transition(undo,shadow)==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched&&owner->current()==predecessor&&
        owner->history_size()==history&&owner->history_cursor()==cursor-1u,
        "Undo after empty durable reentry must recover the exact retained painted Page and keep its Redo");
    f.baseline=owner->current_page_baseline();GpuPaintHierarchyCompatibilityCandidate recovered;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility,f.baseline,f.mesh,f.request(),recovered,compatibility)==
        GpuPaintHierarchyCompatibilityStatus::Prepared&&recovered.selector_data()==painted_data&&!owner->current()->cpu_backed(),
        "Undo after ClearAll reentry preserves the exact pre-clear colors and topology without a CPU Store");
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,redo,target,shadow)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&owner->commit_history_transition(redo,shadow)==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched&&owner->current()==cleared&&
        owner->history_size()==history&&owner->history_cursor()==cursor&&
        gpu_paint_page_close_publication_current(registry,claim.key,owner,owner->current_page_baseline(),annotation_token)&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
        "Redo recovers the exact published empty Page without replacing the Model epoch or losing either history unit");
    sample_host(metrics,"clear_all_empty_durable_reentry_and_exact_undo_redo");
}

// ClearAll and its empty imported origin have identical annotation tokens but
// distinct legitimate Page checkpoints. Reopened native strokes leave Model at
// that Published ClearAll value; application history needs its exact predecessor,
// not a guessed historical target or a newly imported empty epoch.
void clear_reentry_unpublished_history_annotation_predecessor(CaseMetrics& metrics)
{
    Model model;auto* volume=model.add_object()->add_volume(make_cube(20.,20.,20.));
    const auto& mesh=volume->mesh();auto request=real_entry_request(model,*volume);request.allow_empty_annotation_import=true;
    GpuPaintAuthorityProjectRegistry registry;GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"history predecessor actual project");
    GpuPaintAuthorityRuntimeRestoreCandidate imported;GpuPaintAuthorityRuntimeRestoreReport import_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,mesh,volume->mmu_segmentation_facets,request,imported,import_report)==
        GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&imported.ready&&imported.private_registry&&
        imported.store.store.hierarchy().explicit_node_count()==0u,"history predecessor begins at a real exact empty import");
    registry.swap(*imported.private_registry);const uint64_t model_token=import_report.annotation_token;
    const auto store_receipt=imported.store.store.snapshot_receipt();const auto archive=CanonicalPageSource::create(store_receipt,request.facet_count);
    auto origin_receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,store_receipt,imported.store.store.revision(),
        store_receipt.identity(),request.facet_count,SurfacePaintState::Unpainted,*origin_receipt),"history predecessor exact StoreProjection receipt");
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
    require(owner->seed_store_projection(origin_receipt,imported.store.store.revision(),store_receipt.identity(),
        store_receipt.hierarchy_shared(),8u,shadow)==GpuPaintCanonicalStoreShadowStatus::Seeded,"history predecessor exact Page origin");
    const auto origin=owner->current_page_baseline();
    const auto typed_brush=[&](uint32_t facet,uint32_t material){
        const auto before=owner->current_page_baseline();auto next=before.revision;++next.commit_revision;++next.stroke_id;
        const uint32_t source=before.archive->source_page_capacity;
        GpuPaintArchiveInput edit{source+before.archive->page_capacity(),{facet},{{material,1u,UINT32_MAX,0u}},{}};
        auto changed=GpuPaintWorkingPageArchive::prepare(before.archive,request.facet_count,source,{edit});
        auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(changed&&GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(changed,next,request.facet_count,
            SurfacePaintState::Unpainted,next.stroke_id,before.revision.commit_revision,before.semantic_identity,
            GpuPaintCanonicalPageAuthorityOperation::Brush,*receipt)==GpuPaintTerminalPageCandidateStatus::Prepared,
            "history predecessor typed Brush candidate advances the actual retained Page");
        auto retained=owner->preflight_page_publication(receipt,next,receipt->page_semantic_identity());GpuPaintCanonicalStorePublicationToken pending;
        require(owner->publish_terminal_page_transaction(receipt,next,receipt->page_semantic_identity(),8u,retained,pending,shadow)==
            GpuPaintCanonicalStoreShadowStatus::Published&&owner->commit_page_publication(pending),
            "history predecessor native edits remain unpublished to Model and Registry");
    };
    typed_brush(2u,4u);
    require(owner->history_size()==1u&&owner->current_page_baseline().semantic_identity!=origin.semantic_identity,
        "ClearAll has a real typed painted predecessor; clearing the unchanged empty origin would correctly be NoChange");
    SurfacePaintFacetTopology topology;PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh.its,topology,topology_report)==PaintTopologyBuildResult::Success,"history predecessor real topology");
    auto raw=std::make_shared<SurfacePaintCompatibilityTopology>();auto canonical=std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
    SurfacePaintCompatibilityBuildReport build;
    require(gpu_paint_build_hierarchy_compatibility_topology(mesh,topology,*raw)==SurfacePaintCompatibilityResult::Success&&
        surface_paint_build_canonical_compatibility_topology(*raw,*canonical,build)==SurfacePaintCompatibilityResult::Success,
        "history predecessor actual canonical compatibility topology");
    GpuPaintHierarchyCompatibilityOwner compatibility;
    GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;warm.status=GpuPaintHierarchyCompatibilityPrewarmStatus::Ready;
    warm.result=SurfacePaintCompatibilityResult::Success;warm.volume_id=volume->id().id;warm.mesh_hash=request.key.mesh_hash;
    warm.mesh_revision=origin.revision.mesh_revision;warm.facet_count=request.facet_count;warm.topology=raw;warm.canonical_topology=canonical;
    require(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility,warm)==GpuPaintHierarchyCompatibilityStatus::Prepared,
        "history predecessor installs only actual mesh topology before first native publication");
    const auto painted=owner->current_page_baseline();auto revision=painted.revision;++revision.commit_revision;++revision.stroke_id;
    auto clear_receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision,painted.semantic_identity,*clear_receipt)==
        GpuPaintTerminalPageCandidateStatus::Prepared,"history predecessor real ClearAll reset receipt");
    auto retention=owner->preflight_page_publication(clear_receipt,revision,clear_receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(owner->publish_terminal_page_transaction(clear_receipt,revision,clear_receipt->page_semantic_identity(),8u,retention,transaction,shadow)==
        GpuPaintCanonicalStoreShadowStatus::Published&&owner->commit_page_publication(transaction),"history predecessor real ClearAll history transaction");
    const auto clear=owner->current_page_baseline();std::weak_ptr<const GpuPaintCanonicalStoreValue> cleared_value=owner->current();
    std::atomic<bool> cancelled{false};GpuPaintHierarchyCompatibilityPrepareRequest prepare;
    prepare.rollout_stage=request.rollout_stage;prepare.volume_id=volume->id().id;prepare.revision=clear.revision;
    prepare.mesh_hash=request.key.mesh_hash;prepare.source_annotation_timestamp=volume->mmu_segmentation_facets.timestamp();
    prepare.structural_store_published=true;prepare.has_pending_work=false;prepare.immutable_worker_inputs=true;prepare.cancellation_requested=&cancelled;
    prepare.budget=SurfacePaintCompatibilityBudget::unlimited();prepare.budget.max_accounted_bytes=SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
    GpuPaintHierarchyCompatibilityCandidate candidate;GpuPaintHierarchyCompatibilityReport compatibility_report;
    const auto clear_prepare_status=gpu_paint_prepare_page_final_compatibility(compatibility,clear,mesh,prepare,candidate,compatibility_report);
    const auto& clear_selector=candidate.selector_data();const auto& model_selector=volume->mmu_segmentation_facets.get_data();
    std::cout<<"ClearReentryCpuClearPreparation status="<<gpu_paint_hierarchy_compatibility_status_name(clear_prepare_status)
        <<" candidate_ready="<<candidate.ready()<<" has_pending_work="<<prepare.has_pending_work
        <<" candidate_token="<<candidate.annotation_token()<<" model_token="<<model_token
        <<" candidate_roots="<<clear_selector.triangles_to_split.size()<<" model_roots="<<model_selector.triangles_to_split.size()
        <<" candidate_bits="<<clear_selector.bitstream.size()<<" model_bits="<<model_selector.bitstream.size()
        <<" candidate_used_states="<<clear_selector.used_states.size()<<" model_used_states="<<model_selector.used_states.size()<<std::endl;
    require(clear_prepare_status==GpuPaintHierarchyCompatibilityStatus::Prepared&&candidate.annotation_token()==model_token,
        "empty import origin and real ClearAll intentionally have the same exact Model token");
    GpuPaintAuthorityProjectClaim claim;claim.key=request.key;claim.authority.volume_id=request.key.volume_id;
    claim.authority.mesh_hash=request.key.mesh_hash;claim.authority.store_revision=clear.revision;claim.authority.store_identity=candidate.store_identity();
    const auto publication=publication_for(claim,candidate);
    require(registry.claim_canonical_page(claim,owner,clear,candidate,project)==GpuPaintAuthorityProjectStatus::Applied&&
        gpu_paint_publish_page_final_compatibility(compatibility,candidate,clear,mesh,volume->mmu_segmentation_facets,compatibility_report)==
            GpuPaintHierarchyCompatibilityStatus::Published&&registry.publish(publication,project)==GpuPaintAuthorityProjectStatus::Applied,
        "history predecessor publishes the actual empty ClearAll Model and Registry value while retaining the imported-origin checkpoint");
    GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport restore_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,mesh,volume->mmu_segmentation_facets,request,restored,restore_report)==
        GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.page_owner==owner&&!restored.entry_import,
        "history predecessor reopens by the real durable Page route");
    GpuPaintHierarchyCompatibilityOwner local=std::move(restored.compatibility);
    require(!local.has_published_compatibility()&&!local.requires_compatibility_publication(),
        "history predecessor test installs the actual cache-only empty ReadyDurable compatibility owner");
    const auto annotation=volume->mmu_segmentation_facets.get_data();const auto epoch=volume->mmu_segmentation_facets.timestamp();
    const Model saved_model(model);
    for(uint32_t facet=0u;facet<2u;++facet)typed_brush(facet,facet+2u);
    const auto current=owner->current();const auto target=owner->current_page_baseline();const auto history=owner->history_size(),cursor=owner->history_cursor();
    require(history==4u&&cursor==4u&&volume->mmu_segmentation_facets.get_data()==annotation&&volume->mmu_segmentation_facets.timestamp()==epoch&&
        !gpu_paint_page_close_publication_current(registry,request.key,owner,target,model_token),
        "two native edits after reentry retain the empty Model predecessor and their own publication obligation");
    std::shared_ptr<GpuPaintCanonicalStoreOwner> leased_owner;std::shared_ptr<const GpuPaintCanonicalStoreValue> leased;
    GpuPaintAuthorityCompatibilityReceipt proof;GpuPaintAuthorityProjectReport lease_report;
    require(registry.lease_published_page_checkpoint_for_painter(request.key,request.facet_count,target.revision.mesh_revision,
        target.revision.domain_revision,model_token,leased_owner,leased,proof,lease_report)!=GpuPaintAuthorityProjectStatus::Ready&&
        lease_report.core_status==SurfacePaintAuthorityObligationStatus::InvalidInput&&!leased_owner&&!leased,
        "general token-only history selection still rejects the two legitimate identical-token checkpoint targets");
    require(registry.lease_exact_published_page_checkpoint_for_painter(request.key,owner,origin,model_token,leased,proof,lease_report)==
        GpuPaintAuthorityProjectStatus::Ready&&leased&&leased->page_baseline().receipt==origin.receipt&&
        proof.proof_kind==GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin,"exact source selection preserves the genuine imported empty origin");
    leased.reset();
    require(registry.lease_exact_published_page_checkpoint_for_painter(request.key,owner,clear,model_token,leased,proof,lease_report)==
        GpuPaintAuthorityProjectStatus::Ready&&leased&&leased->page_baseline().receipt==clear.receipt&&
        proof.proof_kind==GpuPaintAuthorityCompatibilityProofKind::FullTopology,"exact source selection distinguishes the real Published ClearAll checkpoint");
    leased.reset();
    require(registry.lease_published_page_predecessor_for_painter(request.key,request.facet_count,target.revision.mesh_revision,
        target.revision.domain_revision,model_token,leased_owner,leased,proof,lease_report)==GpuPaintAuthorityProjectStatus::Ready&&
        leased_owner==owner&&leased&&leased->page_baseline().receipt==clear.receipt&&lease_report.core_status==SurfacePaintAuthorityObligationStatus::Ready,
        "Model predecessor lease uses the actual current Published record rather than guessing among equal-token history");
    leased.reset();
    GpuPaintHierarchyCompatibilityOwner prepared;std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
    GpuPaintPageHistoryAnnotationPreparationReport annotation_report;GpuPaintAuthorityProjectReport annotation_project;
    const auto used=surface_paint_host_memory().stats().used_bytes;
    {
        LedgerLimitGuard metadata_only(used+restore_metadata_limit);SurfacePaintHostMemoryScope no_projection(restore_metadata_limit);
        const auto status=gpu_paint_prepare_page_history_annotation_baseline(registry,request.key,owner,target,*volume,volume->mesh_ptr(),epoch,
            local,prepared,private_registry,annotation_report,annotation_project,compatibility_report);
        std::cout<<"ClearReentryHistoryCpu admission="<<unsigned(status)<<" reason="<<annotation_report.reason
            <<" source_revision="<<annotation_report.source_revision.commit_revision<<" target_revision="<<annotation_report.target_revision.commit_revision
            <<" current_published_predecessor="<<annotation_report.current_published_predecessor<<" baseline_rebound="<<annotation_report.baseline_rebound
            <<" registry_rebound="<<annotation_report.registry_rebound<<" scope_valid="<<no_projection.valid<<" scope_peak_bytes="<<no_projection.peak_bytes<<std::endl;
        require(status==GpuPaintHierarchyCompatibilityAdmission::Ready&&annotation_report.current_published_predecessor&&
            annotation_report.baseline_rebound&&!annotation_report.registry_rebound&&!private_registry&&
            annotation_report.source_revision==clear.revision&&annotation_report.target_revision==target.revision&&
            prepared.has_published_compatibility()&&prepared.published_annotation_matches(volume->mmu_segmentation_facets)&&
            no_projection.valid&&no_projection.peak_bytes<=restore_metadata_limit&&!owner->current()->cpu_backed(),
            "CLEAR_REENTRY_APPLICATION_HISTORY_PREDECESSOR_RED: shared production helper must prepare the exact Published empty predecessor under bounded metadata without publishing the target");
    }
    require(owner->current()==current&&owner->history_size()==history&&owner->history_cursor()==cursor&&
        volume->mmu_segmentation_facets.get_data()==annotation&&volume->mmu_segmentation_facets.timestamp()==epoch&&
        !gpu_paint_page_close_publication_current(registry,request.key,owner,target,model_token),
        "preparing application annotation baseline changes no current authority, Model, history or target publication obligation");
    GpuPaintHierarchyCompatibilityOwner exact_prepared;std::unique_ptr<GpuPaintAuthorityProjectRegistry> exact_registry;
    GpuPaintPageHistoryAnnotationPreparationReport exact_report;
    require(gpu_paint_prepare_page_history_annotation_baseline(registry,request.key,owner,clear,*volume,volume->mesh_ptr(),epoch,
        local,exact_prepared,exact_registry,exact_report,annotation_project,compatibility_report)==GpuPaintHierarchyCompatibilityAdmission::Ready&&
        exact_report.baseline_rebound&&exact_report.registry_rebound&&exact_registry&&exact_report.source_revision==clear.revision&&
        owner->current()==current,"only an exact Published target prepares a private Registry rebind, without committing the live owner");
    size_t denials=0u;
    const auto unchanged=[&](){return owner->current()==current&&owner->history_size()==history&&owner->history_cursor()==cursor;};
    const auto deny_helper=[&](GpuPaintAuthorityModelVolumeKey key,std::shared_ptr<GpuPaintCanonicalStoreOwner> expected_owner,
        std::shared_ptr<const TriangleMesh> mesh_owner,uint64_t expected_epoch,const char* reason,bool published_previous=false){
        auto output=prepared;auto output_registry=std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);const auto* sentinel=output_registry.get();
        const auto output_token=output.published_annotation_token();const auto output_epoch=output.published_annotation_timestamp();
        const auto observed=volume->mmu_segmentation_facets.get_data();const auto observed_epoch=volume->mmu_segmentation_facets.timestamp();
        GpuPaintPageHistoryAnnotationPreparationReport rejected;GpuPaintAuthorityProjectReport project_report;GpuPaintHierarchyCompatibilityReport report;
        const auto result=gpu_paint_prepare_page_history_annotation_baseline(registry,key,expected_owner,target,*volume,mesh_owner,expected_epoch,
            published_previous?prepared:local,output,output_registry,rejected,project_report,report);
        require(result==GpuPaintHierarchyCompatibilityAdmission::Rejected&&output_registry.get()==sentinel&&
            output.has_published_compatibility()&&output.published_annotation_token()==output_token&&output.published_annotation_timestamp()==output_epoch&&
            unchanged()&&volume->mmu_segmentation_facets.get_data()==observed&&volume->mmu_segmentation_facets.timestamp()==observed_epoch,
            "rejected shared history preparation must preserve both outputs and all live Model/authority/history state");
        ++denials;std::cout<<"ClearReentryHistoryDenied reason="<<reason<<" production_reason="<<rejected.reason<<" outputs_unchanged=1\n";
    };
    for(unsigned field=0u;field<4u;++field){auto key=request.key;
        if(field==0u)++key.project_identity;else if(field==1u)++key.object_id;else if(field==2u)++key.volume_id;else key.mesh_hash^=1u;
        deny_helper(key,owner,volume->mesh_ptr(),epoch,"foreign_scope");}
    deny_helper(request.key,std::make_shared<GpuPaintCanonicalStoreOwner>(),volume->mesh_ptr(),epoch,"different_owner");
    deny_helper(request.key,owner,std::make_shared<const TriangleMesh>(mesh),epoch,"equal_mesh_different_owner");
    deny_helper(request.key,owner,volume->mesh_ptr(),epoch+1u,"stale_annotation_epoch");
    {auto foreign_key=request.key;foreign_key.mesh_hash^=1u;
        deny_helper(foreign_key,owner,volume->mesh_ptr(),epoch,"published_local_foreign_mesh_hash",true);}
    auto healthy_foreign=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport foreign_report;
    require(healthy_foreign->seed_store_projection(origin_receipt,origin.revision,store_receipt.identity(),
        store_receipt.hierarchy_shared(),8u,foreign_report)==GpuPaintCanonicalStoreShadowStatus::Seeded,
        "foreign healthy owner has the same real imported StoreProjection domain");
    for(const auto& accepted:{painted,clear}){
        const auto foreign_retention=healthy_foreign->preflight_page_publication(accepted.receipt,accepted.revision,accepted.semantic_identity);
        GpuPaintCanonicalStorePublicationToken foreign_transaction;
        require(healthy_foreign->publish_terminal_page_transaction(accepted.receipt,accepted.revision,accepted.semantic_identity,8u,
            foreign_retention,foreign_transaction,foreign_report)==GpuPaintCanonicalStoreShadowStatus::Published&&
            healthy_foreign->commit_page_publication(foreign_transaction)&&healthy_foreign->page_authority_active(),
            "foreign healthy owner replays the same genuine painted predecessor and ClearAll Page authority sequence");
    }
    deny_helper(request.key,healthy_foreign,volume->mesh_ptr(),epoch,"published_local_foreign_healthy_owner",true);
    {auto output=prepared;auto output_registry=std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
        const auto* sentinel=output_registry.get();const auto output_token=output.published_annotation_token();
        const auto used_before=surface_paint_host_memory().stats().used_bytes;
        const auto rejected_before=surface_paint_host_memory().stats().rejected_bytes;
        const auto rejection_count_before=surface_paint_host_memory_thread_rejections();
        GpuPaintPageHistoryAnnotationPreparationReport pressure;GpuPaintAuthorityProjectReport pressure_project;
        GpuPaintHierarchyCompatibilityReport pressure_compatibility;
        {
            LedgerLimitGuard no_headroom(used_before);
            const auto status=gpu_paint_prepare_page_history_annotation_baseline(registry,request.key,owner,target,*volume,
                volume->mesh_ptr(),epoch,local,output,output_registry,pressure,pressure_project,pressure_compatibility);
            std::cout<<"ClearReentryHistoryPressureObserved admission="<<unsigned(status)<<" reason="<<pressure.reason
                <<" compatibility_status="<<gpu_paint_hierarchy_compatibility_status_name(pressure_compatibility.status)
                <<" rejected_bytes_before="<<rejected_before<<" rejected_bytes="<<surface_paint_host_memory().stats().rejected_bytes
                <<" rejection_count_delta="<<(surface_paint_host_memory_thread_rejections()-rejection_count_before)
                <<" used_bytes="<<surface_paint_host_memory().stats().used_bytes<<" expected_used_bytes="<<used_before
                <<" private_registry_unchanged="<<(output_registry.get()==sentinel)
                <<" private_token_unchanged="<<(output.published_annotation_token()==output_token)<<std::endl;
            require(status==GpuPaintHierarchyCompatibilityAdmission::Deferred&&
                pressure_compatibility.status==GpuPaintHierarchyCompatibilityStatus::BudgetExceeded&&
                surface_paint_host_memory_thread_rejections()-rejection_count_before>=1u&&
                surface_paint_host_memory().stats().rejected_bytes>=256u&&surface_paint_host_memory().stats().used_bytes==used_before&&
                output_registry.get()==sentinel&&output.published_annotation_token()==output_token&&unchanged()&&
                volume->mmu_segmentation_facets.get_data()==annotation&&volume->mmu_segmentation_facets.timestamp()==epoch,
                "actual tracked Published-baseline lease rejection must defer atomically and preserve both private outputs plus live authority");
        }
        GpuPaintHierarchyCompatibilityOwner recovered;std::unique_ptr<GpuPaintAuthorityProjectRegistry> recovered_registry;
        require(gpu_paint_prepare_page_history_annotation_baseline(registry,request.key,owner,target,*volume,volume->mesh_ptr(),epoch,
            local,recovered,recovered_registry,pressure,pressure_project,pressure_compatibility)==GpuPaintHierarchyCompatibilityAdmission::Ready&&
            pressure.baseline_rebound&&!pressure.registry_rebound&&!recovered_registry&&unchanged(),
            "restored real host headroom resumes the exact predecessor preparation without losing the pending history target");
        std::cout<<"ClearReentryHistoryPressure actual_tracked_lease_rejected=1 minimum_lease_bytes=256 deferred=1"
            <<" both_private_outputs_unchanged=1 model_owner_history_unchanged=1 recovered_after_budget_restore=1\n";
    }
    TriangleSelector altered(mesh);altered.set_facet(0,EnforcerBlockerType(4));volume->mmu_segmentation_facets.set_serialized(altered.serialize());
    deny_helper(request.key,owner,volume->mesh_ptr(),volume->mmu_segmentation_facets.timestamp(),"unproved_model_token");
    volume->mmu_segmentation_facets.assign(saved_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    for(unsigned field=0u;field<4u;++field){auto wrong=clear;
        if(field==0u)++wrong.revision.commit_revision;
        else if(field==1u)wrong.archive=std::make_shared<const GpuPaintWorkingPageArchive>(*clear.archive);
        else if(field==2u)wrong.receipt=std::make_shared<const GpuPaintCanonicalPageReceipt>(*clear.receipt);
        else ++wrong.root_count;
        auto output=current;auto output_proof=proof;const auto saved_token=output_proof.annotation_token;GpuPaintAuthorityProjectReport rejected;
        require(registry.lease_exact_published_page_checkpoint_for_painter(request.key,owner,wrong,model_token,output,output_proof,rejected)!=
            GpuPaintAuthorityProjectStatus::Ready&&output==current&&output_proof.annotation_token==saved_token&&unchanged(),
            "exact history source must reject stale revision, root domain or equal-content foreign control blocks atomically");++denials;
    }
    // Force genuine source retirement only after all positive history checks.
    // A retained Registry weak proof cannot resurrect an evicted Page value.
    exact_registry.reset();private_registry.reset();leased.reset();owner->set_retained_budget(1u);
    require(cleared_value.expired()&&owner->current()==current,"actual bounded history eviction retires the old ClearAll value while preserving the current native Page");
    auto expired_output=current;auto expired_proof=proof;GpuPaintAuthorityProjectReport expired_report;
    require(registry.lease_exact_published_page_checkpoint_for_painter(request.key,owner,clear,model_token,expired_output,expired_proof,expired_report)!=
        GpuPaintAuthorityProjectStatus::Ready&&expired_output==current&&volume->mmu_segmentation_facets.get_data()==annotation&&
        volume->mmu_segmentation_facets.timestamp()==epoch,"expired unretained Published source proof cannot be guessed or imported into a replacement authority");
    std::cout<<"ClearReentryHistoryCpuResult actual_empty_import_clear_publication_reentry=1 duplicated_empty_token_checkpoints=2"
        <<" generic_ambiguity_rejected=1 exact_and_model_predecessor_leases=1 shared_history_annotation_helper=1"
        <<" actual_empty_compatibility_installed=1 bounded_metadata=1 target_unpublished_preserved=1 failure_atomic_denials="<<denials
        <<" actual_history_eviction_expired_proof_rejected=1 actual_gl=0 actual_plater_wx_event=0\n";
    sample_host(metrics,"clear_reentry_shared_application_annotation_predecessor_complete");
}

void empty_annotation_enters_exact_native_origin(CaseMetrics& metrics)
{
    Model model;auto* volume=model.add_object()->add_volume(make_cube(35.,35.,35.));
    const Model original_model(model);const auto original=volume->mmu_segmentation_facets.get_data();
    const auto epoch=volume->mmu_segmentation_facets.timestamp();
    require(original.triangles_to_split.empty()&&original.bitstream.empty(),"fresh Model genuinely has an empty legacy annotation");
    GpuPaintAuthorityProjectRegistry registry;GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"empty entry real project");
    auto request=real_entry_request(model,*volume);
    GpuPaintAuthorityRuntimeRestoreCandidate legacy;GpuPaintAuthorityRuntimeRestoreReport legacy_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,legacy,legacy_report)==
        GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable&&!legacy.ready&&registry.authority_volume_count()==0u,
        "default legacy empty-entry contract must remain NotApplicable without explicit native permission");
    request.allow_empty_annotation_import=true;
    GpuPaintAuthorityRuntimeRestoreCandidate prepared;GpuPaintAuthorityRuntimeRestoreReport report;
    const auto start=std::chrono::steady_clock::now();
    const auto status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
        request,prepared,report);
    sample_host(metrics,"empty_annotation_real_runtime_restore");
    std::cout<<"EmptyAnnotationNativeEntry status="<<gpu_paint_authority_runtime_restore_status_name(status)
        <<" import_status="<<gpu_paint_authority_reload_import_status_name(report.import_status)
        <<" ready="<<prepared.ready<<" published_registry_proof="<<report.published_registry_proof
        <<" private_registry="<<bool(prepared.private_registry)<<" registry_authority_count="<<registry.authority_volume_count()
        <<" model_unchanged="<<(volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==epoch)
        <<" explicit_native_permission=1 elapsed_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<std::endl;
    require(status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&prepared.ready&&prepared.private_registry&&
        prepared.store.initialized&&prepared.store.store.hierarchy().explicit_node_count()==0u&&
        prepared.store.store.undo_depth()==0u&&prepared.store.store.redo_depth()==0u&&
        report.published_registry_proof&&report.legacy_exact_value_validated&&report.legacy_semantic_equivalence_verified&&
        volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==epoch&&
        registry.authority_volume_count()==0u,
        "empty entry must privately prepare a genuine exact Published empty origin without touching Model or live Registry");
    const auto deny=[&](GpuPaintAuthorityRuntimeRestoreRequest denied_request,GpuPaintEntryFailure expected,const char* reason){
        GpuPaintAuthorityRuntimeRestoreCandidate sentinel;sentinel.ready=true;sentinel.store=prepared.store;
        const auto hierarchy=sentinel.store.store.hierarchy_shared();GpuPaintAuthorityRuntimeRestoreReport rejected;
        const auto denied=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
            denied_request,sentinel,rejected);
        require(denied==GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected&&rejected.import_failure==expected&&
            sentinel.ready&&sentinel.store.store.hierarchy_shared()==hierarchy&&!sentinel.private_registry&&!sentinel.entry_import&&
            registry.authority_volume_count()==0u&&volume->mmu_segmentation_facets.get_data()==original&&
            volume->mmu_segmentation_facets.timestamp()==epoch,reason);
        std::cout<<"EmptyAnnotationEntryDenied reason="<<reason<<" status="<<gpu_paint_authority_runtime_restore_status_name(denied)
            <<" failure="<<gpu_paint_entry_failure_name(rejected.import_failure)<<" candidate_model_registry_unchanged=1 cpu_fallback=0\n";
    };
    auto no_gpu=request;no_gpu.import_gpu_headroom_bytes=0u;
    deny(no_gpu,GpuPaintEntryFailure::GpuAdmission,"normal_gpu_reserve_required");
    {
        LedgerLimitGuard metadata_only(surface_paint_host_memory().stats().used_bytes+restore_metadata_limit);
        deny(request,GpuPaintEntryFailure::HostAdmission,"normal_host_reserve_required");
    }
    Model malformed_model(original_model);auto* malformed=malformed_model.objects.front()->volumes.front();
    auto malformed_data=malformed->mmu_segmentation_facets.get_data();malformed_data.bitstream.push_back(false);
    malformed->mmu_segmentation_facets.set_serialized(malformed_data);const auto malformed_epoch=malformed->mmu_segmentation_facets.timestamp();
    GpuPaintAuthorityRuntimeRestoreCandidate malformed_out;malformed_out.ready=true;malformed_out.store=prepared.store;
    GpuPaintAuthorityRuntimeRestoreReport malformed_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,malformed->mesh(),malformed->mmu_segmentation_facets,request,
        malformed_out,malformed_report)==GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected&&malformed_out.ready&&
        malformed_out.store.store.hierarchy_shared()==prepared.store.store.hierarchy_shared()&&!malformed_out.private_registry&&
        registry.authority_volume_count()==0u&&malformed->mmu_segmentation_facets.get_data()==malformed_data&&
        malformed->mmu_segmentation_facets.timestamp()==malformed_epoch,
        "empty mapping with nonempty malformed bits must reject atomically even under explicit native permission");
    registry.swap(*prepared.private_registry);
    GpuPaintAuthorityProjectObservation observation;SurfacePaintAuthorityAdmissionToken admission;
    require(registry.observe_volume(request.key,report.annotation_token,false,observation,project)==GpuPaintAuthorityProjectStatus::Ready&&
        registry.admit_volume(observation,admission,project)==GpuPaintAuthorityProjectStatus::Ready,
        "installed empty origin must pass actual strict save/slice annotation admission");
    std::cout<<"EmptyAnnotationNativeEntryResult actual_empty_model=1 actual_runtime_restore=1 full_topology_prefabricated=0"
        <<" published_exact_origin=1 model_payload_epoch_preserved=1 history0=1 strict_admission=1 cpu_fallback=0"
        <<" default_legacy_unchanged=1 normal_gpu_host_reserves_enforced=1 malformed_bits_rejected=1 failure_atomic=1\n";
    sample_host(metrics,"genuine_empty_origin_installed_and_strictly_admitted");
}

std::shared_ptr<GpuPaintCanonicalStoreOwner> entry_projection_seed(const GpuPaintSparseHierarchyStoreOwner& store,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> seed={})
{
    const auto receipt=store.store.snapshot_receipt();auto archive=CanonicalPageSource::create(receipt,store.facet_count);
    auto page=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,receipt,store.store.revision(),
        receipt.identity(),store.facet_count,receipt.snapshot().default_state,*page),"import migration actual shared StoreProjection receipt");
    if(seed)seed->reset();else seed=std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport report;
    require(seed->seed_store_projection(page,store.store.revision(),receipt.identity(),receipt.hierarchy_shared(),8u,report)==
        GpuPaintCanonicalStoreShadowStatus::Seeded&&seed->current()->cpu_hierarchy_owner()==store.store.hierarchy_shared()&&
        !seed->page_authority_active()&&seed->history_size()==0u&&seed->history_cursor()==0u,
        "migration source must be the official history-free StoreProjection owner over the genuinely imported shared CPU hierarchy");
    return seed;
}

void cross_session_page_redo(CaseMetrics& metrics)
{
    Model model;
    auto* part = model.add_object()->add_volume(make_cube(2., 2., 2.));
    part->mmu_segmentation_facets.set_serialized(encoded_root(2u, true));
    auto request = real_entry_request(model, *part);
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport proof;
    require(registry.reset_project(model.id().id, proof) == GpuPaintAuthorityProjectStatus::Applied, "bind B0");
    GpuPaintAuthorityRuntimeRestoreCandidate prepared;
    GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(registry, part->mesh(), part->mmu_segmentation_facets,
        request, prepared, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported, "import B0");
    registry.swap(*prepared.private_registry);
    const auto token = report.annotation_token;
    auto owner = entry_projection_seed(prepared.store);
    const auto origin = owner->current();
    const auto baseline = owner->current_page_baseline();
    auto revision = baseline.revision;
    ++revision.commit_revision;
    ++revision.stroke_id;
    auto clear = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision, baseline.semantic_identity, *clear) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "prepare B1");
    const auto retention = owner->preflight_page_publication(clear, revision, clear->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    GpuPaintCanonicalStoreShadowReport shadow;
    require(owner->publish_terminal_page_transaction(clear, revision, clear->page_semantic_identity(),
        8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
        owner->commit_page_publication(transaction), "publish B1");
    const auto final = owner->current();
    GpuPaintCanonicalStoreHistoryPreflight undo, redo;
    GpuPaintCanonicalPageBaseline target;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo, undo, target, shadow) ==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        owner->commit_history_transition(undo, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current() == origin && owner->history_cursor() == 0 && owner->history_size() == 1, "undo to B0");
    GpuPaintSuspendedHistory branch;
    branch.registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
    branch.projection.remember(model);
    branch.origin = 15;
    require(branch.registry->retain_published_origin_page(request.key, part->mesh_ptr(), owner, token ^ 1u, proof) !=
        GpuPaintAuthorityProjectStatus::Applied &&
        branch.registry->retain_published_origin_page(request.key, part->mesh_ptr(), owner, token, proof) ==
        GpuPaintAuthorityProjectStatus::Applied, "retain only exact published projection");
    auto& page = branch.pages.emplace_back();
    page.owner = owner;
    require(owner->capture_page_history_snapshot(origin, page.history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        branch.current(model, 15) && !branch.current(model, 16), "suspended branch pins exact stack destination");
    const Model original(model);
    part->mmu_segmentation_facets.set_serialized({});
    require(!branch.current(model, 15), "a different restored projection cannot take suspended Redo");
    part->mmu_segmentation_facets.assign(original.objects.front()->volumes.front()->mmu_segmentation_facets);
    require(branch.current(model, 15), "return to exact B0");
    registry.swap(*branch.registry);
    GpuPaintAuthorityRuntimeRestoreCandidate restored;
    require(gpu_paint_prepare_authority_runtime_restore(registry, part->mesh(), part->mmu_segmentation_facets,
        request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
        restored.page_owner == owner, "reopen exact suspended Page owner");
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo, redo, target, shadow) ==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        owner->commit_history_transition(redo, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current() == final && !branch.current(model, 15), "redo restores Page-only B1 and consumes branch epoch");
    sample_host(metrics, "restored_page_only_redo");
}

void cpu_snapshot_before_first_native_import(CaseMetrics& metrics)
{
    Model model;auto* volume=model.add_object()->add_volume(make_cube(35.,35.,35.));
    const Model origin(model);const auto original=volume->mmu_segmentation_facets.get_data();
    const auto origin_epoch=volume->mmu_segmentation_facets.timestamp();
    TriangleSelector selector(volume->mesh());
    const auto apply=[&](int facet,EnforcerBlockerType state){
        const auto face=volume->mesh().its.indices.at(size_t(facet));
        const auto hit=(volume->mesh().its.vertices[size_t(face[0])]+volume->mesh().its.vertices[size_t(face[1])]+
            volume->mesh().its.vertices[size_t(face[2])])/3.f;
        selector.TriangleSelector::bucket_fill_select_triangles(hit,facet,TriangleSelector::ClippingPlane{},30.f,true,true);
        selector.seed_fill_apply_on_triangles(state);volume->mmu_segmentation_facets.set_serialized(selector.serialize());
    };
    apply(0,EnforcerBlockerType(2));const Model first(model);
    const auto first_data=volume->mmu_segmentation_facets.get_data();
    apply(4,EnforcerBlockerType(3));const Model second(model);
    require(!first_data.triangles_to_split.empty()&&volume->mmu_segmentation_facets.get_data()!=first_data&&
        original.triangles_to_split.empty()&&original.bitstream.empty(),"two original CPU bucket actions must produce distinct genuine Model snapshot values");
    GpuPaintAuthorityProjectRegistry registry;GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"CPU snapshot migration actual project");
    auto request=real_entry_request(model,*volume);request.defer_legacy_import=true;request.prepare_import_async=true;
    volume->mmu_segmentation_facets.assign(first.objects.front()->volumes.front()->mmu_segmentation_facets);
    const auto first_epoch=volume->mmu_segmentation_facets.timestamp();
    GpuPaintAuthorityRuntimeRestoreCandidate imported;GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,imported,report)==
        GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable&&report.legacy_import_deferred&&!imported.ready&&!imported.entry_import&&
        registry.authority_volume_count()==0u&&volume->mmu_segmentation_facets.get_data()==first_data&&
        volume->mmu_segmentation_facets.timestamp()==first_epoch,"first application Undo must defer exact native import during serialization");
    sample_host(metrics,"first_cpu_snapshot_serialization_deferred");
    request.defer_legacy_import=false;size_t polls=0u;bool saw_async=false;
    const auto start=std::chrono::steady_clock::now(),deadline=start+std::chrono::seconds(10);
    GpuPaintAuthorityRuntimeRestoreStatus status;
    do{
        require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"first CPU Undo exact import must retire finitely");
        status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,imported,report);
        if(status==GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport){
            saw_async=true;request.entry_import=imported.entry_import;require(bool(request.entry_import),"actual deferred exact import must retain its real task");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }while(status==GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport);
    require(status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&saw_async&&imported.ready&&imported.private_registry&&
        imported.store.initialized&&imported.store.store.undo_depth()==0u&&imported.store.store.redo_depth()==0u&&
        volume->mmu_segmentation_facets.get_data()==first_data&&volume->mmu_segmentation_facets.timestamp()==first_epoch,
        "first CPU Undo must really import its nonempty snapshot into a Published history-free native origin");
    registry.swap(*imported.private_registry);request.entry_import.reset();
    const auto retained_identity=imported.store.store.identity();const auto retained_revision=imported.store.store.revision();
    sample_host(metrics,"first_cpu_snapshot_genuine_async_import_history0");
    volume->mmu_segmentation_facets.assign(origin.objects.front()->volumes.front()->mmu_segmentation_facets);
    require(volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==origin_epoch,
        "second application Undo must load the actual original empty Model snapshot and epoch");
    request.defer_legacy_import=true;
    GpuPaintAuthorityRuntimeRestoreCandidate strict;GpuPaintAuthorityRuntimeRestoreReport strict_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,strict,strict_report)==
        GpuPaintAuthorityRuntimeRestoreStatus::HistoryNoMatch&&!strict.ready&&
        volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==origin_epoch&&
        imported.store.store.identity()==retained_identity&&imported.store.store.revision()==retained_revision,
        "without a Registry-issued application navigation lease, unknown annotation drift must still reject");
    auto seed=entry_projection_seed(imported.store);const auto seed_value=seed->current();
    std::vector<UndoRedo::Snapshot> metadata;
    for(size_t time=2u;time<=5u;++time){UndoRedo::SnapshotData data;
        data.snapshot_type=time==2u?UndoRedo::SnapshotType::EnteringGizmo:UndoRedo::SnapshotType::GizmoAction;
        metadata.emplace_back("CPU paint snapshot",time,model.id().id,data);}
    const auto navigation=gpu_paint_capture_application_history_navigation(metadata,4u,3u);
    require(navigation.valid&&!navigation.crosses_boundary,"genuine snapshot metadata must identify the second directed CPU Undo without crossing gizmo lifetime");
    uint64_t empty_token=0u,second_token=0u;
    require(gpu_paint_authority_annotation_token(original,empty_token)&&
        gpu_paint_authority_annotation_token(second.objects.front()->volumes.front()->mmu_segmentation_facets.get_data(),second_token),
        "application snapshot tokens derive from actual saved Model annotations");
    std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> context;
    require(registry.capture_imported_snapshot_navigation(request.key,request.facet_count,7u,8u,seed,navigation,3u,
        empty_token,origin_epoch,context,project)==GpuPaintAuthorityProjectStatus::Ready&&context&&
        context->source_snapshot_time()==4u&&context->target_snapshot_time()==3u&&
        context->target_annotation_token()==empty_token&&context->target_annotation_epoch()==origin_epoch,
        "actual Published import and official unchanged StoreProjection must issue the exact application snapshot lease");
    size_t capture_rejections=0u,runtime_rejections=0u;
    const auto capture_denied=[&](const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& source,const GpuPaintApplicationHistoryNavigation& nav,
        size_t active,const char* reason){
        auto output=context;
        require(registry.capture_imported_snapshot_navigation(key,request.facet_count,7u,8u,source,nav,active,
            empty_token,origin_epoch,output,project)!=GpuPaintAuthorityProjectStatus::Ready&&output==context&&
            seed->current()==seed_value&&seed->history_size()==0u&&
            volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==origin_epoch,
            "rejected snapshot capture must preserve issued output, imported seed and exact loaded Model");
        ++capture_rejections;std::cout<<"ImportedSnapshotCaptureDenied reason="<<reason<<" output_seed_model_unchanged=1\n";
    };
    capture_denied(request.key,seed,gpu_paint_capture_application_history_navigation(metadata,4u,4u),4u,"same_snapshot");
    capture_denied(request.key,seed,gpu_paint_capture_application_history_navigation(metadata,4u,99u),99u,"missing_snapshot");
    auto boundary_metadata=metadata;boundary_metadata[1].snapshot_data.snapshot_type=UndoRedo::SnapshotType::EnteringGizmo;
    capture_denied(request.key,seed,gpu_paint_capture_application_history_navigation(boundary_metadata,4u,3u),3u,"crosses_gizmo_boundary");
    capture_denied(request.key,seed,navigation,4u,"active_target_mismatch");
    for(unsigned field=0u;field<3u;++field){auto foreign=request.key;
        if(field==0u)++foreign.project_identity;else if(field==1u)++foreign.volume_id;else foreign.mesh_hash^=1u;
        capture_denied(foreign,seed,navigation,3u,field==0u?"foreign_project":field==1u?"foreign_volume":"foreign_mesh");}
    auto equal=imported.store;SurfacePaintSparseStructuralStore equal_store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(equal.store.revision(),equal.store.node_budget(),
        std::make_shared<const SurfacePaintSparseHierarchy>(equal.store.hierarchy()),equal.store.identity(),equal_store)==
            SurfacePaintSparseStructuralStoreStatus::Applied,"migration independent equal hierarchy control");
    equal.store=std::move(equal_store);capture_denied(request.key,entry_projection_seed(equal),navigation,3u,"equal_hierarchy_different_owner");
    const auto runtime_denied=[&](GpuPaintAuthorityRuntimeRestoreRequest invalid,const char* reason){
        const auto data=volume->mmu_segmentation_facets.get_data();const auto epoch=volume->mmu_segmentation_facets.timestamp();
        GpuPaintAuthorityRuntimeRestoreCandidate output;output.ready=true;output.store=imported.store;
        GpuPaintAuthorityRuntimeRestoreReport rejected;
        const auto denied=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,invalid,output,rejected);
        GpuPaintAuthorityProjectObservation observation;SurfacePaintAuthorityAdmissionToken admission;
        require(denied==GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected&&output.ready&&
            output.store.store.hierarchy_shared()==imported.store.store.hierarchy_shared()&&!output.private_registry&&!output.entry_import&&
            registry.observe_volume(request.key,report.annotation_token,false,observation,project)==GpuPaintAuthorityProjectStatus::Ready&&
            registry.admit_volume(observation,admission,project)==GpuPaintAuthorityProjectStatus::Ready&&
            seed->current()==seed_value&&seed->history_size()==0u&&volume->mmu_segmentation_facets.get_data()==data&&
            volume->mmu_segmentation_facets.timestamp()==epoch,
            "stale application lease must reject atomically before live import retirement or output replacement");
        ++runtime_rejections;std::cout<<"ImportedSnapshotRuntimeDenied reason="<<reason<<" status="
            <<gpu_paint_authority_runtime_restore_status_name(denied)<<" output_seed_model_registry_unchanged=1\n";
    };
    request.imported_snapshot_navigation=context;request.application_snapshot_time=3u;
    {
        auto no_gpu=request;no_gpu.defer_legacy_import=false;no_gpu.import_gpu_headroom_bytes=0u;
        GpuPaintAuthorityRuntimeRestoreCandidate output;output.ready=true;output.store=imported.store;
        GpuPaintAuthorityRuntimeRestoreReport failed;
        const auto denied=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
            no_gpu,output,failed);
        GpuPaintAuthorityProjectObservation observation;SurfacePaintAuthorityAdmissionToken admission;
        require(denied==GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected&&failed.import_failure==GpuPaintEntryFailure::GpuAdmission&&
            !failed.imported_snapshot_reseeded&&output.ready&&output.store.store.hierarchy_shared()==imported.store.store.hierarchy_shared()&&
            !output.private_registry&&!output.entry_import&&seed->current()==seed_value&&
            registry.observe_volume(request.key,report.annotation_token,false,observation,project)==GpuPaintAuthorityProjectStatus::Ready&&
            registry.admit_volume(observation,admission,project)==GpuPaintAuthorityProjectStatus::Ready&&
            volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==origin_epoch,
            "qualified CPU snapshot target budget failure must retain the old live import and exact loaded Model atomically");
        std::cout<<"ImportedSnapshotTargetBudgetDenied qualified_context=1 normal_gpu_reserve=1 old_registry_seed_output_model_preserved=1"
            <<" target_import_not_installed=1 cpu_fallback_not_executed=1 actual_gizmo_fallback_classification=0\n";
    }
    auto wrong_active=request;wrong_active.application_snapshot_time=4u;runtime_denied(wrong_active,"active_cursor_changed");
    require(volume->mmu_segmentation_facets.set_serialized(second.objects.front()->volumes.front()->mmu_segmentation_facets.get_data())&&
        volume->mmu_segmentation_facets.set_serialized(original)&&volume->mmu_segmentation_facets.get_data()==original&&
        volume->mmu_segmentation_facets.timestamp()!=origin_epoch,
        "stale epoch control must actually mutate away and back through public setters while retaining the exact target payload");
    runtime_denied(request,"target_epoch_changed");
    volume->mmu_segmentation_facets.assign(second.objects.front()->volumes.front()->mmu_segmentation_facets);
    runtime_denied(request,"target_annotation_token_changed");
    volume->mmu_segmentation_facets.assign(first.objects.front()->volumes.front()->mmu_segmentation_facets);
    require(volume->mmu_segmentation_facets.get_data()==first_data&&volume->mmu_segmentation_facets.timestamp()==first_epoch,
        "stale target lease must also be tested against the genuine currently Published source Model snapshot");
    runtime_denied(request,"target_changed_back_to_published_source");
    volume->mmu_segmentation_facets.assign(origin.objects.front()->volumes.front()->mmu_segmentation_facets);
    auto stale_seed=entry_projection_seed(imported.store);std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> stale_context;
    require(registry.capture_imported_snapshot_navigation(request.key,request.facet_count,7u,8u,stale_seed,navigation,3u,
        empty_token,origin_epoch,stale_context,project)==GpuPaintAuthorityProjectStatus::Ready,"fresh genuine context for seed epoch invalidation");
    stale_seed=entry_projection_seed(imported.store,stale_seed);auto stale_request=request;stale_request.imported_snapshot_navigation=stale_context;
    runtime_denied(stale_request,"source_seed_epoch_changed");
    const auto future_navigation=gpu_paint_capture_application_history_navigation(metadata,4u,5u);
    std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> old_future;
    require(registry.capture_imported_snapshot_navigation(request.key,request.facet_count,7u,8u,seed,future_navigation,5u,
        second_token,second.objects.front()->volumes.front()->mmu_segmentation_facets.timestamp(),old_future,project)==
            GpuPaintAuthorityProjectStatus::Ready,"independent real later snapshot lease before old import record replacement");
    GpuPaintAuthorityRuntimeRestoreCandidate deferred;GpuPaintAuthorityRuntimeRestoreReport deferred_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,deferred,deferred_report)==
        GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable&&deferred_report.legacy_import_deferred&&!deferred.ready&&
        registry.authority_volume_count()==1u&&seed->current()==seed_value,
        "proved second CPU Undo still defers native work while application serialization is active");
    request.defer_legacy_import=false;GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport second_report;
    const auto restore_start=std::chrono::steady_clock::now();
    const auto second_status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
        request,restored,second_report);
    require(second_status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&second_report.imported_snapshot_reseeded&&
        restored.ready&&restored.private_registry&&restored.store.initialized&&restored.store.store.hierarchy().explicit_node_count()==0u&&
        restored.store.store.undo_depth()==0u&&restored.store.store.redo_depth()==0u&&
        volume->mmu_segmentation_facets.get_data()==original&&volume->mmu_segmentation_facets.timestamp()==origin_epoch&&
        imported.store.store.identity()==retained_identity&&imported.store.store.revision()==retained_revision&&seed->current()==seed_value,
        "proved application CPU snapshot preceding the first import privately prepares its exact empty epoch without mutating old owners");
    registry.swap(*restored.private_registry);
    std::cout<<"CpuSnapshotImportBoundary first_import="<<gpu_paint_authority_runtime_restore_status_name(status)
        <<" first_async_observed="<<saw_async<<" first_import_polls="<<polls<<" imported_undo_depth="<<imported.store.store.undo_depth()
        <<" imported_redo_depth="<<imported.store.store.redo_depth()<<" second_restore="<<gpu_paint_authority_runtime_restore_status_name(second_status)
        <<" exact_empty_model=1 epoch_preserved=1 retained_import_unchanged=1 private_reseed=1 no_context_still_rejected=1"
        <<" captured_navigation_not_fabricated=1 capture_rejections="<<capture_rejections<<" runtime_rejections="<<runtime_rejections
        <<" second_restore_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-restore_start).count()<<'\n';
    sample_host(metrics,"second_cpu_snapshot_restored_with_registry_issued_navigation");
    volume->mmu_segmentation_facets.assign(second.objects.front()->volumes.front()->mmu_segmentation_facets);
    auto stale_record_request=request;stale_record_request.imported_snapshot_navigation=old_future;stale_record_request.application_snapshot_time=5u;
    GpuPaintAuthorityRuntimeRestoreCandidate unchanged;unchanged.ready=true;unchanged.store=restored.store;
    GpuPaintAuthorityRuntimeRestoreReport stale_record_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,stale_record_request,
        unchanged,stale_record_report)==GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected&&unchanged.ready&&
        unchanged.store.store.hierarchy_shared()==restored.store.store.hierarchy_shared()&&!unchanged.private_registry,
        "issued later navigation from the retired import record must reject after actual private replacement was installed");
    volume->mmu_segmentation_facets.assign(origin.objects.front()->volumes.front()->mmu_segmentation_facets);
    auto current_store=restored.store;auto current_seed=entry_projection_seed(current_store);size_t active=3u;
    for(size_t destination=4u;destination<=5u;++destination){
        const Model& saved=destination==4u?first:second;
        volume->mmu_segmentation_facets.assign(saved.objects.front()->volumes.front()->mmu_segmentation_facets);
        const auto data=volume->mmu_segmentation_facets.get_data();const auto epoch=volume->mmu_segmentation_facets.timestamp();uint64_t token=0u;
        require(gpu_paint_authority_annotation_token(data,token),"real CPU Redo Model token");
        const auto redo=gpu_paint_capture_application_history_navigation(metadata,active,destination);
        std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> redo_context;
        require(registry.capture_imported_snapshot_navigation(request.key,request.facet_count,7u,8u,current_seed,redo,destination,
            token,epoch,redo_context,project)==GpuPaintAuthorityProjectStatus::Ready,"actual consecutive CPU Redo captures a fresh exact navigation lease");
        request.imported_snapshot_navigation=redo_context;request.application_snapshot_time=destination;request.entry_import.reset();
        GpuPaintAuthorityRuntimeRestoreCandidate redone;GpuPaintAuthorityRuntimeRestoreReport redo_report;
        const auto deadline_redo=std::chrono::steady_clock::now()+std::chrono::seconds(10);size_t redo_polls=0u;
        GpuPaintAuthorityRuntimeRestoreStatus redo_status;
        do{
            require(++redo_polls<=10000u&&std::chrono::steady_clock::now()<deadline_redo,"actual CPU snapshot Redo import must retire finitely");
            redo_status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,redone,redo_report);
            if(redo_status==GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport){request.entry_import=redone.entry_import;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));}
        }while(redo_status==GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport);
        require(redo_status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&redo_report.imported_snapshot_reseeded&&redone.ready&&
            redone.private_registry&&redone.store.store.undo_depth()==0u&&redone.store.store.redo_depth()==0u&&
            volume->mmu_segmentation_facets.get_data()==data&&volume->mmu_segmentation_facets.timestamp()==epoch,
            "both real CPU snapshot Redos must privately restore exact colors and epochs without fabricating internal edit history");
        registry.swap(*redone.private_registry);current_store=redone.store;current_seed=entry_projection_seed(current_store);active=destination;
        std::cout<<"CpuSnapshotImportRedo target="<<destination<<" status="<<gpu_paint_authority_runtime_restore_status_name(redo_status)
            <<" real_async_polls="<<redo_polls<<" exact_model_epoch=1 new_internal_history=0\n";
        sample_host(metrics,"cpu_snapshot_redo_exact_new_import_epoch");
    }
    require(volume->mmu_segmentation_facets.get_data()==second.objects.front()->volumes.front()->mmu_segmentation_facets.get_data()&&
        current_seed->history_size()==0u&&seed->current()==seed_value&&seed->history_size()==0u,
        "migration preserves both CPU edits after Redo and keeps the externally retained old import unchanged");
    std::cout<<"CpuSnapshotImportBoundaryResult real_cpu_bucket_actions=2 actual_model_snapshots=1 undo_first_async_import=1"
        <<" undo_second_empty=1 redo2=1 registry_issued_context=1 default_unknown_strict=1 stale_record_rejected=1"
        <<" output_model_registry_atomic=1 actual_plater_wx=0\n";

}

enum class ControlledDecodeRefreshMode { Recover, Pressure, Missing, Cancel, OversizedGrant };

struct ControlledDecodeRefresh {
    ControlledDecodeRefreshMode mode = ControlledDecodeRefreshMode::Recover;
    uint64_t initial_limit = 48u * mib;
    uint64_t hard_limit = 128u * mib;
    size_t calls = 0u;
    GpuPaintEntryDecodeCheckpoint first, progressed, last_checkpoint;
    uint64_t first_grant = 0u, last_grant = 0u;
    std::atomic<bool>* cancellation = nullptr;

    static uint64_t refresh(void* context, const GpuPaintEntryDecodeCheckpoint& checkpoint) noexcept
    {
        auto& probe = *static_cast<ControlledDecodeRefresh*>(context);
        const bool first = probe.calls++ == 0u;
        probe.last_checkpoint = checkpoint;
        if (first) probe.first = checkpoint;
        else if (probe.progressed.source_node_count == 0u && checkpoint.source_node_count > 0u &&
                 checkpoint.completed_root_count == 0u)
            probe.progressed = checkpoint;
        if (probe.mode == ControlledDecodeRefreshMode::Cancel && probe.cancellation) {
            probe.cancellation->store(true, std::memory_order_relaxed);
            probe.first_grant = probe.last_grant = checkpoint.private_limit_bytes;
            return checkpoint.private_limit_bytes;
        }
        auto telemetry = ample_ram();
        if (first) {
            // A finite real decoder uses the same policy with controlled RAM.
            // Its first sample keeps the initial grant; recovery is available
            // only after source visits and private allocations have occurred.
            const uint64_t remaining = probe.initial_limit > checkpoint.private_live_bytes ?
                probe.initial_limit - checkpoint.private_live_bytes : 0u;
            const uint64_t required_headroom = 603979824u + remaining; // 576 MiB + 12 facets * 4.
            telemetry.available_bytes = gib + (required_headroom * 4u + 2u) / 3u;
        } else if (probe.mode == ControlledDecodeRefreshMode::Pressure) {
            telemetry.available_bytes = gib;
        } else if (probe.mode == ControlledDecodeRefreshMode::Missing) {
            telemetry = {0u, 0u, false};
        }
        const auto plan = gpu_paint_plan_entry_continuation(telemetry,
            surface_paint_host_memory().stats(), facets, checkpoint.private_live_bytes, probe.hard_limit);
        const uint64_t grant = probe.mode == ControlledDecodeRefreshMode::OversizedGrant ? UINT64_MAX : plan.private_limit;
        if (first) probe.first_grant = grant;
        probe.last_grant = grant;
        return grant;
    }
};

GpuPaintAuthorityReloadImportRequest controlled_decode_request(uint64_t nodes, ControlledDecodeRefresh& probe)
{
    auto request = import_request(nodes);
    request.max_output_bytes = probe.initial_limit;
    request.decode_output_hard_limit_bytes = probe.hard_limit;
    request.refresh_host_budget = true;
    request.decode_budget_refresh = &ControlledDecodeRefresh::refresh;
    request.decode_budget_context = &probe;
    return request;
}

void live_decode_recovers_inside_long_root(CaseMetrics& metrics)
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    LedgerLimitGuard finite_ledger(8u * gib);
    const auto data = encoded_root(10u, false), preserved = data;
    {
        GpuPaintSparseHierarchyStoreOwner expected;
        auto reference_request = import_request(source_nodes(10u)); reference_request.max_output_bytes = 128u * mib;
        const auto reference = decode(data, reference_request, expected);
        ControlledDecodeRefresh probe;
        require(reference.private_peak_bytes > probe.initial_limit,
            "recovery fixture must actually exceed the initial quota under the unchanged decoder");
        const auto retained_reference = surface_paint_host_memory().stats().used_bytes;
        SurfacePaintHostMemoryScope observation(UINT64_MAX);
        {
            GpuPaintSparseHierarchyStoreOwner owner;
            const auto request = controlled_decode_request(source_nodes(10u), probe);
            GpuPaintAuthorityReloadImportReport report;
            require(gpu_paint_import_authority_store_from_annotation(data, request, owner, report) ==
                GpuPaintAuthorityReloadImportStatus::Imported && owner.initialized &&
                report.failure == GpuPaintEntryFailure::None && probe.calls >= 2u &&
                probe.first.source_node_count == 0u && probe.first_grant == probe.initial_limit &&
                probe.progressed.source_node_count > 0u && probe.progressed.completed_root_count == 0u &&
                probe.progressed.private_live_bytes > 0u &&
                report.private_peak_bytes > probe.initial_limit && report.private_peak_bytes <= probe.hard_limit &&
                report.private_limit_bytes == probe.last_grant && report.private_limit_bytes == probe.hard_limit &&
                report.decode_budget_refresh_count == probe.calls &&
                report.private_limit_min_bytes == probe.initial_limit && report.private_limit_max_bytes == probe.hard_limit &&
                report.decode_budget_last_checkpoint.source_node_count == probe.last_checkpoint.source_node_count &&
                report.decode_budget_last_checkpoint.completed_root_count == probe.last_checkpoint.completed_root_count &&
                report.decode_budget_last_checkpoint.private_live_bytes == probe.last_checkpoint.private_live_bytes &&
                owner.store.identity() == expected.store.identity() &&
                owner.store.revision() == request.new_epoch_revision && owner.store.undo_depth() == 0u &&
                owner.store.redo_depth() == 0u && data == preserved &&
                surface_paint_host_memory_scope() == &observation,
                "real long-root decoding must grow its live allocator scope only after progress and preserve exact history-free output");
            std::cout << "LiveDecodeRecovery initial_quota_bytes=" << probe.initial_limit
                << " final_quota_bytes=" << report.private_limit_bytes << " actual_peak_bytes=" << report.private_peak_bytes
                << " callbacks=" << probe.calls << " progressed_source_nodes=" << probe.progressed.source_node_count
                << " progressed_private_live_bytes=" << probe.progressed.private_live_bytes
                << " root_completed_at_refresh=" << probe.progressed.completed_root_count
                << " actual_decoder=1 long_root_mid_decode_refresh=1 controlled_telemetry=1 actual_os_pressure=0\n";
            sample_host(metrics, "live_quota_recovered_exact_owner_retained");
        }
        require(observation.valid && observation.used_bytes == 0u &&
            surface_paint_host_memory().stats().used_bytes == retained_reference,
            "successful live-refresh decoder and its transferred owner must retire every scoped ledger charge");
    }
    require(surface_paint_host_memory().stats().used_bytes == before,
        "live recovery and reference owners must leave no ledger growth");
    sample_host(metrics, "live_recovery_scopes_and_owners_retired");
}

void live_decode_pressure_missing_and_cancel(CaseMetrics& metrics)
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    LedgerLimitGuard finite_ledger(8u * gib);
    const auto incoming = encoded_root(10u, false), preserved = incoming;
    {
        GpuPaintSparseHierarchyStoreOwner owner;
        decode(encoded_root(1u, false), import_request(5u), owner);
        const auto predecessor = owner.store.hierarchy_shared();
        const auto identity = owner.store.identity();
        const auto revision = owner.store.revision();
        const auto retained = surface_paint_host_memory().stats().used_bytes;
        for (const auto mode : {ControlledDecodeRefreshMode::Pressure, ControlledDecodeRefreshMode::Missing,
                               ControlledDecodeRefreshMode::Cancel}) {
            ControlledDecodeRefresh probe;
            probe.mode = mode;
            std::atomic<bool> cancelled{false}; probe.cancellation = &cancelled;
            auto request = controlled_decode_request(source_nodes(10u), probe); request.cancel = &cancelled;
            SurfacePaintHostMemoryScope observation(UINT64_MAX);
            GpuPaintAuthorityReloadImportReport report;
            const auto status = gpu_paint_import_authority_store_from_annotation(incoming, request, owner, report);
            const bool cancellation = mode == ControlledDecodeRefreshMode::Cancel;
            require(status == (cancellation ? GpuPaintAuthorityReloadImportStatus::Cancelled :
                    GpuPaintAuthorityReloadImportStatus::BudgetExceeded) &&
                report.failure == (cancellation ? GpuPaintEntryFailure::Cancelled : GpuPaintEntryFailure::OutputQuota) &&
                (cancellation ? (probe.calls == 1u && report.legacy_source_node_count == 0u &&
                    report.partial_node_count == 0u && report.rejected_allocation_bytes == 0u) :
                    (probe.calls >= 2u && probe.progressed.source_node_count > 0u &&
                     probe.progressed.private_live_bytes > 0u && probe.progressed.completed_root_count == 0u &&
                     report.private_limit_bytes <= probe.progressed.private_live_bytes &&
                     report.rejected_allocation_bytes > 0u)) &&
                report.decode_budget_refresh_count == probe.calls && report.private_limit_bytes == probe.last_grant &&
                owner.store.hierarchy_shared() == predecessor && owner.store.identity() == identity &&
                owner.store.revision() == revision && owner.store.undo_depth() == 0u && owner.store.redo_depth() == 0u &&
                incoming == preserved && observation.valid && observation.used_bytes == 0u &&
                surface_paint_host_memory_scope() == &observation &&
                surface_paint_host_memory().stats().used_bytes == retained,
                "mid-root pressure/missing telemetry and cancellation at the first checkpoint must preserve predecessor, input and allocator scopes");
            std::cout << "LiveDecodeStopped reason=" << (cancellation ? "cancelled" :
                    mode == ControlledDecodeRefreshMode::Missing ? "missing_telemetry" : "physical_pressure")
                << " callbacks=" << probe.calls << " source_nodes=" << probe.progressed.source_node_count
                << " private_live_at_refresh_bytes=" << probe.progressed.private_live_bytes
                << " final_private_limit_bytes=" << report.private_limit_bytes
                << " rejected_allocation_bytes=" << report.rejected_allocation_bytes
                << " predecessor_preserved=1 scope_live_bytes=0 ledger_delta_bytes=0 actual_decoder=1\n";
        }
    }
    require(surface_paint_host_memory().stats().used_bytes == before,
        "stopped live decoder and its predecessor must leave no retained allocator charge");
    sample_host(metrics, "pressure_missing_cancel_scopes_and_predecessor_retired");
}

void live_decode_explicit_caps_and_opt_in(CaseMetrics& metrics)
{
    const auto before = surface_paint_host_memory().stats().used_bytes;
    LedgerLimitGuard finite_ledger(8u * gib);
    const auto data = encoded_root(7u, false), preserved = data;
    for (unsigned route = 0u; route < 4u; ++route) {
        ControlledDecodeRefresh probe;
        probe.mode = ControlledDecodeRefreshMode::OversizedGrant;
        probe.hard_limit = probe.initial_limit = 256u << 10u;
        auto request = controlled_decode_request(source_nodes(7u), probe);
        if (route == 1u) request.refresh_host_budget = false;
        if (route == 2u) request.history_identity_only = true;
        if (route == 3u) request.decode_output_hard_limit_bytes = 0u;
        SurfacePaintHostMemoryScope observation(UINT64_MAX);
        {
            GpuPaintSparseHierarchyStoreOwner owner;
            GpuPaintAuthorityReloadImportReport report;
            const auto status = gpu_paint_import_authority_store_from_annotation(data, request, owner, report);
            require(status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded &&
                report.failure == GpuPaintEntryFailure::OutputQuota && !owner.initialized &&
                report.private_limit_bytes == probe.initial_limit && report.private_peak_bytes <= probe.initial_limit &&
                report.rejected_allocation_bytes > 0u && data == preserved &&
                (route == 0u ? (probe.calls > 0u && report.decode_budget_refresh_count == probe.calls &&
                    report.private_limit_max_bytes == probe.hard_limit) :
                    (probe.calls == 0u && report.decode_budget_refresh_count == 0u)) &&
                surface_paint_host_memory_scope() == &observation,
                "oversized callback grants cannot bypass the caller cap, and reference/history/unarmed callers must retain the original finite quota");
            std::cout << "LiveDecodeCallerGuard route=" << (route == 0u ? "explicit_hard_cap" :
                    route == 1u ? "reference_no_opt_in" : route == 2u ? "history_identity_only" : "unarmed_hard_cap")
                << " callbacks=" << probe.calls << " actual_private_limit_bytes=" << report.private_limit_bytes
                << " rejected_allocation_bytes=" << report.rejected_allocation_bytes << " original_quota_preserved=1 actual_decoder=1\n";
        }
        require(observation.valid && observation.used_bytes == 0u &&
            surface_paint_host_memory().stats().used_bytes == before,
            "explicit-cap and excluded-route decoder failures must release all private accounting");
    }
    sample_host(metrics, "explicit_caller_and_default_routes_preserved");
}

void recorded_live_decode_budget_recovery(CaseMetrics& metrics)
{
    const auto actual_before = surface_paint_host_memory().stats();
    constexpr uint64_t total = 50544685056ull, start_available = 5696004096ull;
    constexpr uint64_t original_owned = 248624u, input = 80600874u;
    constexpr uint64_t source_facets = 8461756u, wire_nodes = 122472852u, root_work = 46422u;
    constexpr uint64_t observed_decoder_peak = 2391963160ull;
    SurfacePaintHostMemoryTelemetry host{total, start_available, true};
    auto ledger = available_ledger(); ledger.used_bytes = original_owned;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    const auto initial = gpu_paint_plan_entry_preparation(host, ledger, input, source_facets, 2420040u,
        wire_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot), root_work, kGpuPaintEntryTaskCap, 17145451008ull);
    const auto hard = gpu_paint_entry_private_hard_limit(wire_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot),
        root_work, kGpuPaintEntryTaskCap);
    require(initial.admitted() && initial.private_limit == 1942962662ull && hard == 2959468048ull &&
        initial.private_limit < observed_decoder_peak && observed_decoder_peak < hard,
        "pid49372 must replay the actual initially binding quota independently of the unchanged wire/caller hard limit");
    // This tuple is the last real pre-failure snapshot. Private live is a
    // controlled ownership decomposition of that ledger, not an OS estimate
    // inferred from candidate cleanup or a claim that the GUI was rerun.
    host.available_bytes = 6646837248ull;
    ledger.used_bytes = 2023777026ull;
    const uint64_t private_live = ledger.used_bytes - input - original_owned;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    const auto recovered = gpu_paint_plan_entry_continuation(host, ledger, source_facets, private_live, hard, 17145451008ull);
    require(recovered.admitted() && recovered.private_limit == hard && recovered.private_limit > observed_decoder_peak,
        "live recovered pre-cleanup memory must be able to enlarge the old finite private quota within the original hard limit");
    for (unsigned repeat = 0u; repeat < 32u; ++repeat) {
        const auto again = gpu_paint_plan_entry_continuation(host, ledger, source_facets, private_live, hard, 17145451008ull);
        require(again.private_limit == recovered.private_limit && again.host_headroom == recovered.host_headroom &&
            again.host_used_bytes == recovered.host_used_bytes,
            "repeated identical live samples must not accumulate allocator credit or change live ownership");
    }
    // Keep wire/caller caps nonbinding to expose input double subtraction and
    // accidental credit for unrelated live ledger owners with exact arithmetic.
    host.available_bytes = 4u * gib;
    constexpr uint64_t current_private = 512u * mib;
    ledger.used_bytes = original_owned + input + current_private + 256u * mib;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    const auto once = gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private, 3u * gib);
    require(once.admitted() && once.host_headroom == 1610612736u && once.private_limit == 1509656848u &&
        once.private_limit != 1509656848u - input && once.private_limit != 1509656848u + 256u * mib,
        "live quota must count already charged frozen input once and credit only private live, excluding other ledger owners");
    for (unsigned repeat = 0u; repeat < 32u; ++repeat)
        require(gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private,
            3u * gib).private_limit == once.private_limit,
            "unchanged input/private/other ownership must not mint repeated continuation credit");
    const auto limited = gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private, 256u * mib);
    require(limited.private_limit == 256u * mib &&
        gpu_paint_entry_private_hard_limit(wire_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot), root_work, mib) == mib &&
        gpu_paint_entry_private_hard_limit(UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX) == kGpuPaintEntryTaskCap,
        "continuation must preserve explicit caller bounds and saturate wire overflow beneath the finite task cap");
    host.available_bytes = 2u * gib;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    const auto pressure = gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private, hard);
    require(!pressure.host_admitted && pressure.private_limit <= current_private,
        "live physical pressure must stop quota growth while preserving already retained allocations");
    host.available_valid = false;
    const auto missing = gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private, hard);
    require(!missing.host_admitted && missing.private_limit <= current_private,
        "missing live host telemetry must not turn the fallback machine limit into a new decoder grant");
    host = {total, 4u * gib, true};
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    require(!gpu_paint_plan_entry_continuation(host, ledger, source_facets, current_private, hard, 0u).gpu_admitted,
        "host continuation cannot hide a known zero device admission window");
    const auto actual_after = surface_paint_host_memory().stats();
    require(actual_after.used_bytes == actual_before.used_bytes && actual_after.limit_bytes == actual_before.limit_bytes,
        "recorded continuation replay must not mutate the actual allocator ledger");
    std::cout << "RecordedLiveDecodeRecovery initial_available_bytes=" << start_available
        << " old_fixed_private_limit_bytes=" << initial.private_limit << " recovered_precleanup_available_bytes=6646837248"
        << " original_hard_limit_bytes=" << hard << " recovered_private_limit_bytes=" << recovered.private_limit
        << " already_charged_input_not_subtracted_twice=1 other_ledger_owners_not_private_credit=1 repeat_refresh_credit_stable=1"
        << " pressure_and_missing_fail_closed=1 policy_only=1 actual_large_model_gui_rerun=0\n";
    sample_host(metrics, "recorded_precleanup_recovery_policy_only");
}

void recorded_low_available_entry_budget_chain(CaseMetrics& metrics)
{
    // The initial tuple is from real GUI pid33364. Later available-RAM values
    // below are a constant-other-usage replay, not injected OS observations.
    // Same-asset retained/peak charges come from the separate real CPU probe.
    constexpr uint64_t total = 50544685056ull, available = 7090438144ull;
    constexpr uint64_t original_used = 248624u, old_cap = 2946398432ull;
    constexpr uint64_t input = 80600874u, nodes = 99472248u, roots = 2420040u;
    constexpr uint64_t wire_nodes = 122472852u; // Prior real wire estimate, distinct from canonical nodes.
    constexpr uint64_t source_facets = 8461756u, largest_root_work = 46422u;
    constexpr uint64_t retained = 2390955712ull, decoder_peak = 2391963160ull;
    constexpr uint64_t source_live = 332493144u, source_peak = 361759652u;
    constexpr uint64_t groups = 24263052u, mixed_roots = 195087u;
    constexpr uint64_t gpu_room = 17145451008ull;
    const auto actual_before = surface_paint_host_memory().stats();
    require(!GpuPaintAuthorityReloadImportRequest{}.refresh_host_budget &&
        !GpuPaintAuthorityRuntimeRestoreRequest{}.import_refresh_host_budget,
        "explicit finite test/reference callers must retain opt-in-only host refresh defaults");
    SurfacePaintHostMemoryTelemetry host{total, available, true};
    SurfacePaintHostMemoryStats ledger; ledger.used_bytes = original_used;
    const auto refreshed_before = surface_paint_select_host_memory_budget(host, ledger.used_bytes);
    require(kSurfacePaintHostMemoryBudgetPolicyVersion == 3u &&
        refreshed_before.reserve_bytes == 2u * gib && refreshed_before.cap_bytes == total / 2u &&
        refreshed_before.headroom_bytes == 3707215872ull,
        "recorded large-memory sample must retain finite75-percent headroom after the bounded2GiB reserve");
    const auto preparation = [&](const SurfacePaintHostMemoryStats& memory, uint64_t quota, uint64_t gpu) {
        return gpu_paint_plan_entry_preparation(host, memory, input, source_facets, roots, wire_nodes,
            sizeof(SurfacePaintHierarchyNodeSnapshot), largest_root_work, quota, gpu);
    };
    ledger.limit_bytes = old_cap;
    const auto stale_decode = preparation(ledger, kGpuPaintEntryTaskCap, gpu_room);
    require(stale_decode.private_limit == 2227722134ull && stale_decode.private_limit < decoder_peak,
        "a new pure policy cannot bypass the actual stale ledger cap that caused output_quota");
    ledger.limit_bytes = refreshed_before.limit_bytes;
    const auto initial = preparation(ledger, kGpuPaintEntryTaskCap, gpu_room);
    const uint64_t private_room = initial.host_headroom - input - initial.downstream_host_reserve;
    const uint64_t wire_estimate = gpu_paint_entry_add(16u * mib,
        gpu_paint_entry_add(gpu_paint_entry_mul(wire_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot)),
            gpu_paint_entry_mul(largest_root_work, gpu_paint_entry_mul(sizeof(SurfacePaintHierarchyNodeSnapshot), 3u))));
    std::cout << "RecordedEntryPreparationActual canonical_nodes=" << nodes << " wire_node_upper_bound=" << wire_nodes
        << " snapshot_node_bytes=" << sizeof(SurfacePaintHierarchyNodeSnapshot) << " root_work_limit=" << largest_root_work
        << " private_room_bytes=" << private_room << " wire_estimate_bytes=" << wire_estimate
        << " private_limit_bytes=" << initial.private_limit << " prior_recorded_wire_estimate=1 pure_policy_replay=1\n";
    require(initial.admitted() && initial.input_bytes == input &&
        initial.downstream_host_reserve == 637826800u && private_room == 2988788198ull &&
        wire_estimate == 2959468048ull &&
        initial.private_limit == std::min({private_room, kGpuPaintEntryTaskCap, wire_estimate}) &&
        initial.private_limit == 2959468048ull &&
        initial.private_limit >= decoder_peak && initial.private_limit <= kGpuPaintEntryTaskCap &&
        initial.private_limit + input + initial.downstream_host_reserve <= initial.host_headroom,
        "fresh preparation must cover the measured exact decoder peak, input and unchanged minimum reserve once");
    const auto explicit_quota = preparation(ledger, decoder_peak - 1u, gpu_room);
    require(explicit_quota.private_limit == decoder_peak - 1u && explicit_quota.private_limit < decoder_peak,
        "an explicit finite private quota remains binding despite ample refreshed host headroom");
    require(!preparation(ledger, mib, gpu_room).admitted() &&
        !preparation(ledger, kGpuPaintEntryTaskCap, 0u).gpu_admitted,
        "small explicit quotas and true zero GPU pressure must remain independent refusals");

    // Frozen input and decoder root scratch have retired; only K is retained.
    host.available_bytes = available - retained;
    ledger.used_bytes = original_used + retained;
    const auto stale_publication = gpu_paint_plan_entry_publication(host, ledger,
        source_facets, {roots, nodes, groups}, gpu_room);
    require(!stale_publication.host_admitted && stale_publication.host_headroom == 1316260160ull,
        "refresh at preparation alone cannot grant publication from a stale initial cap");
    const auto refreshed_publication = surface_paint_select_host_memory_budget(host, ledger.used_bytes);
    ledger.limit_bytes = refreshed_publication.limit_bytes;
    const auto publication = gpu_paint_plan_entry_publication(host, ledger,
        source_facets, {roots, nodes, groups}, gpu_room);
    require(publication.admitted() && publication.host_headroom == 1913999088ull &&
        publication.downstream_host_reserve == 1699474414u &&
        publication.downstream_gpu_reserve == 1147004096u &&
        publication.host_used_bytes == original_used + retained &&
        publication.host_budget.telemetry.available_bytes == available - retained,
        "fresh publication must admit full canonical counts without adding input or retained bytes back to free RAM");
    auto exact = ledger; exact.limit_bytes = exact.used_bytes + publication.downstream_host_reserve;
    require(gpu_paint_plan_entry_publication(host, exact, source_facets, {roots, nodes, groups},
        publication.downstream_gpu_reserve).admitted(), "exact publication host/GPU bounds must remain admissible");
    --exact.limit_bytes;
    require(!gpu_paint_plan_entry_publication(host, exact, source_facets, {roots, nodes, groups},
        gpu_room).host_admitted, "one byte below the real publication reserve must reject even after refresh");
    require(!gpu_paint_plan_entry_publication(host, ledger, source_facets, {roots, nodes, groups},
        publication.downstream_gpu_reserve - 1u).gpu_admitted,
        "host policy changes cannot hide one byte of actual publication GPU shortfall");

    const auto source_budget = surface_paint_select_host_memory_budget(host, ledger.used_bytes);
    require(source_peak <= source_budget.limit_bytes - ledger.used_bytes,
        "source preparation must fit its measured transient peak while Store owners remain charged");
    host.available_bytes -= source_live; ledger.used_bytes += source_live;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    const uint64_t compact_host_room = std::min(gib, ledger.limit_bytes - ledger.used_bytes);
    const auto compact = gpu_paint_compact_display_allocation_plan(groups, mixed_roots,
        std::numeric_limits<size_t>::max(), 0u, compact_host_room, gpu_room);
    require(compact.admitted() && compact.payload_bytes == 389769528u &&
        compact.host_peak_bytes == 389769592u,
        "real compact allocation policy must cover recorded groups and mixed roots within its finite private window");
    require(gpu_paint_compact_display_allocation_plan(groups, mixed_roots,
        std::numeric_limits<size_t>::max(), 0u, compact.host_peak_bytes - 1u, gpu_room).status ==
            GpuPaintCompactDisplayAllocationStatus::HostLimit &&
        gpu_paint_compact_display_allocation_plan(groups, mixed_roots,
            std::numeric_limits<size_t>::max(), 0u, compact_host_room, compact.payload_bytes - 1u).status ==
            GpuPaintCompactDisplayAllocationStatus::GpuLimit,
        "compact staging must retain independent exact one-byte host and GPU rejections");
    host.available_bytes -= compact.host_peak_bytes; ledger.used_bytes += compact.host_peak_bytes;
    const auto after_compact = surface_paint_select_host_memory_budget(host, ledger.used_bytes);
    require(ledger.used_bytes == original_used + retained + source_live + compact.host_peak_bytes &&
        host.available_bytes == available - retained - source_live - compact.host_peak_bytes &&
        after_compact.limit_bytes <= after_compact.cap_bytes &&
        after_compact.limit_bytes - ledger.used_bytes < publication.host_headroom,
        "successive owners must reduce observed headroom once instead of minting repeated refresh credit");

    // This tests the separate residency budget selector only. Actual Page
    // metadata/GL allocation, exact-stage grants and first dispatch need GL.
    GpuPaintMemoryTelemetry runtime;
    runtime.compute_supported = true; runtime.source = GpuPaintMemorySource::Ati;
    runtime.gpu_available_valid = true; runtime.gpu_available_bytes = 22860601344ull;
    runtime.host_total_bytes = total; runtime.host_available_bytes = host.available_bytes;
    runtime.host_available_valid = true;
    const auto residency_policy = gpu_paint_select_memory_budget(runtime, 0u);
    require(residency_policy.selected && residency_policy.budget_bytes >= compact.payload_bytes &&
        residency_policy.budget_bytes <= residency_policy.gpu_limit_bytes &&
        residency_policy.budget_bytes <= residency_policy.host_limit_bytes,
        "residency uses its actual independent finite host/GPU intersection after Store and display ownership");
    const auto accepted_entry = publication;
    runtime.host_available_bytes = 0u;
    require(gpu_paint_select_memory_budget(runtime, 0u).budget_bytes == 0u && accepted_entry.admitted(),
        "a later first-stroke memory refusal must not rewrite an accepted entry snapshot or manufacture headroom");
    host.available_bytes = 2u * gib;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    require(!gpu_paint_plan_entry_publication(host, ledger, source_facets, {roots, nodes, groups},
        gpu_room).host_admitted, "interstage physical pressure must still reject after a prior accepted decode");
    host = {0u, 0u, false}; ledger.used_bytes = original_used;
    ledger.limit_bytes = surface_paint_select_host_memory_budget(host, ledger.used_bytes).limit_bytes;
    require(ledger.limit_bytes <= gib && !gpu_paint_plan_entry_publication(host, ledger,
        source_facets, {roots, nodes, groups}, gpu_room).host_admitted,
        "unknown host telemetry must retain a bounded fallback and reject this large fresh projection");
    runtime.host_available_bytes = available; runtime.source = GpuPaintMemorySource::Unavailable;
    const auto unknown_gpu = gpu_paint_select_memory_budget(runtime, 0u);
    require(unknown_gpu.gpu_limit_bytes <= gib &&
        !gpu_paint_plan_entry_publication({total, available, true},
            available_ledger(8u * gib), source_facets, {roots, nodes, groups}, unknown_gpu.gpu_limit_bytes).gpu_admitted,
        "missing GPU telemetry cannot turn large host RAM into a GPU publication grant");
    const auto actual_after = surface_paint_host_memory().stats();
    require(actual_after.used_bytes == actual_before.used_bytes &&
        actual_after.limit_bytes == actual_before.limit_bytes,
        "synthetic policy replay must not change the real allocator ledger or its finite test cap");
    std::cout << "RecordedEntryBudgetChain total_bytes=" << total << " initial_available_bytes=" << available
        << " initial_owned_bytes=" << original_used << " old_cap_bytes=" << old_cap
        << " decode_limit_bytes=" << initial.private_limit << " decoder_peak_bytes=" << decoder_peak
        << " decode_room_bytes=" << private_room << " wire_estimate_bytes=" << wire_estimate
        << " wire_node_upper_bound=" << wire_nodes
        << " publication_headroom_bytes=" << publication.host_headroom
        << " publication_reserve_bytes=" << publication.downstream_host_reserve
        << " compact_payload_bytes=" << compact.payload_bytes
        << " residency_policy_bytes=" << residency_policy.budget_bytes
        << " production_policy_calls=1 derived_later_os=1 input_released_before_publication=1"
        << " stale_prepare_cap_rejected=1 stale_publication_cap_rejected=1 explicit_quota_preserved=1"
        << " source_compact_policy_checked=1 residency_policy_checked=1 first_stroke_pressure_separate=1"
        << " actual_runtime_residency=0 actual_gl=0 actual_gui=0 actual_large_asset_loaded=0\n";
    sample_host(metrics, "recorded_snapshot_production_policy_replay_no_asset_load");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 1 && (argc != 3 || std::string(argv[1]) != "--metrics")) {
        std::cerr << "usage: gpu_paint_entry_reentry_memory_tests [--metrics path.json]\n";
        return 2;
    }
    const std::filesystem::path output = argc == 3 ? argv[2] : "gpu_paint_entry_reentry_memory_metrics.json";
    GpuPaintTest::RegressionMetrics report("gpu_paint_entry_reentry_memory",
        "CPU production two-phase admission, real exact decoder, asynchronous GPU-shortfall worker, retained Store/Page registry and allocator ledger; injected policy telemetry, no wx events, actual large-model GUI, GL dispatch or GPU VRAM measurement");
    report.run("recorded_live_decode_recovery_and_ownership_policy", recorded_live_decode_budget_recovery);
    report.run("actual_long_root_decode_recovers_after_private_allocations", live_decode_recovers_inside_long_root);
    report.run("actual_live_decode_stops_for_pressure_missing_and_cancel", live_decode_pressure_missing_and_cancel);
    report.run("actual_live_decode_preserves_explicit_caps_and_opt_in", live_decode_explicit_caps_and_opt_in);
    report.run("recorded_low_available_entry_budget_chain_policy", recorded_low_available_entry_budget_chain);
    report.run("nonminimal_wire_folds_to_exact_single_node", exact_nonminimal_decode);
    report.run("folded_wire_fits_exact_gpu_publication_budget", folded_tight_gpu);
    report.run("folded_wire_fits_finite_tight_host_decode_budget", folded_tight_host);
    report.run("adaptive_compact_publication_exact_and_short", adaptive_compact_publication);
    report.run("actual_worker_rejects_true_gpu_shortfall_after_decode", actual_worker_post_gpu_rejection);
    report.run("true_post_decode_host_and_gpu_boundaries_remain_strict", publication_host_and_gpu_boundaries);
    report.run("known_zero_gpu_rejects_before_input_copy", known_zero_gpu_pre_rejection);
    report.run("low_ram_overflow_and_cpu_fallback_remain_bounded", low_ram_overflow_and_fallback_guards);
    report.run("failed_decode_preserves_predecessor_annotation_and_history", decoder_failure_preserves_previous_owner);
    report.run("durable_store_reentry_needs_no_new_projection_budget", retained_store_reentry_under_pressure);
    report.run("durable_page_reentry_needs_no_new_projection_budget", retained_page_reentry_under_pressure);
    report.run("cross_session_redo_retains_exact_import_and_native_branch", cross_session_page_redo);
    report.run("mixed_backend_boundary_atomic_reseed_and_save", mixed_backend_boundary);
    report.run("legacy_model_consumer_checks_all_non_mmu_store_obligations", legacy_annotation_consumers_check_all_store_targets);
    report.run("32_store_page_entry_release_cycles_leave_no_ledger_growth", repeated_entry_release);
    report.run("serialization_deferred_entry_preserves_native_route", serialization_deferred_entry_preserves_native_route);
    report.run("clear_all_empty_page_reentry_preserves_native_history", clear_all_empty_page_reentry_preserves_history);
    report.run("clear_reentry_unpublished_history_uses_published_annotation_predecessor", clear_reentry_unpublished_history_annotation_predecessor);
    report.run("empty_annotation_enters_exact_native_origin", empty_annotation_enters_exact_native_origin);
    report.run("cpu_snapshot_before_first_native_import", cpu_snapshot_before_first_native_import);
    try { report.write(output); }
    catch (const std::exception& error) { std::cerr << "FAIL metrics: " << error.what() << '\n'; return 1; }
    std::cout << "Metrics: " << output.string() << '\n';
    return report.passed() ? 0 : 1;
}
