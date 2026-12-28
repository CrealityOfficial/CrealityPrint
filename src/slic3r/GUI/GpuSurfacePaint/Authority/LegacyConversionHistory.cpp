#include "AuthorityProjectRegistry.hpp"
#include "../Integration/ApplicationHistoryRetention.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <new>

namespace Slic3r::GUI {
namespace {
bool same_key(const GpuPaintAuthorityModelVolumeKey& a, const GpuPaintAuthorityModelVolumeKey& b)
{
    return a.bridge_version == b.bridge_version && a.annotation_target == b.annotation_target &&
        a.project_identity == b.project_identity && a.object_id == b.object_id &&
        a.volume_id == b.volume_id && a.mesh_hash == b.mesh_hash;
}

bool same_boundary(const GpuPaintLegacyConversionBoundary& a, const GpuPaintLegacyConversionBoundary& b)
{
    return same_key(a.key, b.key) && a.mesh == b.mesh && a.original_snapshot == b.original_snapshot &&
        a.converted_snapshot == b.converted_snapshot && a.original_token == b.original_token &&
        a.converted_token == b.converted_token && a.original_active == b.original_active;
}

bool endpoints_present(const std::vector<UndoRedo::Snapshot>& snapshots,
    const GpuPaintLegacyConversionBoundary& boundary)
{
    if (!boundary.original_snapshot || boundary.original_snapshot >= boundary.converted_snapshot) return false;
    const auto first = std::lower_bound(snapshots.begin(), snapshots.end(), UndoRedo::Snapshot(boundary.original_snapshot));
    if (first == snapshots.end() || first->timestamp != boundary.original_snapshot ||
        first->model_id != boundary.key.project_identity || first->is_topmost() ||
        first->snapshot_data.snapshot_type != UndoRedo::SnapshotType::GizmoAction) return false;
    const auto next = first + 1;
    return next != snapshots.end() && next->timestamp == boundary.converted_snapshot &&
        (next->model_id == boundary.key.project_identity || next->is_topmost());
}

bool transparent_tool_suffix(const std::vector<UndoRedo::Snapshot>& snapshots,
    size_t converted, size_t observed, uint64_t project)
{
    if (converted > observed) return false;
    auto it = std::lower_bound(snapshots.begin(), snapshots.end(), UndoRedo::Snapshot(converted));
    const auto end = std::lower_bound(snapshots.begin(), snapshots.end(), UndoRedo::Snapshot(observed));
    if (it == snapshots.end() || end == snapshots.end() || it->timestamp != converted || end->timestamp != observed)
        return false;
    for (; it != end; ++it) {
        if (it->is_topmost() || it->model_id != project) return false;
        const auto type = it->snapshot_data.snapshot_type;
        if (type != UndoRedo::SnapshotType::Selection && type != UndoRedo::SnapshotType::EnteringGizmo &&
            type != UndoRedo::SnapshotType::LeavingGizmoNoAction && type != UndoRedo::SnapshotType::LeavingGizmoWithAction)
            return false;
    }
    return true;
}
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::record_legacy_conversion(
    const GpuPaintAuthorityModelVolumeKey& key, std::shared_ptr<const TriangleMesh> mesh,
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> original,
    uint64_t original_token, uint64_t converted_token,
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t before, size_t after,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = key.project_identity; report.first_failed_object_id = key.object_id;
    report.first_failed_volume_id = key.volume_id;
    const auto finish = [&](GpuPaintAuthorityProjectStatus status) { report.status = status; out_report = report; return status; };
    if (!on_owner_thread()) return finish(GpuPaintAuthorityProjectStatus::WrongThread);
    if (!valid_key(key) || key.project_identity != m_project_identity || !mesh || !original ||
        !original_token || !converted_token || original_token == converted_token || before >= after || after == 0u ||
        m_volume_owners.count(key.volume_id)) return finish(GpuPaintAuthorityProjectStatus::InvalidInput);
    uint64_t actual_original = 0u;
    if (!gpu_paint_authority_annotation_token(*original, actual_original) || actual_original != original_token)
        return finish(GpuPaintAuthorityProjectStatus::InvalidInput);
    const auto found = m_legacy_conversions.find(key.volume_id);
    // Replacing a suspended future is only legal after its actual application
    // branch was retired by take_snapshot(), never merely after a new dialog.
    if (found != m_legacy_conversions.end() && (!found->second.boundary.original_active ||
        found->second.boundary.converted_snapshot || found->second.suspended_owner))
        return finish(GpuPaintAuthorityProjectStatus::InvalidInput);
    LegacyConversionReceipt receipt;
    receipt.boundary = {key, std::move(mesh), after - 1u, after, original_token, converted_token, false};
    if (!endpoints_present(snapshots, receipt.boundary) || snapshots.back().timestamp != after ||
        !snapshots.back().is_topmost()) return finish(GpuPaintAuthorityProjectStatus::InvalidInput);
    receipt.original = std::move(original);
    try {
        auto candidate = m_legacy_conversions;
        candidate.insert_or_assign(key.volume_id, std::move(receipt));
        m_legacy_conversions.swap(candidate);
        return finish(GpuPaintAuthorityProjectStatus::Applied);
    } catch (const std::bad_alloc&) {
        report.core_status = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        return finish(GpuPaintAuthorityProjectStatus::CoreRejected);
    }
}

bool GpuPaintAuthorityProjectRegistry::legacy_conversion_boundary(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target,
    GpuPaintLegacyConversionBoundary& out) const
{
    if (!on_owner_thread() || !gpu_paint_history_target_available(snapshots, active, target)) return false;
    for (const auto& item : m_legacy_conversions) {
        const auto& b = item.second.boundary;
        if (b.key.project_identity != m_project_identity || !b.mesh || !endpoints_present(snapshots, b)) continue;
        if ((!b.original_active && target == b.original_snapshot &&
                transparent_tool_suffix(snapshots, b.converted_snapshot, active, b.key.project_identity)) ||
            (b.original_active && active == b.original_snapshot &&
                transparent_tool_suffix(snapshots, b.converted_snapshot, target, b.key.project_identity))) {
            out = b; return true;
        }
    }
    return false;
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::retain_legacy_conversion_page(
    const GpuPaintLegacyConversionBoundary& boundary,
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page, uint64_t source_token,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    const auto& key = boundary.key;
    report.project_identity = key.project_identity; report.first_failed_object_id = key.object_id;
    report.first_failed_volume_id = key.volume_id;
    const auto finish = [&](SurfacePaintAuthorityObligationStatus status) {
        const auto mapped = map_core_status(status, report); out_report = report; return mapped;
    };
    if (!on_owner_thread()) { report.status = GpuPaintAuthorityProjectStatus::WrongThread; out_report = report; return report.status; }
    GpuPaintLegacyConversionBoundary observed;
    if (boundary.original_active || !legacy_conversion_boundary(snapshots, active, target, observed) ||
        !same_boundary(observed, boundary) || source_token != boundary.converted_token || !page ||
        page->history_cursor() != 0u || page->page_authority_circuit_broken())
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    return retain_published_origin_page(key, boundary.mesh, page, source_token, out_report);
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::retain_published_origin_page(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page, uint64_t source_token,
    GpuPaintAuthorityProjectReport& out_report)
{
    GpuPaintAuthorityProjectReport report;
    report.project_identity = key.project_identity; report.first_failed_object_id = key.object_id;
    report.first_failed_volume_id = key.volume_id;
    const auto finish = [&](SurfacePaintAuthorityObligationStatus status) {
        const auto mapped = map_core_status(status, report); out_report = report; return mapped;
    };
    if (!on_owner_thread() || !page || page->history_cursor() || page->page_authority_circuit_broken())
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto value = page->current();
    const auto baseline = page->current_page_baseline();
    if (!value || !mesh || baseline.root_count != mesh->facets_count())
        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    if (verify_published_store_projection(key, page, baseline, source_token, report) != GpuPaintAuthorityProjectStatus::Ready) {
        out_report = report; return report.status;
    }
    const auto& owner = m_volume_owners.find(key.volume_id)->second;
    if (owner.canonical_page_owner) return finish(SurfacePaintAuthorityObligationStatus::Ready);
    // The immutable StoreProjection is the exact already-published import
    // seed. Retaining its existing native history needs no new paint value or
    // full topology conversion, and must not strengthen the import seal.
    if (!owner.canonical_store || value->cpu_hierarchy_owner() != owner.canonical_store->store.hierarchy_shared() ||
        owner.canonical_store->store.undo_depth() || owner.canonical_store->store.redo_depth() || !compatibility_history_aligned(owner))
        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    GpuPaintAuthorityCompatibilityReceipt receipt;
    if (!owner.compatibility_history.empty() && owner.compatibility_history.front()) {
        receipt = *owner.compatibility_history.front();
    } else {
        receipt.proof_kind = GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
        receipt.source_revision = baseline.revision; receipt.store_identity = baseline.compatibility_identity;
        receipt.annotation_token = source_token; receipt.barrier = report.published_barrier;
    }
    if (!valid_compatibility_receipt(key, baseline.root_count, receipt) || receipt.source_revision != baseline.revision ||
        receipt.store_identity != baseline.compatibility_identity || receipt.annotation_token != source_token ||
        receipt.barrier != report.published_barrier)
        return finish(SurfacePaintAuthorityObligationStatus::BarrierMismatch);
    GpuPaintCanonicalPageHistorySnapshot history;
    if (page->capture_page_history_snapshot(value, history) != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
        history.cursor() != 0u || history.values().empty() || history.values().front() != value)
        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
    try {
        auto candidate = m_volume_owners;
        auto& retained = candidate.find(key.volume_id)->second;
        retained.canonical_store.reset();
        retained.canonical_page_owner = page; retained.canonical_page_value = value;
        retained.canonical_page_identity = baseline.compatibility_identity;
        auto& proof = retained.canonical_page_proof;
        proof.origin_checkpoint = true; proof.version = baseline.version; proof.root_count = baseline.root_count;
        proof.revision = baseline.revision; proof.semantic_identity = baseline.semantic_identity;
        proof.default_state = baseline.default_state; proof.archive = baseline.archive;
        proof.canonical_source = baseline.canonical_source;
        proof.semantic_tree = baseline.receipt->page_semantic_tree();
        retained.compatibility_history.assign(1u, receipt); retained.compatibility_history_cursor = 0u;
        retained.page_checkpoints.clear();
        remember_page_checkpoint(retained, receipt);
        if (!page->page_history_snapshot_is_current(history))
            return finish(SurfacePaintAuthorityObligationStatus::PendingWork);
        m_volume_owners.swap(candidate);
        return finish(SurfacePaintAuthorityObligationStatus::Applied);
    } catch (const std::bad_alloc&) { return finish(SurfacePaintAuthorityObligationStatus::AllocationFailure); }
}

GpuPaintAuthorityProjectStatus GpuPaintAuthorityProjectRegistry::prepare_legacy_conversion_navigation(
    const GpuPaintLegacyConversionBoundary& boundary, const std::shared_ptr<const TriangleMesh>& mesh,
    uint64_t source_token, std::unique_ptr<GpuPaintAuthorityProjectRegistry>& out_candidate,
    GpuPaintAuthorityProjectReport& out_report) const
{
    GpuPaintAuthorityProjectReport report;
    const auto& key = boundary.key;
    report.project_identity = key.project_identity; report.first_failed_object_id = key.object_id;
    report.first_failed_volume_id = key.volume_id;
    const auto finish = [&](SurfacePaintAuthorityObligationStatus status) {
        const auto mapped = map_core_status(status, report); out_report = report; return mapped;
    };
    if (!on_owner_thread()) { report.status = GpuPaintAuthorityProjectStatus::WrongThread; out_report = report; return report.status; }
    const auto found = m_legacy_conversions.find(key.volume_id);
    if (!valid_key(key) || key.project_identity != m_project_identity || found == m_legacy_conversions.end() ||
        !same_boundary(found->second.boundary, boundary) || !mesh || boundary.mesh != mesh ||
        !boundary.original_snapshot || boundary.original_snapshot >= boundary.converted_snapshot ||
        source_token != (boundary.original_active ? boundary.original_token : boundary.converted_token))
        return finish(SurfacePaintAuthorityObligationStatus::InvalidInput);
    const auto& receipt = found->second;
    try {
        auto candidate = std::make_unique<GpuPaintAuthorityProjectRegistry>(*this);
        auto& prepared = candidate->m_legacy_conversions.find(key.volume_id)->second;
        if (!boundary.original_active) {
            const auto owner = m_volume_owners.find(key.volume_id);
            if (owner != m_volume_owners.end()) {
                SurfacePaintAuthorityObligationRecord record;
                if (owner->second.object_id != key.object_id || owner->second.mesh_hash != key.mesh_hash ||
                    m_registry.query(key.volume_id, record) != SurfacePaintAuthorityObligationStatus::Ready ||
                    record.route != SurfacePaintAuthorityRoute::Published || record.annotation_token != boundary.converted_token)
                    return finish(SurfacePaintAuthorityObligationStatus::AnnotationMismatch);
                if (owner->second.canonical_page_owner) {
                    const auto page = owner->second.canonical_page_owner;
                    const auto value = page->current();
                    if (!page->initialized() || page->page_authority_circuit_broken() ||
                        page->history_cursor() != 0u || !value || value->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
                        !owner->second.canonical_page_proof.origin_checkpoint || value->root_count() != mesh->facets_count())
                        return finish(SurfacePaintAuthorityObligationStatus::PendingWork);
                    std::shared_ptr<GpuPaintCanonicalStoreOwner> leased;
                    GpuPaintCanonicalPageBaseline baseline; GpuPaintAuthorityCompatibilityReceipt publication;
                    GpuPaintAuthorityProjectReport lease_report;
                    if (lease_canonical_page_for_painter(key, value->root_count(), value->logical_revision().mesh_revision,
                            value->logical_revision().domain_revision, boundary.converted_token,
                            leased, baseline, publication, lease_report) != GpuPaintAuthorityProjectStatus::Ready || leased != page ||
                        !valid_compatibility_receipt(key, value->root_count(), publication))
                        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
                    const auto captured = page->capture_page_history_snapshot(value, prepared.suspended_history);
                    if (captured != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared || prepared.suspended_history.cursor() != 0u ||
                        prepared.suspended_history.values().empty() || prepared.suspended_history.values().front() != value ||
                        !page->page_history_snapshot_is_current(prepared.suspended_history))
                        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
                } else {
                    const auto& store = owner->second.canonical_store;
                    if (!store || !store->initialized || store->facet_count != mesh->facets_count() ||
                        store->store.undo_depth() || store->store.redo_depth() || !compatibility_history_aligned(owner->second) ||
                        owner->second.compatibility_history.size() != 1u || owner->second.compatibility_history_cursor != 0u ||
                        store->store.revision() != record.store_revision || store->store.identity() != record.store_identity)
                        return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
                    GpuPaintAuthorityCompatibilityReceipt proof;
                    if (owner->second.compatibility_history.front()) proof = *owner->second.compatibility_history.front();
                    else {
                        // A strict initial import has its exact seal in the core
                        // Published record; it has not built full topology yet.
                        proof.proof_kind = GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin;
                        proof.source_revision = record.store_revision; proof.store_identity = record.store_identity;
                        proof.annotation_token = record.annotation_token; proof.barrier = record.barrier;
                    }
                    if (!valid_compatibility_receipt(key, store->facet_count, proof) ||
                        proof.annotation_token != boundary.converted_token || proof.barrier != record.barrier)
                        return finish(SurfacePaintAuthorityObligationStatus::BarrierMismatch);
                }
                prepared.suspended_owner = owner->second;
                prepared.suspended_record = record;
                const auto removed = candidate->m_registry.remove_volume(key.volume_id, key.mesh_hash);
                if (removed != SurfacePaintAuthorityObligationStatus::Applied) return finish(removed);
                candidate->m_volume_owners.erase(key.volume_id);
            }
            prepared.boundary.original_active = true;
        } else {
            if (m_volume_owners.count(key.volume_id) || bool(receipt.suspended_owner) != bool(receipt.suspended_record))
                return finish(SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch);
            if (receipt.suspended_owner) {
                const auto& owner = *receipt.suspended_owner;
                const auto& record = *receipt.suspended_record;
                if (owner.canonical_page_owner &&
                    (!owner.canonical_page_owner->page_history_snapshot_is_current(receipt.suspended_history) ||
                     owner.canonical_page_owner->history_cursor() != 0u))
                    return finish(SurfacePaintAuthorityObligationStatus::PendingWork);
                SurfacePaintAuthorityClaim claim;
                claim.volume_id = key.volume_id; claim.mesh_hash = key.mesh_hash;
                claim.store_revision = record.store_revision; claim.store_identity = record.store_identity;
                const auto claimed = candidate->m_registry.claim(claim);
                if (claimed != SurfacePaintAuthorityObligationStatus::Applied) return finish(claimed);
                SurfacePaintAuthorityPublication publication;
                publication.claim = claim; publication.barrier = record.barrier; publication.annotation_token = record.annotation_token;
                const auto published = candidate->m_registry.publish(publication);
                if (published != SurfacePaintAuthorityObligationStatus::Applied) return finish(published);
                candidate->m_volume_owners.emplace(key.volume_id, owner);
                prepared.suspended_owner.reset(); prepared.suspended_record.reset(); prepared.suspended_history = {};
            }
            prepared.boundary.original_active = false;
            prepared.prepared_original_selector.reset();
        }
        out_candidate = std::move(candidate);
        return finish(SurfacePaintAuthorityObligationStatus::Ready);
    } catch (const std::bad_alloc&) {
        return finish(SurfacePaintAuthorityObligationStatus::AllocationFailure);
    }
}

uint64_t GpuPaintAuthorityProjectRegistry::legacy_conversion_original_token(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh) const
{
    if (!on_owner_thread() || key.project_identity != m_project_identity || !mesh) return 0u;
    const auto found = m_legacy_conversions.find(key.volume_id);
    if (found == m_legacy_conversions.end() || !found->second.boundary.original_active ||
        !same_key(key, found->second.boundary.key) || mesh != found->second.boundary.mesh || m_volume_owners.count(key.volume_id)) return 0u;
    return found->second.boundary.original_token;
}

bool GpuPaintAuthorityProjectRegistry::legacy_conversion_original_active(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh, uint64_t token) const
{
    if (!on_owner_thread() || key.project_identity != m_project_identity) return false;
    const auto found = m_legacy_conversions.find(key.volume_id);
    return found != m_legacy_conversions.end() && found->second.boundary.original_active && same_key(key, found->second.boundary.key) &&
        mesh && mesh == found->second.boundary.mesh && token == found->second.boundary.original_token &&
        !m_volume_owners.count(key.volume_id);
}

std::shared_ptr<const TriangleSelector::TriangleSplittingData> GpuPaintAuthorityProjectRegistry::legacy_conversion_original(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh, uint64_t token) const
{
    if (!on_owner_thread() || key.project_identity != m_project_identity) return {};
    const auto found = m_legacy_conversions.find(key.volume_id);
    if (found == m_legacy_conversions.end() || !same_key(key, found->second.boundary.key) ||
        !mesh || mesh != found->second.boundary.mesh || token != found->second.boundary.original_token) return {};
    return found->second.original;
}

bool GpuPaintAuthorityProjectRegistry::remember_legacy_conversion_directions(
    uint64_t project, uint64_t object, const std::map<size_t, uint64_t>& transitions,
    const std::map<size_t, std::pair<size_t, uint64_t>>& predecessors)
{
    if (!on_owner_thread() || project != m_project_identity ||
        transitions.size() > kGpuPaintApplicationHistoryProofLimit || predecessors.size() > kGpuPaintApplicationHistoryProofLimit)
        return false;
    try {
        auto candidate = m_legacy_conversions;
        for (auto& item : candidate) {
            if (item.second.boundary.key.object_id != object || item.second.boundary.original_active) continue;
            // An empty runtime after re-entry must not erase the proven map
            // captured while the native history was still installed.
            if (!transitions.empty()) {
                item.second.transitions = transitions;
                item.second.predecessors = predecessors;
            }
        }
        m_legacy_conversions.swap(candidate);
        return true;
    } catch (const std::bad_alloc&) { return false; }
}

bool GpuPaintAuthorityProjectRegistry::legacy_conversion_directions(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page,
    size_t active, std::map<size_t, uint64_t>& transitions,
    std::map<size_t, std::pair<size_t, uint64_t>>& predecessors) const
{
    if (!on_owner_thread() || key.project_identity != m_project_identity) return false;
    const auto found = m_legacy_conversions.find(key.volume_id);
    const auto owner = m_volume_owners.find(key.volume_id);
    if (found == m_legacy_conversions.end() ||
        !same_key(key, found->second.boundary.key) || found->second.boundary.original_active ||
        active != found->second.boundary.converted_snapshot || !page || page->history_cursor() != 0u ||
        owner == m_volume_owners.end() || owner->second.canonical_page_owner != page) return false;
    auto next_transitions = found->second.transitions;
    auto next_predecessors = found->second.predecessors;
    transitions.swap(next_transitions); predecessors.swap(next_predecessors);
    return true;
}

bool GpuPaintAuthorityProjectRegistry::set_legacy_conversion_original_selector(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh,
    uint64_t token, std::shared_ptr<TriangleSelector> selector)
{
    if (!selector || !legacy_conversion_original_active(key, mesh, token)) return false;
    m_legacy_conversions.find(key.volume_id)->second.prepared_original_selector = std::move(selector);
    return true;
}

std::shared_ptr<TriangleSelector> GpuPaintAuthorityProjectRegistry::take_legacy_conversion_original_selector(
    const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<const TriangleMesh>& mesh, uint64_t token)
{
    if (!legacy_conversion_original_active(key, mesh, token)) return {};
    return std::move(m_legacy_conversions.find(key.volume_id)->second.prepared_original_selector);
}

std::optional<GpuPaintAuthorityModelVolumeKey>
GpuPaintAuthorityProjectRegistry::retire_legacy_conversion_seed_after_restore(
    uint64_t project, uint64_t object, uint64_t volume,
    const std::shared_ptr<const TriangleMesh>& mesh, uint64_t loaded_token)
{
    if (!on_owner_thread() || project != m_project_identity || !mesh || !loaded_token) return {};
    const auto conversion = m_legacy_conversions.find(volume);
    const auto owner = m_volume_owners.find(volume);
    if (conversion == m_legacy_conversions.end() || owner == m_volume_owners.end()) return {};
    auto& receipt = conversion->second;
    const auto& key = receipt.boundary.key;
    if (receipt.boundary.original_active || key.object_id != object || receipt.boundary.mesh != mesh ||
        owner->second.object_id != object || owner->second.mesh_hash != key.mesh_hash) return {};
    SurfacePaintAuthorityObligationRecord record;
    if (m_registry.query(volume, record) != SurfacePaintAuthorityObligationStatus::Ready ||
        record.route != SurfacePaintAuthorityRoute::Published || record.annotation_token == loaded_token) return {};
    if (const auto& page = owner->second.canonical_page_owner) {
        const auto value = page->current();
        if (!page->initialized() || page->history_size() || page->history_cursor() ||
            !value || value->kind() != GpuPaintCanonicalStoreValueKind::StoreProjection ||
            !owner->second.canonical_page_proof.origin_checkpoint) return {};
        std::shared_ptr<GpuPaintCanonicalStoreOwner> leased;
        GpuPaintCanonicalPageBaseline baseline;
        GpuPaintAuthorityCompatibilityReceipt publication;
        GpuPaintAuthorityProjectReport report;
        if (lease_canonical_page_for_painter(key, uint32_t(mesh->facets_count()),
                record.store_revision.mesh_revision, record.store_revision.domain_revision,
                record.annotation_token, leased, baseline, publication, report) != GpuPaintAuthorityProjectStatus::Ready ||
            leased != page) return {};
    } else {
        const auto& store = owner->second.canonical_store;
        if (!store || !store->initialized || store->store.undo_depth() || store->store.redo_depth() ||
            store->store.revision() != record.store_revision || store->store.identity() != record.store_identity ||
            !compatibility_history_aligned(owner->second) || owner->second.compatibility_history.size() != 1u) return {};
    }
    if (m_registry.remove_volume(volume, key.mesh_hash) != SurfacePaintAuthorityObligationStatus::Applied) return {};
    m_volume_owners.erase(owner);
    receipt.transitions.clear(); receipt.predecessors.clear();
    return key;
}

std::vector<size_t> GpuPaintAuthorityProjectRegistry::legacy_conversion_retention_targets() const
{
    std::vector<size_t> targets;
    if (!on_owner_thread()) return targets;
    targets.reserve(m_legacy_conversions.size() * 2u);
    for (const auto& item : m_legacy_conversions) {
        const auto& b = item.second.boundary;
        if (b.original_snapshot && b.converted_snapshot) {
            targets.push_back(b.original_snapshot); targets.push_back(b.converted_snapshot);
        }
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    return targets;
}

void GpuPaintAuthorityProjectRegistry::legacy_conversion_snapshot_taken(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t previous_active, size_t new_active)
{
    if (!on_owner_thread() || new_active <= previous_active || snapshots.size() < 2u ||
        snapshots.back().timestamp != new_active || snapshots[snapshots.size() - 2u].timestamp != new_active - 1u) return;
    for (auto& item : m_legacy_conversions) {
        auto& receipt = item.second;
        auto& b = receipt.boundary;
        // take_snapshot records the same pre-action value with a fresh time on
        // a branch. Carry only its already-proven endpoint, before ordinary GC.
        if (!b.original_active && previous_active == b.converted_snapshot &&
            snapshots[snapshots.size() - 2u].model_id == b.key.project_identity)
            b.converted_snapshot = new_active - 1u;
        if (b.original_active && b.converted_snapshot && previous_active <= b.original_snapshot) {
            b.original_snapshot = b.converted_snapshot = 0u;
            receipt.suspended_owner.reset(); receipt.suspended_record.reset(); receipt.suspended_history = {};
            receipt.transitions.clear(); receipt.predecessors.clear();
        }
    }
    prune_legacy_conversion_history(snapshots);
}

void GpuPaintAuthorityProjectRegistry::prune_legacy_conversion_history(const std::vector<UndoRedo::Snapshot>& snapshots)
{
    if (!on_owner_thread()) return;
    for (auto it = m_legacy_conversions.begin(); it != m_legacy_conversions.end();) {
        if (endpoints_present(snapshots, it->second.boundary)) { ++it; continue; }
        if (!it->second.boundary.original_active) { it = m_legacy_conversions.erase(it); continue; }
        it->second.boundary.original_snapshot = it->second.boundary.converted_snapshot = 0u;
        it->second.suspended_owner.reset(); it->second.suspended_record.reset(); it->second.suspended_history = {};
        it->second.transitions.clear(); it->second.predecessors.clear();
        ++it;
    }
}
} // namespace Slic3r::GUI
