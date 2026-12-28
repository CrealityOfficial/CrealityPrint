#include "SparseHierarchyStoreBridge.hpp"

#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/Utils.hpp"

#include <chrono>
#include <exception>
#include <limits>
#include <mutex>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {
namespace {
SurfacePaintHostMemoryBudget refresh_host_memory_budget(SurfacePaintHostMemoryStats* previous = nullptr)
{
    // Serialize sample + selection + publication across render/archive/Store
    // workers. Allocations still use the shared atomic ledger, without this lock.
    static std::mutex mutex;
    const std::lock_guard<std::mutex> lock(mutex);
    const auto telemetry = surface_paint_query_host_memory();
    const auto stats = surface_paint_host_memory().stats();
    if (previous) *previous = stats;
    const auto budget = surface_paint_select_host_memory_budget(
        telemetry, stats.used_bytes);
    surface_paint_host_memory().set_limit(budget.limit_bytes);
    return budget;
}
}

const GpuPaintHostResourceBudget& gpu_paint_host_resource_budget() noexcept
{
    static const GpuPaintHostResourceBudget budget = [] {
        uint64_t physical_bytes = 0u;
        try { physical_bytes = Slic3r::total_physical_memory(); }
        catch (...) { /* Unknown hardware retains conservative admission. */ }
        const auto policy = gpu_paint_host_resource_budget_for_memory(physical_bytes);
        refresh_host_memory_budget();
        return policy;
    }();
    return budget;
}

void gpu_paint_refresh_host_memory_budget(const char* boundary, uint64_t stroke_id)
{
    // Complete one-time compatibility/index initialization first so it cannot
    // overwrite a later dynamic ledger limit on another thread.
    (void)gpu_paint_host_resource_budget();
    SurfacePaintHostMemoryStats previous;
    const auto b = refresh_host_memory_budget(&previous);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_host_budget policy_version=" << kSurfacePaintHostMemoryBudgetPolicyVersion
            << " boundary=" << boundary
            << " stroke_id=" << stroke_id << " host_total_bytes=" << b.telemetry.total_bytes
            << " host_available_bytes=" << b.telemetry.available_bytes
            << " host_available_valid=" << b.telemetry.available_valid
            << " host_owned_bytes=" << b.owned_bytes << " host_reserve_bytes=" << b.reserve_bytes
            << " host_headroom_bytes=" << b.headroom_bytes << " host_cap_bytes=" << b.cap_bytes
            << " host_limit_bytes=" << b.limit_bytes
            << " host_previous_limit_bytes=" << previous.limit_bytes
            << " host_previous_used_bytes=" << previous.used_bytes
            << " host_limit_change=" << (b.limit_bytes > previous.limit_bytes ? "raised" :
                b.limit_bytes < previous.limit_bytes ? "lowered" : "unchanged")
            << " limit_update=existing_refresh";
    });
}

void gpu_paint_log_host_memory_rejection(const char* boundary, uint64_t stroke_id)
{
    const auto memory = surface_paint_host_memory().stats();
    const auto telemetry = surface_paint_query_host_memory();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_host_budget result=admission_rejected boundary=" << boundary
            << " stroke_id=" << stroke_id << " host_used_bytes=" << memory.used_bytes
            << " host_peak_bytes=" << memory.peak_bytes << " host_limit_bytes=" << memory.limit_bytes
            << " host_last_rejected_bytes=" << memory.rejected_bytes
            << " host_available_bytes=" << telemetry.available_bytes
            << " host_available_valid=" << telemetry.available_valid
            << " node_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]
            << " archive_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Archive)]
            << " scratch_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Scratch)]
            << " observation=catch_after_unwind";
    });
}

namespace {

void log_elapsed_us(const char* phase,
                    std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=" << phase << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   end - start).count();
    });
}

GpuPaintSparseHierarchyStoreBridgeStatus map_prepare_failure(
    SurfacePaintSparseStructuralStoreStatus status)
{
    switch (status) {
    case SurfacePaintSparseStructuralStoreStatus::RevisionMismatch:
        return GpuPaintSparseHierarchyStoreBridgeStatus::RevisionMismatch;
    case SurfacePaintSparseStructuralStoreStatus::VisibleHashMismatch:
    case SurfacePaintSparseStructuralStoreStatus::StructureHashMismatch:
    case SurfacePaintSparseStructuralStoreStatus::RootSourceMismatch:
        return GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;
    case SurfacePaintSparseStructuralStoreStatus::Applied:
    case SurfacePaintSparseStructuralStoreStatus::NoChange:
        break;
    default:
        return GpuPaintSparseHierarchyStoreBridgeStatus::TransactionRejected;
    }
    return GpuPaintSparseHierarchyStoreBridgeStatus::TransactionRejected;
}

bool revision_matches_baseline(
    const SurfacePaintRevision& revision,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t commit_revision)
{
    return revision.mesh_revision == mesh_revision &&
           revision.domain_revision == domain_revision &&
           revision.commit_revision == commit_revision;
}

bool snapshot_fits_facet_domain(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count)
{
    if (facet_count == 0u ||
        !surface_paint_hierarchy_snapshot_is_valid(snapshot))
        return false;
    for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
        if (node.key.facet_id >= facet_count)
            return false;
    }
    return true;
}

bool touched_roots_fit_facet_domain(
    const std::vector<SurfacePaintCellKey>& touched_roots,
    uint32_t facet_count)
{
    for (const SurfacePaintCellKey& root : touched_roots) {
        if (!surface_paint_cell_key_is_valid(root) || root.level != 0u ||
            root.child_path != 0u || root.facet_id >= facet_count)
            return false;
    }
    return true;
}

bool owner_is_fresh(const GpuPaintSparseHierarchyStoreOwner& owner)
{
    return !owner.initialized && owner.reseed_count == 0u &&
           owner.facet_count == 0u && owner.last_stroke_id == 0u &&
           owner.store.node_budget() == 0u &&
           owner.store.revision() == SurfacePaintRevision {} &&
           owner.store.undo_depth() == 0u && owner.store.redo_depth() == 0u;
}

bool initialized_owner_matches_source(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const GpuPaintSparseHierarchyStoreCandidate& candidate)
{
    return owner.initialized &&
           owner.reseed_count == candidate.source_reseed_count &&
           owner.last_stroke_id == candidate.source_last_stroke_id &&
           owner.facet_count == candidate.source_facet_count &&
           owner.store.node_budget() == candidate.source_node_budget &&
           owner.store.revision() == candidate.source_revision &&
           owner.store.identity() == candidate.source_identity;
}

} // namespace

const char* gpu_paint_sparse_hierarchy_store_bridge_status_name(
    GpuPaintSparseHierarchyStoreBridgeStatus status)
{
    switch (status) {
    case GpuPaintSparseHierarchyStoreBridgeStatus::Prepared: return "prepared";
    case GpuPaintSparseHierarchyStoreBridgeStatus::NoChange: return "no_change";
    case GpuPaintSparseHierarchyStoreBridgeStatus::Published: return "published";
    case GpuPaintSparseHierarchyStoreBridgeStatus::Cancelled: return "cancelled";
    case GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput: return "invalid_input";
    case GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch: return "baseline_mismatch";
    case GpuPaintSparseHierarchyStoreBridgeStatus::RevisionMismatch: return "revision_mismatch";
    case GpuPaintSparseHierarchyStoreBridgeStatus::TransactionRejected: return "transaction_rejected";
    case GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected: return "candidate_rejected";
    case GpuPaintSparseHierarchyStoreBridgeStatus::PublishRejected: return "publish_rejected";
    }
    return "unknown";
}

void GpuPaintSparseHierarchyStoreCandidate::clear() noexcept
{
    bridge_version = kGpuPaintSparseHierarchyStoreBridgeVersion;
    ready = false;
    no_change = false;
    owner_was_reseeded = false;
    source_owner_initialized = false;
    stroke_id = 0u;
    source_reseed_count = 0u;
    source_last_stroke_id = 0u;
    source_facet_count = 0u;
    source_node_budget = 0u;
    source_revision = SurfacePaintRevision {};
    source_identity = SurfacePaintSparseStructuralIdentity {};
    prepared_revision = SurfacePaintRevision {};
    transaction = SurfacePaintSparseStructuralTransaction {};
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_seed_implicit_default_sparse_hierarchy_store_owner(
    GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint32_t facet_count,
    size_t node_budget)
{
    if (owner.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion ||
        facet_count == 0u || node_budget == 0u ||
        base_commit_revision == std::numeric_limits<uint64_t>::max() ||
        baseline.default_state() != SurfacePaintState::Unpainted ||
        baseline.explicit_node_count() != 0u)
        return GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;

    const SurfacePaintSparseStructuralIdentity baseline_identity =
        surface_paint_sparse_structural_identity(baseline);
    if (baseline_identity.identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        baseline_identity.explicit_node_count != 0u)
        return GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;

    if (owner.initialized) {
        const SurfacePaintRevision& live_revision = owner.store.revision();
        if (!revision_matches_baseline(live_revision, mesh_revision,
                                       domain_revision,
                                       base_commit_revision))
            return GpuPaintSparseHierarchyStoreBridgeStatus::RevisionMismatch;
        return owner.facet_count == facet_count &&
                       owner.store.node_budget() == node_budget &&
                       owner.store.identity() == baseline_identity ?
            GpuPaintSparseHierarchyStoreBridgeStatus::NoChange :
            GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;
    }
    if (!owner_is_fresh(owner))
        return GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;

    SurfacePaintRevision seed_revision;
    seed_revision.mesh_revision = mesh_revision;
    seed_revision.domain_revision = domain_revision;
    seed_revision.commit_revision = base_commit_revision;

    // Allocate both heap owners before touching the live tuple. Once the slot
    // exists, the Store swap and all scalar publication below are no-throw.
    try {
        SurfacePaintSparseStructuralStore seeded_store(
            owner.store.history_horizon());
        const SurfacePaintSparseStructuralStoreStatus seed_status =
            SurfacePaintSparseStructuralStore::build(
                seed_revision, node_budget, baseline, seeded_store);
        if (seed_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return map_prepare_failure(seed_status);
        if (seeded_store.identity() != baseline_identity)
            return GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;

        GpuPaintSparseHierarchyStoreSlot seeded_slot;
        seeded_slot = std::move(seeded_store);
        using std::swap;
        swap(owner.store, seeded_slot);
    } catch (const std::exception&) {
        return GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected;
    }

    owner.initialized = true;
    owner.reseed_count = 1u;
    owner.facet_count = facet_count;
    owner.last_stroke_id = 0u;
    return GpuPaintSparseHierarchyStoreBridgeStatus::Published;
}

GpuPaintSparseHierarchyStoreBridgeStatus
prepare_sparse_hierarchy_store_candidate_impl(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintHierarchySnapshot& result_snapshot,
    const SurfacePaintSparseStructuralIdentity& baseline_identity,
    const SurfacePaintSparseStructuralIdentity& result_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> prepared_result_hierarchy,
    uint64_t before_hash,
    uint64_t after_hash,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report,
    const SurfacePaintSparseStructuralSnapshotReceipt* before_receipt = nullptr,
    const SurfacePaintSparseStructuralSnapshotReceipt* after_receipt = nullptr,
    const std::vector<SurfacePaintSparseStructuralCompletedRoots>* completed_roots = nullptr)
{
    GpuPaintSparseHierarchyStorePrepareReport report;
    if (owner.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion ||
        node_budget == 0u || stroke_id == 0u || facet_count == 0u ||
        base_commit_revision == std::numeric_limits<uint64_t>::max() ||
        expected_commit_revision != base_commit_revision + 1u) {
        out_report = report;
        return report.status;
    }

    const bool receipt_path = before_receipt != nullptr && after_receipt != nullptr;
    if ((before_receipt == nullptr) != (after_receipt == nullptr) ||
        (receipt_path && (!before_receipt->valid() || !after_receipt->valid() ||
         &baseline_snapshot != &before_receipt->snapshot() || &result_snapshot != &after_receipt->snapshot()))) {
        out_report = report;
        return report.status;
    }
    const auto fits_domain = [&](const SurfacePaintHierarchySnapshot& snapshot) {
        // The immutable receipt already proved sorted, valid logical keys.
        // Only the largest key is needed to bind that proof to this mesh.
        return receipt_path ? (snapshot.nodes.empty() || snapshot.nodes.back().key.facet_id < facet_count) :
                              snapshot_fits_facet_domain(snapshot, facet_count);
    };

    if (!fits_domain(baseline_snapshot) ||
        !fits_domain(result_snapshot) ||
        !touched_roots_fit_facet_domain(touched_roots, facet_count)) {
        report.structural_status =
            SurfacePaintSparseStructuralStoreStatus::InvalidSnapshot;
        out_report = report;
        return report.status;
    }
    report.explicit_nodes_before = baseline_identity.explicit_node_count;
    report.explicit_nodes_after = result_identity.explicit_node_count;
    report.visible_hash_before = baseline_identity.visible_hash;
    report.visible_hash_after = result_identity.visible_hash;
    report.structure_hash_before = baseline_identity.structure_hash;
    report.structure_hash_after = result_identity.structure_hash;

    GpuPaintSparseHierarchyStoreCandidate prepared;
    prepared.source_owner_initialized = owner.initialized;
    prepared.source_reseed_count = owner.reseed_count;
    prepared.source_last_stroke_id = owner.last_stroke_id;
    prepared.stroke_id = stroke_id;

    SurfacePaintSparseStructuralStore working_store;
    if (owner.initialized) {
        if (!revision_matches_baseline(owner.store.revision(), mesh_revision,
                                       domain_revision,
                                       base_commit_revision) ||
            owner.last_stroke_id < owner.store.revision().stroke_id ||
            stroke_id <= owner.last_stroke_id) {
            report.status =
                GpuPaintSparseHierarchyStoreBridgeStatus::RevisionMismatch;
            out_report = report;
            return report.status;
        }
        if (owner.facet_count != facet_count ||
            owner.store.node_budget() != node_budget ||
            owner.store.identity() != baseline_identity) {
            report.status =
                GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;
            out_report = report;
            return report.status;
        }
        working_store = owner.store;
        report.owner_reused = true;
    } else {
        if (!owner_is_fresh(owner)) {
            report.status =
                GpuPaintSparseHierarchyStoreBridgeStatus::BaselineMismatch;
            out_report = report;
            return report.status;
        }
        SurfacePaintRevision seed_revision;
        seed_revision.mesh_revision = mesh_revision;
        seed_revision.domain_revision = domain_revision;
        seed_revision.commit_revision = base_commit_revision;
        const SurfacePaintSparseStructuralStoreStatus seed_status =
            SurfacePaintSparseStructuralStore::build(
                seed_revision, node_budget, baseline, working_store);
        if (seed_status != SurfacePaintSparseStructuralStoreStatus::Applied) {
            report.structural_status = seed_status;
            report.status = map_prepare_failure(seed_status);
            out_report = report;
            return report.status;
        }
        prepared.owner_was_reseeded = true;
        report.owner_reseeded = true;
    }

    // These fields describe the logical source Store used to prepare the
    // private value. For a fresh owner that source exists only in the
    // candidate until publication; initialized owners have the same tuple in
    // their live Store and are revalidated against it at publish time.
    prepared.source_facet_count = facet_count;
    prepared.source_node_budget = working_store.node_budget();
    prepared.source_revision = working_store.revision();
    prepared.source_identity = working_store.identity();

    const SurfacePaintRevision before_revision = working_store.revision();
    SurfacePaintRevision after_revision = before_revision;
    after_revision.commit_revision = expected_commit_revision;
    after_revision.stroke_id = stroke_id;

    SurfacePaintSparseStructuralCandidate structural_candidate;
    const auto transaction_start = std::chrono::steady_clock::now();
    SurfacePaintSparseStructuralStoreStatus structural_status = receipt_path ?
        working_store.prepare_from_receipts(*before_receipt, *after_receipt,
            after_revision, touched_roots, prepared.transaction, structural_candidate, completed_roots) :
        surface_paint_build_sparse_structural_transaction_verified(
            baseline_snapshot, result_snapshot, baseline_identity,
            result_identity, before_hash, after_hash, before_revision,
            after_revision, touched_roots, true, prepared.transaction);
    if (receipt_path) PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_store_validation_receipt stroke_id=" << stroke_id
            << " policy=immutable_payload_v1 result="
            << surface_paint_sparse_structural_store_status_name(structural_status)
            << " root_replacements=" << prepared.transaction.replacements.size()
            << " explicit_nodes=" << result_identity.explicit_node_count
            << " confinement=exact source_owner=bound proof=immutable_transaction";
    });
    log_elapsed_us("gpu_paint_commit_stage_store_transaction_build",
                   transaction_start);
    report.structural_status = structural_status;
    report.replacement_count = prepared.transaction.replacements.size();
    if (structural_status == SurfacePaintSparseStructuralStoreStatus::NoChange) {
        prepared.ready = true;
        prepared.no_change = true;
        prepared.prepared_revision = working_store.revision();
        prepared.prepared_store = std::move(working_store);
        out_candidate = std::move(prepared);
        report.status = GpuPaintSparseHierarchyStoreBridgeStatus::NoChange;
        out_report = report;
        return report.status;
    }
    if (structural_status != SurfacePaintSparseStructuralStoreStatus::Applied) {
        report.status = map_prepare_failure(structural_status);
        out_report = report;
        return report.status;
    }

    const auto working_prepare_start = std::chrono::steady_clock::now();
    if (!receipt_path) {
        structural_status = prepared_result_hierarchy != nullptr ?
            working_store.prepare_verified_shared(
                prepared.transaction, result_snapshot,
                std::move(prepared_result_hierarchy), structural_candidate) :
            working_store.prepare_verified(
                prepared.transaction, result_snapshot, structural_candidate);
    }
    log_elapsed_us("gpu_paint_commit_stage_store_working_prepare",
                   working_prepare_start);
    report.structural_status = structural_status;
    if (structural_status != SurfacePaintSparseStructuralStoreStatus::Applied) {
        report.status =
            GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected;
        out_report = report;
        return report.status;
    }
    structural_status = working_store.publish(structural_candidate);
    report.structural_status = structural_status;
    if (structural_status != SurfacePaintSparseStructuralStoreStatus::Applied) {
        report.status =
            GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected;
        out_report = report;
        return report.status;
    }

    prepared.ready = true;
    prepared.prepared_revision = working_store.revision();
    prepared.prepared_store = std::move(working_store);
    out_candidate = std::move(prepared);
    report.status = GpuPaintSparseHierarchyStoreBridgeStatus::Prepared;
    out_report = report;
    return report.status;
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintSparseHierarchy& result,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report)
{
    const SurfacePaintHierarchySnapshot baseline_snapshot = baseline.snapshot();
    const SurfacePaintHierarchySnapshot result_snapshot = result.snapshot();
    SurfacePaintSparseStructuralIdentity baseline_identity;
    SurfacePaintSparseStructuralIdentity result_identity;
    if (!surface_paint_sparse_structural_identity(
            baseline_snapshot, baseline_identity) ||
        !surface_paint_sparse_structural_identity(
            result_snapshot, result_identity))
        return GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;
    // visible_hash is exactly the canonical snapshot logical hash; reuse the
    // already-computed identities instead of two extra O(nodes) hash passes.
    const uint64_t before_hash = baseline_identity.visible_hash;
    const uint64_t after_hash = result_identity.visible_hash;
    return prepare_sparse_hierarchy_store_candidate_impl(
        owner, baseline, baseline_snapshot, result_snapshot,
        baseline_identity, result_identity, nullptr, before_hash, after_hash,
        mesh_revision, domain_revision, base_commit_revision,
        expected_commit_revision, stroke_id, facet_count, touched_roots,
        node_budget, out_candidate, out_report);
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_snapshot(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintSparseStructuralIdentity& baseline_identity,
    const SurfacePaintHierarchySnapshot& result_snapshot,
    const SurfacePaintSparseStructuralIdentity& result_identity,
    uint64_t after_hash,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report)
{
    const uint64_t before_hash = baseline_identity.visible_hash;
    return prepare_sparse_hierarchy_store_candidate_impl(
        owner, baseline, baseline_snapshot, result_snapshot,
        baseline_identity, result_identity, nullptr, before_hash, after_hash,
        mesh_revision, domain_revision, base_commit_revision,
        expected_commit_revision, stroke_id, facet_count, touched_roots,
        node_budget, out_candidate, out_report);
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_private_next(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintSparseStructuralIdentity& baseline_identity,
    const SurfacePaintHierarchySnapshot& result_snapshot,
    const SurfacePaintSparseStructuralIdentity& result_identity,
    uint64_t after_hash,
    std::shared_ptr<const SurfacePaintSparseHierarchy> result_hierarchy,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report)
{
    if (result_hierarchy == nullptr) {
        out_report = GpuPaintSparseHierarchyStorePrepareReport {};
        return GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;
    }
    const uint64_t before_hash = baseline_identity.visible_hash;
    return prepare_sparse_hierarchy_store_candidate_impl(
        owner, baseline, baseline_snapshot, result_snapshot,
        baseline_identity, result_identity, std::move(result_hierarchy),
        before_hash, after_hash, mesh_revision, domain_revision,
        base_commit_revision, expected_commit_revision, stroke_id, facet_count,
        touched_roots, node_budget, out_candidate, out_report);
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_receipts(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseStructuralSnapshotReceipt& before,
    const SurfacePaintSparseStructuralSnapshotReceipt& after,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report,
    const std::vector<SurfacePaintSparseStructuralCompletedRoots>* completed_roots)
{
    if (!owner.initialized || !before.valid() || !after.valid()) {
        out_report = GpuPaintSparseHierarchyStorePrepareReport {};
        return GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;
    }
    return prepare_sparse_hierarchy_store_candidate_impl(
        owner, *before.hierarchy_shared(), before.snapshot(), after.snapshot(),
        before.identity(), after.identity(), after.hierarchy_shared(),
        before.identity().visible_hash, after.identity().visible_hash,
        mesh_revision, domain_revision, base_commit_revision,
        expected_commit_revision, stroke_id, facet_count, touched_roots,
        node_budget, out_candidate, out_report, &before, &after, completed_roots);
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_publish_sparse_hierarchy_store_candidate(
    GpuPaintSparseHierarchyStoreOwner& owner,
    GpuPaintSparseHierarchyStoreCandidate& candidate,
    uint64_t authoritative_commit_revision)
{
    if (!candidate.ready ||
        owner.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion ||
        candidate.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion)
        return GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;
    const bool revision_contract_valid =
        candidate.source_facet_count != 0u &&
        candidate.source_node_budget != 0u && candidate.stroke_id != 0u &&
        candidate.transaction.before_revision == candidate.source_revision &&
        candidate.transaction.before_identity == candidate.source_identity &&
        candidate.transaction.after_revision.stroke_id == candidate.stroke_id &&
        (candidate.no_change ?
             (candidate.transaction.replacements.empty() &&
              candidate.prepared_revision == candidate.source_revision) :
             (!candidate.transaction.replacements.empty() &&
              candidate.prepared_revision ==
                  candidate.transaction.after_revision));
    if (!revision_contract_valid)
        return GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected;
    if (candidate.prepared_revision.commit_revision !=
            authoritative_commit_revision ||
        candidate.prepared_store.revision() != candidate.prepared_revision)
        return GpuPaintSparseHierarchyStoreBridgeStatus::RevisionMismatch;

    if (candidate.source_owner_initialized) {
        if (!initialized_owner_matches_source(owner, candidate))
            return GpuPaintSparseHierarchyStoreBridgeStatus::PublishRejected;
    } else if (!owner_is_fresh(owner) ||
               owner.reseed_count != candidate.source_reseed_count ||
               owner.last_stroke_id != candidate.source_last_stroke_id) {
        return GpuPaintSparseHierarchyStoreBridgeStatus::PublishRejected;
    }

    const SurfacePaintSparseStructuralIdentity prepared_identity =
        candidate.prepared_store.identity();
    const SurfacePaintSparseStructuralIdentity expected_identity =
        candidate.no_change ? candidate.source_identity :
                              candidate.transaction.after_identity;
    if (prepared_identity != expected_identity ||
        candidate.prepared_store.node_budget() != candidate.source_node_budget)
        return GpuPaintSparseHierarchyStoreBridgeStatus::CandidateRejected;

    static_assert(
        std::is_nothrow_move_constructible<
            GpuPaintSparseHierarchyStoreSlot>::value &&
        std::is_nothrow_move_assignable<
            GpuPaintSparseHierarchyStoreSlot>::value,
        "Store publication must remain a no-throw ownership transfer");
    using std::swap;
    swap(owner.store, candidate.prepared_store);
    owner.initialized = true;
    owner.facet_count = candidate.source_facet_count;
    owner.last_stroke_id = candidate.stroke_id;
    if (candidate.owner_was_reseeded)
        ++owner.reseed_count;

    const bool no_change = candidate.no_change;
    candidate.clear();
    return no_change ? GpuPaintSparseHierarchyStoreBridgeStatus::NoChange :
                       GpuPaintSparseHierarchyStoreBridgeStatus::Published;
}

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_cancel_sparse_hierarchy_store_candidate(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    GpuPaintSparseHierarchyStoreCandidate& candidate)
{
    (void) owner;
    candidate.clear();
    return GpuPaintSparseHierarchyStoreBridgeStatus::Cancelled;
}

} // namespace Slic3r::GUI
