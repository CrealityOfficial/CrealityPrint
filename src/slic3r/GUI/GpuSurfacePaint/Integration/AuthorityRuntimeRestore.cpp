#include "AuthorityRuntimeRestore.hpp"

#include "libslic3r/ModelVolume.hpp"

#include <new>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool make_authority_compatibility_receipt(
    const GpuPaintHierarchyCompatibilityHistoryReceipt& source,
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintAuthorityClaim& claim, uint32_t expected_facet_count,
    const SurfacePaintCompatibilityBarrierToken& expected_barrier,
    uint64_t expected_annotation_token,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt) noexcept
{
    const SurfacePaintCompatibilityBarrierToken& barrier = source.barrier;
    if (source.bridge_version !=
            kGpuPaintHierarchyCompatibilityBridgeVersion ||
        source.volume_id != key.volume_id || source.mesh_hash != key.mesh_hash ||
        source.revision != claim.store_revision ||
        source.store_identity != claim.store_identity ||
        source.annotation_token == 0u ||
        source.annotation_token != expected_annotation_token ||
        expected_facet_count == 0u || source.topology == nullptr ||
        source.canonical_topology == nullptr || source.topology_hash == 0u ||
        source.topology->topology_version !=
            kSurfacePaintCompatibilityTopologyVersion ||
        source.topology->facet_count != expected_facet_count ||
        source.topology->facet_edges.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        source.canonical_topology->facet_count != expected_facet_count ||
        source.canonical_topology->canonical.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        source.canonical_topology->hash != source.topology_hash ||
        source.selector_bit_count != barrier.selector_bit_count ||
        barrier != expected_barrier ||
        barrier.barrier_version != kSurfacePaintCompatibilityBarrierVersion ||
        barrier.volume_id != key.volume_id ||
        barrier.mesh_revision != source.revision.mesh_revision ||
        barrier.domain_revision != source.revision.domain_revision ||
        barrier.commit_revision != source.revision.commit_revision ||
        barrier.store_logical_hash != source.store_identity.visible_hash ||
        barrier.hierarchy_hash != source.store_identity.visible_hash ||
        barrier.materialization_plan_hash == 0u ||
        barrier.facet_count != expected_facet_count || barrier.input_hash == 0u)
        return false;

    GpuPaintAuthorityCompatibilityReceipt receipt;
    receipt.source_revision = source.revision;
    receipt.store_identity = source.store_identity;
    receipt.annotation_token = source.annotation_token;
    receipt.barrier = source.barrier;
    receipt.source_topology_hash = source.topology_hash;
    receipt.topology = source.topology;
    receipt.canonical_topology = source.canonical_topology;
    receipt.composed_projection = source.composed_projection;
    static_assert(std::is_nothrow_move_assignable<
                      GpuPaintAuthorityCompatibilityReceipt>::value,
                  "Compatibility receipt conversion must not throw");
    out_receipt = std::move(receipt);
    return true;
}

bool project_status_applied(GpuPaintAuthorityProjectStatus status)
{
    return status == GpuPaintAuthorityProjectStatus::Applied ||
           status == GpuPaintAuthorityProjectStatus::NoChange;
}

// Shared new-entry/history decoder. A retained complete Store is never
// replaced by this result: History uses only its exact identity/proof to select
// an existing cursor. This handles nonminimal 3MF bytes without reverse plans.
GpuPaintAuthorityRuntimeRestoreStatus prepare_complete_annotation_import(
    const FacetsAnnotation& annotation, const GpuPaintAuthorityRuntimeRestoreRequest& request,
    GpuPaintSparseHierarchyStoreOwner& out_store, GpuPaintAuthorityReloadImportReport& out_report,
    std::shared_ptr<GpuPaintAuthorityEntryImport>& out_task, uint64_t annotation_token, bool allow_empty_value = false,
    bool history_identity_only = false)
{
    GpuPaintAuthorityReloadImportRequest import_request;
    import_request.volume_id = request.key.volume_id;
    import_request.allow_empty_value = allow_empty_value;
    import_request.history_identity_only = history_identity_only;
    import_request.refresh_host_budget = request.import_refresh_host_budget && !history_identity_only;
    import_request.max_state = request.import_max_state;
    import_request.gpu_headroom_bytes = request.import_gpu_headroom_bytes;
    import_request.facet_count = request.facet_count;
    import_request.new_epoch_revision = request.new_epoch_revision;
    import_request.structural_node_budget = request.structural_node_budget;
    if (request.prepare_import_async && !annotation.get_data().triangles_to_split.empty()) {
        auto task = request.entry_import;
        if (task && !task->matches(request.key, request.new_epoch_revision, annotation.timestamp())) {
            task->cancel();
            return GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected;
        }
        if (!task) task = std::make_shared<GpuPaintAuthorityEntryImport>(
            request.key, import_request, annotation.timestamp(), annotation_token);
        if (!request.import_worker_start_allowed || !task->advance(annotation.get_data())) {
            out_task = std::move(task);
            return GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport;
        }
        task->take(out_store, out_report);
    } else {
        const bool empty_native_entry = allow_empty_value && !history_identity_only &&
            annotation.get_data().triangles_to_split.empty() && annotation.get_data().bitstream.empty();
        GpuPaintSparseHierarchyStoreOwner empty_candidate;
        if (empty_native_entry) {
            // Empty native entry has no decoder work, but its Page derivatives
            // and first commit still require the ordinary host/device reserve.
            // Do not use history's smaller identity-only reserve for this path.
            const uint64_t input_bytes = gpu_paint_entry_add(4096u,
                (uint64_t(annotation.get_data().used_states.size()) + 7u) / 8u);
            const auto plan = gpu_paint_plan_entry_preparation(surface_paint_query_host_memory(),
                surface_paint_host_memory().stats(), input_bytes, import_request.facet_count,
                0u, 0u, sizeof(SurfacePaintHierarchyNodeSnapshot), 0u,
                import_request.max_output_bytes, import_request.gpu_headroom_bytes, false);
            out_report.private_limit_bytes = plan.private_limit;
            out_report.downstream_host_reserve = plan.downstream_host_reserve;
            out_report.downstream_gpu_reserve = plan.downstream_gpu_reserve;
            if (!plan.admitted()) {
                out_report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
                out_report.failure = !plan.host_admitted ? GpuPaintEntryFailure::HostAdmission : GpuPaintEntryFailure::GpuAdmission;
                return GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected;
            }
            import_request.max_output_bytes = plan.private_limit;
        }
        gpu_paint_import_authority_store_from_annotation(annotation.get_data(), import_request,
            empty_native_entry ? empty_candidate : out_store, out_report);
        if (empty_native_entry && out_report.status == GpuPaintAuthorityReloadImportStatus::Imported) {
            const auto plan = gpu_paint_plan_entry_publication(surface_paint_query_host_memory(),
                surface_paint_host_memory().stats(), import_request.facet_count,
                out_report.retained_counts(),
                import_request.gpu_headroom_bytes, false);
            out_report.downstream_host_reserve = plan.downstream_host_reserve;
            out_report.downstream_gpu_reserve = plan.downstream_gpu_reserve;
            if (!plan.admitted()) {
                out_report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
                out_report.failure = !plan.host_admitted ? GpuPaintEntryFailure::HostAdmission : GpuPaintEntryFailure::GpuAdmission;
                return GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected;
            }
            out_store = std::move(empty_candidate);
        }
    }
    if (out_report.status == GpuPaintAuthorityReloadImportStatus::EmptyLegacyValue)
        return GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable;
    if (out_report.status != GpuPaintAuthorityReloadImportStatus::Imported ||
        !out_report.semantic_equivalence_verified || !out_report.exact_legacy_value_validated ||
        out_report.annotation_token != annotation_token ||
        out_report.exact_import_barrier.barrier_version != kSurfacePaintExactImportBarrierVersion)
        return GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected;
    return GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported;
}

enum class HistorySearchStatus : uint8_t {
    Unique = 0,
    NoMatch,
    Ambiguous,
    Pending,
    Rejected
};

GpuPaintHierarchyCompatibilityStatus prepare_history_compatibility(
    GpuPaintHierarchyCompatibilityOwner& compatibility_owner,
    const GpuPaintSparseHierarchyStoreOwner& store,
    const TriangleMesh& mesh,
    const GpuPaintAuthorityRuntimeRestoreRequest& request,
    GpuPaintHierarchyCompatibilityCandidate& out_candidate,
    GpuPaintHierarchyCompatibilityReport& out_report)
{
    const GpuPaintHierarchyCompatibilityStatus required =
        gpu_paint_require_hierarchy_compatibility_publication(
            compatibility_owner, request.rollout_stage);
    if (required !=
        GpuPaintHierarchyCompatibilityStatus::StoreUnpublished)
        return required;
    GpuPaintHierarchyCompatibilityPrepareRequest prepare;
    prepare.rollout_stage = request.rollout_stage;
    prepare.volume_id = request.key.volume_id;
    prepare.revision = store.store.revision();
    prepare.store_identity = store.store.identity();
    prepare.mesh_hash = request.key.mesh_hash;
    prepare.structural_store_published = true;
    prepare.has_pending_work = false;
    prepare.inherited_legacy_baseline =
        request.inherited_legacy_baseline;
    prepare.budget = request.compatibility_budget;
    return gpu_paint_prepare_hierarchy_compatibility_candidate(
        compatibility_owner, store.store, mesh, prepare, out_candidate,
        out_report);
}

HistorySearchStatus find_unique_history_match(
    const GpuPaintSparseHierarchyStoreOwner& durable,
    const TriangleMesh& mesh,
    const FacetsAnnotation& annotation,
    const GpuPaintAuthorityRuntimeRestoreRequest& request,
    GpuPaintSparseHierarchyStoreOwner& out_match,
    GpuPaintHierarchyCompatibilityOwner& out_compatibility_owner,
    const SurfacePaintSparseStructuralIdentity* exact_decoded_identity = nullptr)
{
    size_t match_count = 0u;
    GpuPaintSparseHierarchyStoreOwner selected;
    // Current, undo and redo entries all describe the same immutable mesh.
    // Keep one owner for the complete search so its frozen topology and
    // canonical-topology caches are built once instead of once per history
    // entry. Candidates remain iteration-local: retaining the first matching
    // candidate while probing later entries would temporarily keep two large
    // selector/annotation payloads alive on multi-million-facet meshes.
    GpuPaintHierarchyCompatibilityOwner compatibility_owner;
    const auto consider = [&](const GpuPaintSparseHierarchyStoreOwner& value) {
        if (exact_decoded_identity != nullptr) {
            if (value.store.identity() != *exact_decoded_identity ||
                value.store.hierarchy().default_state() != SurfacePaintState::Unpainted)
                return HistorySearchStatus::Unique;
            if (++match_count > 1u) return HistorySearchStatus::Ambiguous;
            selected = value; // Retain its history, never the decoded history-free epoch.
            return HistorySearchStatus::Unique;
        }
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        const GpuPaintHierarchyCompatibilityStatus compatibility_status =
            prepare_history_compatibility(
                compatibility_owner, value, mesh, request, candidate, report);
        if (compatibility_status ==
            GpuPaintHierarchyCompatibilityStatus::PendingWork)
            return HistorySearchStatus::Pending;
        if (compatibility_status !=
            GpuPaintHierarchyCompatibilityStatus::Prepared)
            return HistorySearchStatus::Rejected;
        if (candidate.selector_data() != annotation.get_data())
            return HistorySearchStatus::Unique;
        ++match_count;
        if (match_count > 1u)
            return HistorySearchStatus::Ambiguous;
        selected = value;
        return HistorySearchStatus::Unique;
    };

    HistorySearchStatus status = consider(durable);
    if (status == HistorySearchStatus::Rejected ||
        status == HistorySearchStatus::Pending)
        return status;

    GpuPaintSparseHierarchyStoreOwner cursor = durable;
    const size_t undo_depth = cursor.store.undo_depth();
    for (size_t step = 0u; step < undo_depth; ++step) {
        if (cursor.store.undo() !=
            SurfacePaintSparseStructuralStoreStatus::Applied)
            return HistorySearchStatus::Rejected;
        status = consider(cursor);
        if (status == HistorySearchStatus::Rejected ||
            status == HistorySearchStatus::Pending ||
            status == HistorySearchStatus::Ambiguous)
            return status;
    }

    cursor = durable;
    const size_t redo_depth = cursor.store.redo_depth();
    for (size_t step = 0u; step < redo_depth; ++step) {
        if (cursor.store.redo() !=
            SurfacePaintSparseStructuralStoreStatus::Applied)
            return HistorySearchStatus::Rejected;
        status = consider(cursor);
        if (status == HistorySearchStatus::Rejected ||
            status == HistorySearchStatus::Pending ||
            status == HistorySearchStatus::Ambiguous)
            return status;
    }
    if (match_count == 0u)
        return HistorySearchStatus::NoMatch;
    out_match = std::move(selected);
    // Move the warmed owner into the selected restore path. The final exact
    // candidate is still rebuilt once (to preserve bounded peak memory), but
    // that rebuild reuses the already-frozen topology caches.
    out_compatibility_owner = std::move(compatibility_owner);
    return HistorySearchStatus::Unique;
}

} // namespace

const char* gpu_paint_authority_runtime_restore_status_name(
    GpuPaintAuthorityRuntimeRestoreStatus status)
{
    switch (status) {
    case GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable: return "ready_durable";
    case GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported: return "ready_imported";
    case GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable: return "not_applicable";
    case GpuPaintAuthorityRuntimeRestoreStatus::InvalidInput: return "invalid_input";
    case GpuPaintAuthorityRuntimeRestoreStatus::AnnotationTokenRejected: return "annotation_token_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::DurableStoreRejected: return "durable_store_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::HistoryNoMatch: return "history_no_match";
    case GpuPaintAuthorityRuntimeRestoreStatus::HistoryAmbiguous: return "history_ambiguous";
    case GpuPaintAuthorityRuntimeRestoreStatus::HistoryRejected: return "history_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport: return "deferred_import";
    case GpuPaintAuthorityRuntimeRestoreStatus::DeferredCompatibility: return "deferred_compatibility";
    case GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected: return "import_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::CompatibilityRejected: return "compatibility_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::PublishedBarrierMismatch: return "published_barrier_mismatch";
    case GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected: return "registry_rejected";
    case GpuPaintAuthorityRuntimeRestoreStatus::AllocationFailure: return "allocation_failure";
    }
    return "unknown";
}

GpuPaintAuthorityRuntimeRestoreStatus
gpu_paint_prepare_authority_runtime_restore(
    GpuPaintAuthorityProjectRegistry& live_registry,
    const TriangleMesh& mesh,
    FacetsAnnotation& annotation,
    const GpuPaintAuthorityRuntimeRestoreRequest& request,
    GpuPaintAuthorityRuntimeRestoreCandidate& out_candidate,
    GpuPaintAuthorityRuntimeRestoreReport& out_report)
{
    GpuPaintAuthorityRuntimeRestoreReport report;
    if (request.restore_version != kGpuPaintAuthorityRuntimeRestoreVersion ||
        !gpu_paint_hierarchy_authority_enabled(request.rollout_stage) ||
        request.key.project_identity ==
            kGpuPaintAuthorityInvalidProjectIdentity ||
        request.key.object_id == kGpuPaintAuthorityInvalidObjectId ||
        request.key.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        request.key.mesh_hash == 0u || request.facet_count == 0u ||
        request.new_epoch_revision.mesh_revision == 0u ||
        request.new_epoch_revision.domain_revision == 0u ||
        request.structural_node_budget == 0u) {
        out_report = report;
        return report.status;
    }
    // A pending worker's token belongs to frozen bytes. Only an unchanged
    // timestamp AND the full target/mesh/revision tuple permit O(1) polling.
    if (request.entry_import && request.entry_import->matches(
            request.key, request.new_epoch_revision, annotation.timestamp()))
        report.annotation_token = request.entry_import->annotation_token();
    if ((!report.annotation_token && !gpu_paint_authority_annotation_token(
            annotation.get_data(), report.annotation_token)) || !report.annotation_token) {
        report.status =
            GpuPaintAuthorityRuntimeRestoreStatus::AnnotationTokenRejected;
        out_report = report;
        return report.status;
    }

    try {
        // An explicit application-navigation lease is part of this request's
        // identity, even when Model has moved back to a Published source value.
        // Validate before any durable/checkpoint fast return can ignore it.
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> imported_snapshot_registry;
        if (request.imported_snapshot_navigation) {
            GpuPaintAuthorityProjectReport navigation_report;
            const auto qualified = live_registry.prepare_imported_snapshot_reseed(request.key,
                request.facet_count, request.new_epoch_revision.mesh_revision,
                request.new_epoch_revision.domain_revision, request.imported_snapshot_navigation,
                request.application_snapshot_time, report.annotation_token, annotation.timestamp(),
                imported_snapshot_registry, navigation_report);
            if (qualified != GpuPaintAuthorityProjectStatus::Ready || !imported_snapshot_registry) {
                report.registry_status = qualified; report.core_status = navigation_report.core_status;
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                out_report = report; return report.status;
            }
        }
        GpuPaintAuthorityRuntimeRestoreCandidate prepared;
        GpuPaintAuthorityProjectReport durable_report;
        GpuPaintAuthorityCompatibilityReceipt page_publication;
        const auto page_status = live_registry.lease_canonical_page_for_painter(
            request.key, request.facet_count, request.new_epoch_revision.mesh_revision,
            request.new_epoch_revision.domain_revision, report.annotation_token,
            prepared.page_owner, prepared.page_baseline, page_publication, durable_report);
        if (page_status == GpuPaintAuthorityProjectStatus::Ready) {
            prepared.ready = true;
            report.durable_status = page_status;
            report.core_status = durable_report.core_status;
            report.published_registry_proof = true;
            report.annotation_unchanged = true;
            report.compatibility_status = GpuPaintHierarchyCompatibilityStatus::Published;
            report.status = GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
            out_candidate = std::move(prepared);
            out_report = report;
            return report.status;
        }
        if (page_status != GpuPaintAuthorityProjectStatus::NotApplicable) {
            // An application Undo/Redo may have restored a different exact
            // annotation. Only a previously published immutable Page checkpoint
            // may select an owner history position; token/hash equality alone
            // never manufactures a Page or a replacement CPU Store.
            std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
            GpuPaintAuthorityProjectReport checkpoint_report;
            const auto checkpoint_status = live_registry.lease_published_page_checkpoint_for_painter(
                request.key, request.facet_count, request.new_epoch_revision.mesh_revision,
                request.new_epoch_revision.domain_revision, report.annotation_token,
                prepared.page_owner, target, page_publication, checkpoint_report);
            report.durable_status = checkpoint_status;
            report.core_status = checkpoint_report.core_status;
            if (checkpoint_status == GpuPaintAuthorityProjectStatus::Ready &&
                prepared.page_owner && target) {
                GpuPaintCanonicalStoreShadowReport history_report;
                const auto history_status = prepared.page_owner->prepare_page_history_transition_to_value(
                    target, prepared.page_history_preflight, prepared.page_baseline, history_report);
                if (history_status != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
                    !prepared.page_history_preflight.armed() || !prepared.page_baseline.valid()) {
                    report.status = GpuPaintAuthorityRuntimeRestoreStatus::HistoryRejected;
                    out_report = report; return report.status;
                }
                prepared.private_registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(live_registry);
                GpuPaintAuthorityCompatibilityHistoryReuse reuse;
                GpuPaintAuthorityProjectReport rebind_report;
                report.registry_status = prepared.private_registry->rebind_published_page_checkpoint_for_painter(
                    request.key, prepared.page_owner, target, prepared.page_baseline,
                    report.annotation_token, reuse, rebind_report);
                report.core_status = rebind_report.core_status;
                if (report.registry_status != GpuPaintAuthorityProjectStatus::Applied) {
                    report.status = GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                    out_report = report; return report.status;
                }
                prepared.ready = true;
                report.history_reconciled = true;
                report.published_registry_proof = true;
                report.annotation_unchanged = true;
                report.compatibility_status = GpuPaintHierarchyCompatibilityStatus::Published;
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
                out_candidate = std::move(prepared); out_report = report;
                return report.status;
            }
            // Retain the owner and its redo branch on an expired/unproved token.
            // A controlled legacy import must explicitly retain that owner first.
            report.status = GpuPaintAuthorityRuntimeRestoreStatus::DurableStoreRejected;
            out_report = report; return report.status;
        }
        report.durable_status = live_registry.restore_canonical_store(
            request.key, request.facet_count,
            request.new_epoch_revision.mesh_revision,
            request.new_epoch_revision.domain_revision,
            report.annotation_token, prepared.store, durable_report);
        report.core_status = durable_report.core_status;
        SurfacePaintCompatibilityBarrierToken durable_barrier;
        const GpuPaintAuthorityRuntimeRestoreAdmission admission =
            gpu_paint_authority_runtime_restore_admission(
                report.durable_status, durable_report.core_status);
        bool pending_durable = false;
        bool published_durable = false;
        bool legacy_import = false;
        SurfacePaintCompatibilityBarrierToken import_proof;
        if (admission ==
            GpuPaintAuthorityRuntimeRestoreAdmission::Durable) {
            durable_barrier = durable_report.published_barrier;
            published_durable = true;
            report.published_registry_proof = true;
        } else if (admission ==
                   GpuPaintAuthorityRuntimeRestoreAdmission::PendingDurable) {
            GpuPaintAuthorityProjectReport pending_report;
            report.durable_status = live_registry.
                restore_canonical_store_for_pending_publication(
                    request.key, request.facet_count,
                    request.new_epoch_revision.mesh_revision,
                    request.new_epoch_revision.domain_revision,
                    prepared.store, pending_report);
            report.core_status = pending_report.core_status;
            if (report.durable_status !=
                GpuPaintAuthorityProjectStatus::Ready) {
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                    DurableStoreRejected;
                out_report = report;
                return report.status;
            }
            pending_durable = true;
            report.compatibility_deferred = true;
        } else if (admission ==
                   GpuPaintAuthorityRuntimeRestoreAdmission::
                       ReconcileHistory) {
            if (request.imported_snapshot_navigation) {
                // The Registry-issued lease proves this old epoch has no edit
                // history at all. Its pre-import CPU application snapshots were
                // never internal Store history; decode the exact current Model
                // once under normal entry budgets, without a duplicate identity
                // pass or a generic annotation-mismatch import exception.
                auto target_request = request;
                target_request.imported_snapshot_navigation.reset();
                target_request.allow_empty_annotation_import = true;
                GpuPaintAuthorityRuntimeRestoreCandidate target;
                GpuPaintAuthorityRuntimeRestoreReport target_report;
                const auto status = gpu_paint_prepare_authority_runtime_restore(*imported_snapshot_registry,
                    mesh, annotation, target_request, target, target_report);
                target_report.imported_snapshot_reseeded =
                    status == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && target.ready;
                if (target.ready || status == GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport ||
                    status == GpuPaintAuthorityRuntimeRestoreStatus::DeferredCompatibility)
                    out_candidate = std::move(target);
                out_report = target_report;
                return status;
            }
            GpuPaintAuthorityProjectReport history_report;
            report.durable_status = live_registry.
                restore_canonical_store_for_history_reconcile(
                    request.key, request.facet_count,
                    request.new_epoch_revision.mesh_revision,
                    request.new_epoch_revision.domain_revision,
                    report.annotation_token, prepared.store,
                    history_report);
            report.core_status = history_report.core_status;
            if (report.durable_status !=
                GpuPaintAuthorityProjectStatus::Ready) {
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                    DurableStoreRejected;
                out_report = report;
                return report.status;
            }
            SurfacePaintSparseStructuralIdentity decoded_identity;
            const bool complete_history = prepared.store.store.hierarchy().default_state() == SurfacePaintState::Unpainted;
            if (complete_history) {
                GpuPaintSparseHierarchyStoreOwner decoded;
                GpuPaintAuthorityReloadImportReport decoded_report;
                const auto decoded_status = prepare_complete_annotation_import(annotation, request, decoded,
                    decoded_report, prepared.entry_import, report.annotation_token, true, true);
                if (decoded_status == GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport) {
                    report.status = decoded_status;
                    out_candidate = std::move(prepared); out_report = report;
                    return report.status;
                }
                report.import_status = decoded_report.status;
                report.import_failure = decoded_report.failure;
                if (decoded_status != GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported) {
                    report.status = GpuPaintAuthorityRuntimeRestoreStatus::HistoryRejected;
                    out_report = report;
                    return report.status;
                }
                decoded_identity = decoded.store.identity();
                import_proof = decoded_report.exact_import_barrier;
                report.legacy_semantic_equivalence_verified = decoded_report.semantic_equivalence_verified;
                report.legacy_exact_value_validated = decoded_report.exact_legacy_value_validated;
                report.legacy_source_node_count = decoded_report.legacy_source_node_count;
                report.legacy_preflight_failure = decoded_report.preflight_failure;
            }
            GpuPaintSparseHierarchyStoreOwner matched;
            GpuPaintHierarchyCompatibilityOwner matched_compatibility_owner;
            const HistorySearchStatus search = find_unique_history_match(
                prepared.store, mesh, annotation, request, matched,
                matched_compatibility_owner, complete_history ? &decoded_identity : nullptr);
            if (search != HistorySearchStatus::Unique) {
                if (search == HistorySearchStatus::Pending) {
                    // The exact per-mesh producer lane is already occupied.
                    // Preserve the live registry, canonical Store and Model
                    // annotation exactly as they are; the owner-thread frame
                    // coordinator will retry after the producer releases the
                    // lane. Pending work is a scheduling state, not evidence
                    // that structural authority or its history is invalid.
                    report.compatibility_status =
                        GpuPaintHierarchyCompatibilityStatus::PendingWork;
                    report.compatibility_deferred = true;
                    if (!gpu_paint_capture_hierarchy_compatibility_lane(
                            request.key.volume_id, request.key.mesh_hash,
                            prepared.compatibility_lane_wait)) {
                        report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                            AllocationFailure;
                        out_report = report;
                        return report.status;
                    }
                    report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                        DeferredCompatibility;
                    out_candidate = std::move(prepared);
                    out_report = report;
                    return report.status;
                }
                report.status = search == HistorySearchStatus::NoMatch ?
                    GpuPaintAuthorityRuntimeRestoreStatus::HistoryNoMatch :
                    (search == HistorySearchStatus::Ambiguous ?
                         GpuPaintAuthorityRuntimeRestoreStatus::
                             HistoryAmbiguous :
                         GpuPaintAuthorityRuntimeRestoreStatus::
                             HistoryRejected);
                out_report = report;
                return report.status;
            }
            prepared.store = std::move(matched);
            prepared.compatibility = std::move(matched_compatibility_owner);
            if (complete_history) {
                SurfacePaintCompatibilityBarrierRequest rebase;
                rebase.volume_id = request.key.volume_id;
                const auto revision = prepared.store.store.revision();
                rebase.mesh_revision = revision.mesh_revision; rebase.domain_revision = revision.domain_revision;
                rebase.commit_revision = revision.commit_revision;
                rebase.store_logical_hash = rebase.expected_hierarchy_hash = decoded_identity.visible_hash;
                rebase.committed_snapshot_published = true;
                rebase.has_pending_work = false; // Exact retained history, selected above.
                SurfacePaintCompatibilityBarrierToken rebased;
                if (surface_paint_rebase_compatibility_barrier_token(rebase, import_proof, request.facet_count, rebased) !=
                    SurfacePaintCompatibilityResult::Success) {
                    report.status = GpuPaintAuthorityRuntimeRestoreStatus::HistoryRejected;
                    out_report = report; return report.status;
                }
                import_proof = rebased;
                legacy_import = true; // Direct exact publication, not a new epoch/history.
            }
            prepared.private_registry =
                std::make_unique<GpuPaintAuthorityProjectRegistry>(
                    live_registry);
            GpuPaintAuthorityProjectReport forget_report;
            report.registry_status = prepared.private_registry->forget_volume(
                request.key.project_identity, request.key.object_id,
                request.key.volume_id, forget_report);
            report.core_status = forget_report.core_status;
            if (report.registry_status !=
                GpuPaintAuthorityProjectStatus::Applied) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                out_report = report;
                return report.status;
            }
            report.history_reconciled = true;
        } else if (admission ==
                   GpuPaintAuthorityRuntimeRestoreAdmission::ImportNewEpoch) {
            // The Model annotation is already exact. Claiming a Store here
            // would create an unpublished project obligation and make the
            // immediately following slice fail after the gizmo closes.
            if (request.defer_legacy_import) {
                report.legacy_import_deferred = true;
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable;
                out_report = report;
                return report.status;
            }
            // 3MF owns exactly one surface-paint representation. Rebuild a
            // process-local structural Store only from the canonical legacy
            // annotation; no GPU-specific archive payload participates in
            // authority recovery.
            GpuPaintAuthorityReloadImportReport import_report;
            const auto import_status = prepare_complete_annotation_import(annotation, request, prepared.store,
                import_report, prepared.entry_import, report.annotation_token,
                request.allow_empty_annotation_import, false);
            if (import_status == GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport) {
                report.status = import_status;
                out_candidate = std::move(prepared); out_report = report;
                return report.status;
            }
            report.import_status = import_report.status;
            report.import_failure = import_report.failure;
            import_proof = import_report.exact_import_barrier;
            report.legacy_semantic_equivalence_verified =
                import_report.semantic_equivalence_verified;
            report.legacy_topology_normalized =
                import_report.topology_normalized;
            report.legacy_exact_value_validated =
                import_report.exact_legacy_value_validated;
            report.legacy_preflight_failure =
                import_report.preflight_failure;
            report.legacy_source_node_count =
                import_report.legacy_source_node_count;
            report.exact_legacy_bootstrap =
                import_report.exact_legacy_bootstrap;
            if (report.import_status ==
                GpuPaintAuthorityReloadImportStatus::EmptyLegacyValue) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable;
                out_report = report;
                return report.status;
            }
            if (report.import_status != GpuPaintAuthorityReloadImportStatus::Imported ||
                !import_report.semantic_equivalence_verified || !import_report.exact_legacy_value_validated ||
                import_report.annotation_token != report.annotation_token ||
                import_proof.barrier_version != kSurfacePaintExactImportBarrierVersion) {
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected;
                out_report = report;
                return report.status;
            }
            legacy_import = true;
            prepared.imported_new_epoch = true;
            report.imported_new_epoch = true;
        } else {
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::DurableStoreRejected;
            out_report = report;
            return report.status;
        }

        if (prepared.store.initialized &&
            prepared.store.store.hierarchy().default_state() ==
                SurfacePaintState::Inherited &&
            prepared.inherited_legacy_baseline == nullptr) {
            prepared.inherited_legacy_baseline =
                request.inherited_legacy_baseline;
            if (prepared.inherited_legacy_baseline == nullptr) {
                // An Inherited Store without its immutable process-local
                // baseline is only a partial value. Never reinterpret it as a
                // normal Store or silently publish an incomplete annotation.
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                    DurableStoreRejected;
                out_report = report;
                return report.status;
            }
        }

        if (legacy_import) {
            // Exact decoding proves the unchanged persisted annotation and
            // this complete Store are the same value. Publish the dedicated
            // initial-import proof, without fabricating a topology receipt or
            // a paint transaction. No-edit exit needs no reverse conversion.
            if (prepared.private_registry == nullptr)
                prepared.private_registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(live_registry);
            GpuPaintAuthorityProjectClaim claim;
            claim.key = request.key;
            claim.authority.volume_id = request.key.volume_id;
            claim.authority.mesh_hash = request.key.mesh_hash;
            claim.authority.store_revision = prepared.store.store.revision();
            claim.authority.store_identity = prepared.store.store.identity();
            GpuPaintAuthorityProjectReport registry_report;
            report.registry_status =
                prepared.private_registry->claim_canonical_store(
                    claim, prepared.store, registry_report);
            report.core_status = registry_report.core_status;
            if (!project_status_applied(report.registry_status)) {
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::
                    RegistryRejected;
                out_report = report;
                return report.status;
            }
            GpuPaintAuthorityProjectPublication publication;
            publication.key = request.key;
            publication.authority.claim = claim.authority;
            publication.authority.barrier = import_proof;
            publication.authority.annotation_token = report.annotation_token;
            report.registry_status = prepared.private_registry->publish(publication, registry_report);
            report.core_status = registry_report.core_status;
            if (!project_status_applied(report.registry_status)) {
                report.status = GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                out_report = report;
                return report.status;
            }
            prepared.ready = true;
            report.published_registry_proof = true;
            report.compatibility_status = GpuPaintHierarchyCompatibilityStatus::Published;
            report.compatibility_deferred = false;
            report.annotation_unchanged = true;
            report.status = prepared.imported_new_epoch ?
                GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported : GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
            out_candidate = std::move(prepared);
            out_report = report;
            return report.status;
        }

        if (pending_durable) {
            // restore_canonical_store() already proved the live annotation
            // mesh identity, revision and immutable Store identity against the
            // project registry. The record is still PublicationRequired, so
            // preserve that obligation without rebuilding the full per-facet
            // compatibility projection on the GUI thread.
            //
            // Keep compatibility as an explicit deferred obligation instead.
            // Interactive painting can resume from the canonical Store in
            // O(1) shared-block time, while strict save/slice callers remain
            // fail-closed and materialize the derived projection on demand.
            report.compatibility_status =
                gpu_paint_require_hierarchy_compatibility_publication(
                    prepared.compatibility, request.rollout_stage);
            if (report.compatibility_status !=
                GpuPaintHierarchyCompatibilityStatus::StoreUnpublished) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::
                        CompatibilityRejected;
                out_report = report;
                return report.status;
            }
            prepared.ready = true;
            report.compatibility_deferred = true;
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
            static_assert(std::is_nothrow_move_assignable<
                              GpuPaintAuthorityRuntimeRestoreCandidate>::value,
                          "Runtime restore publication must not allocate");
            out_candidate = std::move(prepared);
            out_report = report;
            return report.status;
        }

        if (published_durable) {
            // A Published durable record is categorically different from a
            // pending one: the exact legacy annotation is already installed
            // and the registry has admitted its token, barrier, Store revision
            // and immutable identity. Marking a fresh process-local owner as
            // StoreUnpublished used to launch a topology prewarm followed by a
            // second whole-model materialization of the unchanged revision on
            // every paint-tool re-entry. The local owner is only a cache; the
            // project registry remains the durable publication proof until the
            // next Store commit explicitly creates a new obligation.
            prepared.ready = true;
            report.compatibility_status =
                GpuPaintHierarchyCompatibilityStatus::Published;
            report.compatibility_deferred = false;
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
            static_assert(std::is_nothrow_move_assignable<
                              GpuPaintAuthorityRuntimeRestoreCandidate>::value,
                          "Runtime restore publication must not allocate");
            out_candidate = std::move(prepared);
            out_report = report;
            return report.status;
        }

        report.compatibility_status =
            gpu_paint_require_hierarchy_compatibility_publication(
                prepared.compatibility, request.rollout_stage);
        if (report.compatibility_status !=
            GpuPaintHierarchyCompatibilityStatus::StoreUnpublished) {
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::CompatibilityRejected;
            out_report = report;
            return report.status;
        }
        GpuPaintHierarchyCompatibilityPrepareRequest compatibility_request;
        compatibility_request.rollout_stage = request.rollout_stage;
        compatibility_request.volume_id = request.key.volume_id;
        compatibility_request.revision = prepared.store.store.revision();
        compatibility_request.store_identity = prepared.store.store.identity();
        compatibility_request.mesh_hash = request.key.mesh_hash;
        compatibility_request.structural_store_published = true;
        compatibility_request.has_pending_work = false;
        compatibility_request.inherited_legacy_baseline =
            request.inherited_legacy_baseline;
        compatibility_request.budget = request.compatibility_budget;
        GpuPaintHierarchyCompatibilityCandidate compatibility_candidate;
        GpuPaintHierarchyCompatibilityReport compatibility_report;
        report.compatibility_status =
            gpu_paint_prepare_hierarchy_compatibility_candidate(
                prepared.compatibility, prepared.store.store, mesh,
                compatibility_request, compatibility_candidate,
                compatibility_report);
        report.selector_bit_count = compatibility_report.selector_bit_count;
        if (report.compatibility_status !=
                GpuPaintHierarchyCompatibilityStatus::Prepared ||
            compatibility_candidate.selector_data() !=
                annotation.get_data()) {
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::CompatibilityRejected;
            out_report = report;
            return report.status;
        }
        if (prepared.private_registry == nullptr &&
            !prepared.imported_new_epoch &&
            compatibility_candidate.barrier_token() != durable_barrier) {
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::PublishedBarrierMismatch;
            out_report = report;
            return report.status;
        }

        if (prepared.imported_new_epoch ||
            report.history_reconciled) {
            if (prepared.private_registry == nullptr)
                prepared.private_registry =
                    std::make_unique<GpuPaintAuthorityProjectRegistry>(
                        live_registry);
            GpuPaintAuthorityProjectClaim claim;
            claim.key = request.key;
            claim.authority.volume_id = request.key.volume_id;
            claim.authority.mesh_hash = request.key.mesh_hash;
            claim.authority.store_revision = prepared.store.store.revision();
            claim.authority.store_identity = prepared.store.store.identity();
            GpuPaintAuthorityProjectReport registry_report;
            report.registry_status =
                prepared.private_registry->claim_canonical_store(
                    claim, prepared.store, registry_report);
            report.core_status = registry_report.core_status;
            if (!project_status_applied(report.registry_status)) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                out_report = report;
                return report.status;
            }
            GpuPaintAuthorityProjectPublication publication;
            publication.key = request.key;
            publication.authority.claim = claim.authority;
            publication.authority.barrier =
                compatibility_candidate.barrier_token();
            publication.authority.annotation_token = report.annotation_token;
            GpuPaintHierarchyCompatibilityHistoryReceipt bridge_receipt;
            GpuPaintAuthorityCompatibilityReceipt registry_receipt;
            if (!gpu_paint_capture_hierarchy_compatibility_history_receipt(
                    compatibility_candidate, bridge_receipt) ||
                !make_authority_compatibility_receipt(
                    bridge_receipt, publication.key,
                    publication.authority.claim, request.facet_count,
                    publication.authority.barrier,
                    publication.authority.annotation_token,
                    registry_receipt)) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::
                        CompatibilityRejected;
                out_report = report;
                return report.status;
            }
            publication.compatibility_receipt = std::move(registry_receipt);
            report.registry_status = prepared.private_registry->publish(
                publication, registry_report);
            report.core_status = registry_report.core_status;
            if (!project_status_applied(report.registry_status)) {
                report.status =
                    GpuPaintAuthorityRuntimeRestoreStatus::RegistryRejected;
                out_report = report;
                return report.status;
            }
        }

        report.compatibility_status =
            gpu_paint_publish_hierarchy_compatibility_candidate(
                prepared.compatibility, compatibility_candidate,
                prepared.store.store, mesh, annotation, nullptr,
                compatibility_report);
        report.annotation_unchanged =
            compatibility_report.annotation_unchanged;
        if (report.compatibility_status !=
                GpuPaintHierarchyCompatibilityStatus::Published ||
            compatibility_report.annotation_changed ||
            !compatibility_report.annotation_unchanged) {
            report.status =
                GpuPaintAuthorityRuntimeRestoreStatus::CompatibilityRejected;
            out_report = report;
            return report.status;
        }

        prepared.ready = true;
        report.status = prepared.imported_new_epoch ?
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported :
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable;
        static_assert(std::is_nothrow_move_assignable<
                          GpuPaintAuthorityRuntimeRestoreCandidate>::value,
                      "Runtime restore publication must not allocate");
        out_candidate = std::move(prepared);
        out_report = report;
        return report.status;
    } catch (const std::bad_alloc&) {
        report.status =
            GpuPaintAuthorityRuntimeRestoreStatus::AllocationFailure;
        out_report = report;
        return report.status;
    }
}

} // namespace Slic3r::GUI
