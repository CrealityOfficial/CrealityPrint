#include "CommitCoordinator.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {

namespace {

template<class T, class U>
void append_bounded_undo_unit(std::vector<T>& undo_stack,
                              U&& unit,
                              size_t history_horizon)
{
    if (history_horizon == 0u) {
        undo_stack.clear();
        return;
    }
    if (undo_stack.size() >= history_horizon) {
        const size_t expired_count =
            undo_stack.size() - history_horizon + 1u;
        undo_stack.erase(
            undo_stack.begin(),
            undo_stack.begin() + static_cast<std::ptrdiff_t>(expired_count));
    }
    undo_stack.emplace_back(std::forward<U>(unit));
}

bool implicit_root_seed_is_valid(const GpuPaintStoreDomainState& domain)
{
    if (!domain.implicit_root_projection ||
        domain.keys.size() != domain.states.size())
        return false;
    SurfacePaintCellKey previous;
    bool has_previous = false;
    for (size_t index = 0u; index < domain.keys.size(); ++index) {
        const SurfacePaintCellKey& key = domain.keys[index];
        if (!surface_paint_cell_key_is_valid(key) || key.level != 0u ||
            key.child_path != 0u || key.facet_id >= domain.facet_count ||
            !surface_paint_state_is_valid(domain.states[index]) ||
            domain.states[index] == SurfacePaintState::Unpainted ||
            (has_previous && !(previous < key)))
            return false;
        previous = key;
        has_previous = true;
    }
    return true;
}

SurfacePaintStoreResult root_overlay_store_result(
    GpuPaintRootOverlayStatus status)
{
    switch (status) {
    case GpuPaintRootOverlayStatus::Prepared:
    case GpuPaintRootOverlayStatus::Exported:
        return SurfacePaintStoreResult::Applied;
    case GpuPaintRootOverlayStatus::NoChange:
        return SurfacePaintStoreResult::NoChange;
    case GpuPaintRootOverlayStatus::RevisionMismatch:
        return SurfacePaintStoreResult::RevisionMismatch;
    case GpuPaintRootOverlayStatus::JournalOrderRejected:
        return SurfacePaintStoreResult::JournalOrderRejected;
    case GpuPaintRootOverlayStatus::JournalOldStateMismatch:
        return SurfacePaintStoreResult::JournalOldValueMismatch;
    case GpuPaintRootOverlayStatus::AllocationFailed:
        return SurfacePaintStoreResult::BudgetExceeded;
    case GpuPaintRootOverlayStatus::DomainMismatch:
    case GpuPaintRootOverlayStatus::InvalidInput:
        return SurfacePaintStoreResult::InvalidInput;
    }
    return SurfacePaintStoreResult::InvalidInput;
}

bool domain_layout_matches(bool implicit_root_projection,
                           uint32_t facet_count,
                           const std::vector<SurfacePaintCellKey>& domain_keys,
                           const GpuPaintStoreDomainState& target)
{
    if (target.facet_count != facet_count ||
        target.keys.size() != target.states.size())
        return false;
    if (!implicit_root_projection)
        return !target.implicit_root_projection && target.keys == domain_keys;
    if (target.implicit_root_projection)
        return implicit_root_seed_is_valid(target);
    if (target.keys.size() != facet_count)
        return false;
    for (uint32_t facet_id = 0u; facet_id < facet_count; ++facet_id) {
        if (target.keys[facet_id] != surface_paint_root_cell_key(facet_id))
            return false;
    }
    return true;
}

} // namespace

const char* gpu_paint_store_commit_error_name(GpuPaintStoreCommitError error)
{
    switch (error) {
    case GpuPaintStoreCommitError::None: return "none";
    case GpuPaintStoreCommitError::InvalidInput: return "invalid_input";
    case GpuPaintStoreCommitError::RevisionMismatch: return "revision_mismatch";
    case GpuPaintStoreCommitError::DomainLayoutMismatch: return "domain_layout_mismatch";
    case GpuPaintStoreCommitError::BaselineBuildFailed: return "baseline_build_failed";
    case GpuPaintStoreCommitError::ExpectedStateBuildFailed: return "expected_state_build_failed";
    case GpuPaintStoreCommitError::StoreApplyFailed: return "store_apply_failed";
    case GpuPaintStoreCommitError::PublishConflict: return "publish_conflict";
    }
    return "unknown";
}

const char* gpu_paint_store_history_error_name(GpuPaintStoreHistoryError error)
{
    switch (error) {
    case GpuPaintStoreHistoryError::None: return "none";
    case GpuPaintStoreHistoryError::UnknownMesh: return "unknown_mesh";
    case GpuPaintStoreHistoryError::NoTransaction: return "no_transaction";
    case GpuPaintStoreHistoryError::RevisionMismatch: return "revision_mismatch";
    case GpuPaintStoreHistoryError::DomainLayoutMismatch: return "domain_layout_mismatch";
    case GpuPaintStoreHistoryError::TargetStateMismatch: return "target_state_mismatch";
    case GpuPaintStoreHistoryError::StoreApplyFailed: return "store_apply_failed";
    case GpuPaintStoreHistoryError::PublishConflict: return "publish_conflict";
    }
    return "unknown";
}

void GpuPaintCommitCoordinator::reset() { m_meshes.clear(); }

void GpuPaintCommitCoordinator::invalidate_mesh(int mesh_idx) { m_meshes.erase(mesh_idx); }

bool GpuPaintCommitCoordinator::has_mesh(int mesh_idx) const { return m_meshes.find(mesh_idx) != m_meshes.end(); }

bool GpuPaintCommitCoordinator::requires_baseline_seed(
    int mesh_idx, const SurfacePaintStoreRevision& revision) const
{
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end() ||
        !position->second.implicit_root_projection ||
        position->second.root_overlay == nullptr)
        return true;
    const SurfacePaintStoreRevision& live =
        position->second.root_overlay->revision();
    return live.mesh_revision != revision.mesh_revision ||
           live.domain_revision != revision.domain_revision;
}

SurfacePaintStoreResult GpuPaintCommitCoordinator::build_store(
    const GpuPaintStoreDomainState& domain,
    const SurfacePaintStoreBudget&  budget,
    SurfacePaintStore&              out_store)
{
    if (domain.volume_id == kSurfacePaintInvalidVolumeId || domain.facet_count == 0u ||
        domain.keys.size() != domain.states.size())
        return SurfacePaintStoreResult::InvalidInput;

    SurfacePaintStoreNormalizedVolumeSeed seed;
    seed.volume_id = domain.volume_id;
    seed.facet_count = domain.facet_count;
    seed.default_state = SurfacePaintState::Unpainted;
    seed.normalized_leaves.reserve(domain.keys.size());
    for (size_t idx = 0u; idx < domain.keys.size(); ++idx) {
        if (!surface_paint_cell_key_is_valid(domain.keys[idx]) ||
            domain.keys[idx].facet_id >= domain.facet_count ||
            !surface_paint_state_is_valid(domain.states[idx]))
            return domain.keys[idx].facet_id >= domain.facet_count ? SurfacePaintStoreResult::FacetOutOfRange :
                                                                    SurfacePaintStoreResult::InvalidInput;
        if (domain.states[idx] != seed.default_state)
            seed.normalized_leaves.push_back({domain.keys[idx], domain.states[idx]});
    }
    return SurfacePaintStore::build_shadow_from_normalized(domain.revision, budget, {std::move(seed)}, out_store);
}

GpuPaintStoreCommitResult GpuPaintCommitCoordinator::commit_implicit_root(
    const GpuPaintStoreCommitRequest& request)
{
    GpuPaintStoreCommitResult result;
    result.persistent_root_overlay_used = true;
    const auto prepare_start = std::chrono::steady_clock::now();

    try {
        auto position = m_meshes.find(request.mesh_idx);
        const bool create_entry = position == m_meshes.end();
        bool replace_domain = create_entry;
        GpuPaintRootOverlayVersionPtr base_version;
        GpuPaintRootOverlayCandidate seed_candidate;

        if (!create_entry && position->second.implicit_root_projection &&
            position->second.root_overlay != nullptr) {
            const GpuPaintRootOverlayVersionPtr& live =
                position->second.root_overlay;
            const bool same_revision_domain =
                live->revision().mesh_revision ==
                    request.baseline.revision.mesh_revision &&
                live->revision().domain_revision ==
                    request.baseline.revision.domain_revision;
            if (same_revision_domain &&
                !gpu_paint_root_overlay_same_domain(
                    live, request.baseline.revision,
                    request.baseline.volume_id,
                    request.baseline.facet_count)) {
                result.error =
                    GpuPaintStoreCommitError::DomainLayoutMismatch;
                result.store_result = SurfacePaintStoreResult::InvalidInput;
                return result;
            }
            if (same_revision_domain) {
                if (live->revision() != request.baseline.revision) {
                    result.error = GpuPaintStoreCommitError::RevisionMismatch;
                    result.store_result =
                        SurfacePaintStoreResult::RevisionMismatch;
                    return result;
                }
                base_version = live;
                replace_domain = false;
            }
        }

        if (base_version == nullptr) {
            const GpuPaintRootOverlayStatus seed_status =
                gpu_paint_prepare_root_overlay_seed(
                    request.baseline.revision,
                    request.baseline.volume_id,
                    request.baseline.facet_count,
                    request.baseline.keys,
                    request.baseline.states,
                    seed_candidate);
            result.store_result = root_overlay_store_result(seed_status);
            if (seed_status != GpuPaintRootOverlayStatus::Prepared ||
                !seed_candidate.ready() ||
                seed_candidate.prepared_version() == nullptr) {
                result.error = GpuPaintStoreCommitError::BaselineBuildFailed;
                return result;
            }
            base_version = seed_candidate.prepared_version();
            replace_domain = true;
        }

        GpuPaintRootOverlayCandidate candidate;
        const GpuPaintRootOverlayStatus prepare_status =
            gpu_paint_prepare_root_overlay_journal_candidate(
                base_version, request.baseline.revision,
                request.stroke_seq, request.journal,
                request.force_revision_advance_on_no_change, candidate);
        result.store_result = root_overlay_store_result(prepare_status);
        if ((prepare_status != GpuPaintRootOverlayStatus::Prepared &&
             prepare_status != GpuPaintRootOverlayStatus::NoChange) ||
            !candidate.ready() || candidate.prepared_version() == nullptr) {
            result.error = prepare_status ==
                    GpuPaintRootOverlayStatus::RevisionMismatch ?
                GpuPaintStoreCommitError::RevisionMismatch :
                GpuPaintStoreCommitError::StoreApplyFailed;
            return result;
        }

        const auto& statistics = candidate.statistics();
        result.root_overlay_active_root_count =
            statistics.active_root_count;
        result.root_overlay_touched_page_count =
            statistics.touched_page_count;
        result.root_overlay_shared_page_count =
            statistics.shared_page_count;
        result.root_overlay_cloned_page_count =
            statistics.cloned_page_count;
        result.root_overlay_hash_scan_root_count =
            statistics.canonical_hash_scan_root_count;
        if (seed_candidate.ready()) {
            result.root_overlay_touched_page_count +=
                seed_candidate.touched_page_count();
            result.root_overlay_cloned_page_count +=
                seed_candidate.cloned_page_count();
            result.root_overlay_hash_scan_root_count +=
                seed_candidate.canonical_hash_scan_root_count();
        }

        const GpuPaintRootOverlayVersionPtr desired =
            candidate.prepared_version();
        result.root_overlay_allocated_page_count =
            desired->content()->allocated_page_count();
        result.logical_hash = desired->logical_hash();
        result.published_revision = desired->revision();

        std::shared_ptr<const HistoryTransaction> transaction;
        if (candidate.revision_advanced()) {
            HistoryTransaction prepared_transaction;
            prepared_transaction.stroke_seq = request.stroke_seq;
            prepared_transaction.volume_id = request.baseline.volume_id;
            prepared_transaction.mesh_revision =
                request.baseline.revision.mesh_revision;
            prepared_transaction.domain_revision =
                request.baseline.revision.domain_revision;
            prepared_transaction.before_hash = base_version->logical_hash();
            prepared_transaction.after_hash = desired->logical_hash();
            prepared_transaction.before_root_overlay =
                candidate.before_content();
            prepared_transaction.after_root_overlay =
                candidate.after_content();
            prepared_transaction.force_revision_advance =
                request.force_revision_advance_on_no_change;
            transaction = std::make_shared<const HistoryTransaction>(
                std::move(prepared_transaction));
        }

        std::chrono::steady_clock::time_point publish_start;
        if (create_entry) {
            MeshEntry entry;
            entry.root_overlay = desired;
            entry.facet_count = request.baseline.facet_count;
            entry.implicit_root_projection = true;
            if (transaction != nullptr)
                append_bounded_undo_unit(
                    entry.undo_stack, std::move(transaction),
                    m_history_horizon);
            publish_start = std::chrono::steady_clock::now();
            result.root_overlay_prepare_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    publish_start - prepare_start).count());
            m_meshes.emplace(request.mesh_idx, std::move(entry));
        } else {
            MeshEntry& entry = position->second;
            const GpuPaintRootOverlayVersionPtr expected_live =
                entry.root_overlay;
            if (!replace_domain &&
                expected_live != candidate.source_version()) {
                result.error = GpuPaintStoreCommitError::PublishConflict;
                result.logical_hash = 0u;
                result.published_revision = {};
                return result;
            }

            std::vector<std::shared_ptr<const HistoryTransaction>>
                prepared_undo;
            std::vector<std::shared_ptr<const HistoryTransaction>>
                prepared_redo;
            if (!replace_domain) {
                prepared_undo = entry.undo_stack;
                prepared_redo = entry.redo_stack;
            }
            if (transaction != nullptr) {
                append_bounded_undo_unit(
                    prepared_undo, std::move(transaction),
                    m_history_horizon);
                prepared_redo.clear();
            }

            // All allocation and validation is complete. The serialized GUI
            // owner publishes one immutable VersionPtr, then performs only
            // noexcept pointer/vector swaps for the associated history unit.
            publish_start = std::chrono::steady_clock::now();
            result.root_overlay_prepare_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    publish_start - prepare_start).count());
            if (entry.root_overlay != expected_live) {
                result.error = GpuPaintStoreCommitError::PublishConflict;
                result.logical_hash = 0u;
                result.published_revision = {};
                return result;
            }
            entry.root_overlay = desired;
            entry.store.reset();
            entry.publisher.reset();
            entry.facet_count = request.baseline.facet_count;
            entry.implicit_root_projection = true;
            entry.domain_keys.clear();
            using std::swap;
            swap(entry.undo_stack, prepared_undo);
            swap(entry.redo_stack, prepared_redo);
        }

        result.published = true;
        result.no_change = !candidate.revision_advanced();
        result.constant_time_publication =
            !create_entry && !replace_domain;
        result.root_overlay_publish_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - publish_start).count());
        return result;
    } catch (const std::bad_alloc&) {
        result.store_result = SurfacePaintStoreResult::BudgetExceeded;
        result.error = GpuPaintStoreCommitError::StoreApplyFailed;
        result.logical_hash = 0u;
        result.published_revision = {};
        return result;
    }
}

GpuPaintStoreCommitResult GpuPaintCommitCoordinator::commit(const GpuPaintStoreCommitRequest& request)
{
    GpuPaintStoreCommitResult result;
    const bool implicit_root_projection =
        request.baseline.implicit_root_projection;
    if (request.mesh_idx < 0 || request.stroke_seq == 0u ||
        request.baseline.volume_id != request.resulting.volume_id ||
        request.baseline.facet_count != request.resulting.facet_count ||
        implicit_root_projection !=
            request.resulting.implicit_root_projection) {
        result.error = GpuPaintStoreCommitError::InvalidInput;
        return result;
    }
    if (request.baseline.revision != request.resulting.revision) {
        result.error = GpuPaintStoreCommitError::RevisionMismatch;
        return result;
    }
    if ((!implicit_root_projection &&
         (request.baseline.keys != request.resulting.keys ||
          request.baseline.states.size() != request.resulting.states.size())) ||
        (implicit_root_projection &&
         (!implicit_root_seed_is_valid(request.baseline) ||
          !request.resulting.keys.empty() ||
          !request.resulting.states.empty()))) {
        result.error = GpuPaintStoreCommitError::DomainLayoutMismatch;
        return result;
    }

    if (implicit_root_projection)
        return commit_implicit_root(request);

    auto entry_position = m_meshes.find(request.mesh_idx);
    const bool create_entry = entry_position == m_meshes.end();
    bool replace_domain = false;
    bool replace_projection_mode = false;
    GpuPaintRootOverlayVersionPtr expected_root_overlay;
    SurfacePaintStore base_store;
    SurfacePaintStoreSnapshotPublisher::SnapshotPtr expected_published;
    if (create_entry) {
        result.store_result = build_store(request.baseline, SurfacePaintStoreBudget::unlimited(), base_store);
        if (result.store_result != SurfacePaintStoreResult::Applied) {
            result.error = GpuPaintStoreCommitError::BaselineBuildFailed;
            return result;
        }
    } else if (entry_position->second.implicit_root_projection ||
               entry_position->second.store == nullptr ||
               entry_position->second.publisher == nullptr) {
        // A rollout downgrade starts a fresh legacy projection epoch. Never
        // dereference the intentionally absent legacy Store/Publisher owned by
        // an implicit-root entry.
        result.store_result = build_store(
            request.baseline, SurfacePaintStoreBudget::unlimited(),
            base_store);
        if (result.store_result != SurfacePaintStoreResult::Applied) {
            result.error = GpuPaintStoreCommitError::BaselineBuildFailed;
            return result;
        }
        replace_domain = true;
        replace_projection_mode = true;
        expected_root_overlay = entry_position->second.root_overlay;
    } else {
        const SurfacePaintStoreRevision& live = entry_position->second.store->revision();
        const bool revision_changed = live != request.baseline.revision;
        if (revision_changed &&
            live.mesh_revision == request.baseline.revision.mesh_revision &&
            live.domain_revision == request.baseline.revision.domain_revision) {
            result.error = GpuPaintStoreCommitError::RevisionMismatch;
            result.store_result = SurfacePaintStoreResult::RevisionMismatch;
            return result;
        }

        const bool projection_layout_changed =
            entry_position->second.implicit_root_projection !=
                implicit_root_projection;
        if (revision_changed || projection_layout_changed) {
            // A topology/domain rebuild or a rollout transition between the
            // legacy complete partition and the implicit-root projection
            // starts a new projection-history epoch. The caller supplied the
            // complete/sparse seed requested by requires_baseline_seed().
            result.store_result = build_store(
                request.baseline, entry_position->second.store->budget(),
                base_store);
            if (result.store_result != SurfacePaintStoreResult::Applied) {
                result.error = GpuPaintStoreCommitError::BaselineBuildFailed;
                return result;
            }
            expected_published = entry_position->second.publisher->load();
            replace_domain = true;
        } else {
            base_store = entry_position->second.store->clone();
            expected_published = entry_position->second.publisher->load();
        }
    }

    const uint64_t before_hash = base_store.logical_hash();

    uint64_t expected_logical_hash = 0u;
    SurfacePaintStore expected_store;
    result.store_result = build_store(
        request.resulting, base_store.budget(), expected_store);
    if (result.store_result != SurfacePaintStoreResult::Applied) {
        result.error = GpuPaintStoreCommitError::ExpectedStateBuildFailed;
        return result;
    }
    expected_logical_hash = expected_store.logical_hash();

    SurfacePaintStore candidate = base_store.clone();
    uint64_t candidate_hash = 0u;
    result.store_result = candidate.apply_journal(
        request.baseline.revision, request.baseline.volume_id, request.stroke_seq,
        request.journal, expected_logical_hash, candidate_hash,
        request.force_revision_advance_on_no_change);
    if (result.store_result != SurfacePaintStoreResult::Applied &&
        result.store_result != SurfacePaintStoreResult::NoChange) {
        result.error = GpuPaintStoreCommitError::StoreApplyFailed;
        return result;
    }

    result.logical_hash = candidate_hash;
    result.published_revision = candidate.revision();
    const bool transaction_changed = result.store_result == SurfacePaintStoreResult::Applied;
    auto desired = std::make_shared<const SurfacePaintStoreSnapshot>(candidate.snapshot());

    // Everything that may allocate is prepared before the immutable snapshot
    // CAS. After that one-way boundary, publication consists only of scalar
    // assignment and noexcept swaps, so Store/domain/history can never diverge
    // because a vector allocation failed.
    std::shared_ptr<const HistoryTransaction> transaction;
    if (transaction_changed) {
        HistoryTransaction prepared_transaction;
        prepared_transaction.stroke_seq = request.stroke_seq;
        prepared_transaction.volume_id = request.baseline.volume_id;
        prepared_transaction.mesh_revision = request.baseline.revision.mesh_revision;
        prepared_transaction.domain_revision = request.baseline.revision.domain_revision;
        prepared_transaction.before_hash = before_hash;
        prepared_transaction.after_hash = result.logical_hash;
        prepared_transaction.deltas = request.journal;
        prepared_transaction.force_revision_advance =
            request.force_revision_advance_on_no_change;
        transaction = std::make_shared<const HistoryTransaction>(
            std::move(prepared_transaction));
    }
    if (create_entry) {
        MeshEntry entry;
        entry.store =
            std::make_unique<SurfacePaintStore>(std::move(candidate));
        entry.publisher = std::make_unique<SurfacePaintStoreSnapshotPublisher>(desired);
        entry.facet_count = request.baseline.facet_count;
        entry.implicit_root_projection = implicit_root_projection;
        if (!implicit_root_projection)
            entry.domain_keys = request.baseline.keys;
        if (transaction_changed)
            append_bounded_undo_unit(
                entry.undo_stack, std::move(transaction), m_history_horizon);
        m_meshes.emplace(request.mesh_idx, std::move(entry));
    } else {
        std::vector<SurfacePaintCellKey> prepared_domain_keys;
        if (!implicit_root_projection)
            prepared_domain_keys = request.baseline.keys;
        std::vector<std::shared_ptr<const HistoryTransaction>> prepared_undo;
        std::vector<std::shared_ptr<const HistoryTransaction>> prepared_redo;
        if (!replace_domain) {
            prepared_undo = entry_position->second.undo_stack;
            prepared_redo = entry_position->second.redo_stack;
        }
        if (transaction_changed) {
            append_bounded_undo_unit(
                prepared_undo, std::move(transaction), m_history_horizon);
            prepared_redo.clear();
        }
        auto prepared_store =
            std::make_unique<SurfacePaintStore>(std::move(candidate));
        std::unique_ptr<SurfacePaintStoreSnapshotPublisher>
            prepared_publisher;
        if (replace_projection_mode)
            prepared_publisher =
                std::make_unique<SurfacePaintStoreSnapshotPublisher>(desired);

        const bool publication_conflict = replace_projection_mode ?
            (entry_position->second.root_overlay != expected_root_overlay) :
            ((!replace_domain &&
              (expected_published == nullptr ||
               expected_published->revision != request.baseline.revision)) ||
             entry_position->second.publisher == nullptr ||
             !entry_position->second.publisher->compare_exchange(
                 expected_published, desired));
        if (publication_conflict) {
            result.error = GpuPaintStoreCommitError::PublishConflict;
            result.logical_hash = 0u;
            result.published_revision = {};
            return result;
        }

        static_assert(std::is_nothrow_swappable_v<
                      std::vector<SurfacePaintCellKey>>);
        static_assert(std::is_nothrow_swappable_v<
                      std::vector<std::shared_ptr<const HistoryTransaction>>>);
        using std::swap;
        swap(entry_position->second.store, prepared_store);
        if (replace_projection_mode)
            swap(entry_position->second.publisher, prepared_publisher);
        entry_position->second.root_overlay.reset();
        entry_position->second.facet_count = request.baseline.facet_count;
        entry_position->second.implicit_root_projection =
            implicit_root_projection;
        swap(entry_position->second.domain_keys, prepared_domain_keys);
        swap(entry_position->second.undo_stack, prepared_undo);
        swap(entry_position->second.redo_stack, prepared_redo);
    }

    result.published = true;
    result.no_change = result.store_result == SurfacePaintStoreResult::NoChange;
    return result;
}

GpuPaintStoreHistoryResult
GpuPaintCommitCoordinator::apply_implicit_root_history(
    int mesh_idx, bool reverse)
{
    GpuPaintStoreHistoryResult result;
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end()) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }

    MeshEntry& entry = position->second;
    auto& source = reverse ? entry.undo_stack : entry.redo_stack;
    auto& destination = reverse ? entry.redo_stack : entry.undo_stack;
    if (!entry.implicit_root_projection || entry.root_overlay == nullptr) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }
    if (source.empty() || source.back() == nullptr) {
        result.error = GpuPaintStoreHistoryError::NoTransaction;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    const std::shared_ptr<const HistoryTransaction> transaction =
        source.back();
    const GpuPaintRootOverlayVersionPtr live = entry.root_overlay;
    const SurfacePaintStoreRevision live_revision = live->revision();
    if (live_revision.mesh_revision != transaction->mesh_revision ||
        live_revision.domain_revision != transaction->domain_revision ||
        live->volume_id() != transaction->volume_id ||
        transaction->before_root_overlay == nullptr ||
        transaction->after_root_overlay == nullptr) {
        result.error = GpuPaintStoreHistoryError::RevisionMismatch;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    const GpuPaintRootOverlayContentPtr& expected_content = reverse ?
        transaction->after_root_overlay :
        transaction->before_root_overlay;
    const uint64_t expected_live_hash = reverse ?
        transaction->after_hash : transaction->before_hash;
    if (live->logical_hash() != expected_live_hash ||
        !gpu_paint_root_overlay_content_equal(
            live->content(), expected_content)) {
        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        result.logical_hash = live->logical_hash();
        result.published_revision = live_revision;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    try {
        auto prepared_source = source;
        auto prepared_destination = destination;
        prepared_source.pop_back();
        if (reverse)
            prepared_destination.emplace_back(transaction);
        else
            append_bounded_undo_unit(
                prepared_destination, transaction, m_history_horizon);

        SurfacePaintStoreRevision next_revision = live_revision;
        if (next_revision.commit_revision ==
            std::numeric_limits<uint64_t>::max()) {
            result.error = GpuPaintStoreHistoryError::RevisionMismatch;
            return result;
        }
        ++next_revision.commit_revision;
        const GpuPaintRootOverlayContentPtr& target_content = reverse ?
            transaction->before_root_overlay :
            transaction->after_root_overlay;
        const uint64_t target_hash = reverse ? transaction->before_hash :
                                               transaction->after_hash;
        GpuPaintRootOverlayVersionPtr desired;
        const GpuPaintRootOverlayStatus status =
            gpu_paint_rebind_root_overlay_revision_with_hash(
                live, target_content, target_hash, next_revision, desired);
        result.store_result = root_overlay_store_result(status);
        if (status != GpuPaintRootOverlayStatus::Prepared ||
            desired == nullptr) {
            result.error = status ==
                    GpuPaintRootOverlayStatus::RevisionMismatch ?
                GpuPaintStoreHistoryError::RevisionMismatch :
                GpuPaintStoreHistoryError::StoreApplyFailed;
            return result;
        }

        if (entry.root_overlay != live) {
            result.error = GpuPaintStoreHistoryError::PublishConflict;
            return result;
        }
        entry.root_overlay = desired;
        using std::swap;
        swap(source, prepared_source);
        swap(destination, prepared_destination);
        result.applied = true;
        result.stroke_seq = transaction->stroke_seq;
        result.logical_hash = desired->logical_hash();
        result.published_revision = desired->revision();
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    } catch (const std::bad_alloc&) {
        result.store_result = SurfacePaintStoreResult::BudgetExceeded;
        result.error = GpuPaintStoreHistoryError::StoreApplyFailed;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }
}

GpuPaintStoreHistoryResult GpuPaintCommitCoordinator::apply_history(int mesh_idx, bool reverse)
{
    GpuPaintStoreHistoryResult result;
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end()) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }

    MeshEntry& entry = position->second;
    if (entry.implicit_root_projection)
        return apply_implicit_root_history(mesh_idx, reverse);

    auto& source = reverse ? entry.undo_stack : entry.redo_stack;
    auto& destination = reverse ? entry.redo_stack : entry.undo_stack;
    if (source.empty()) {
        result.error = GpuPaintStoreHistoryError::NoTransaction;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    const std::shared_ptr<const HistoryTransaction> transaction = source.back();
    if (transaction == nullptr) {
        result.error = GpuPaintStoreHistoryError::NoTransaction;
        return result;
    }
    const SurfacePaintStoreRevision live_revision = entry.store->revision();
    if (live_revision.mesh_revision != transaction->mesh_revision ||
        live_revision.domain_revision != transaction->domain_revision) {
        result.error = GpuPaintStoreHistoryError::RevisionMismatch;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    std::vector<SurfacePaintJournalDelta> deltas = transaction->deltas;
    if (reverse) {
        for (SurfacePaintJournalDelta& delta : deltas)
            std::swap(delta.old_state, delta.new_state);
    }

    SurfacePaintStore candidate = entry.store->clone();
    uint64_t logical_hash = 0u;
    const uint64_t expected_hash = reverse ? transaction->before_hash : transaction->after_hash;
    result.store_result = candidate.apply_journal(
        live_revision, transaction->volume_id, transaction->stroke_seq, deltas,
        expected_hash, logical_hash,
        transaction->force_revision_advance);
    if (result.store_result != SurfacePaintStoreResult::Applied) {
        result.error = GpuPaintStoreHistoryError::StoreApplyFailed;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    auto expected = entry.publisher->load();
    if (expected == nullptr || expected->revision != live_revision) {
        result.error = GpuPaintStoreHistoryError::PublishConflict;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    // Clone both history stacks before snapshot CAS. The post-CAS section must
    // not allocate: it swaps the fully prepared Store/stacks into place as one
    // serialized publication boundary.
    auto prepared_source = source;
    auto prepared_destination = destination;
    prepared_source.pop_back();
    // Redo moves one unit back to the undo stack. Apply the shared horizon to
    // that private destination before CAS; Undo's redo destination is kept
    // intact, preserving the existing reversible-suffix semantics.
    if (reverse)
        prepared_destination.emplace_back(transaction);
    else
        append_bounded_undo_unit(
            prepared_destination, transaction, m_history_horizon);
    auto desired = std::make_shared<const SurfacePaintStoreSnapshot>(candidate.snapshot());
    auto prepared_store =
        std::make_unique<SurfacePaintStore>(std::move(candidate));
    if (!entry.publisher->compare_exchange(expected, desired)) {
        result.error = GpuPaintStoreHistoryError::PublishConflict;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    static_assert(std::is_nothrow_swappable_v<
                  std::vector<std::shared_ptr<const HistoryTransaction>>>);
    using std::swap;
    swap(entry.store, prepared_store);
    swap(source, prepared_source);
    swap(destination, prepared_destination);
    result.applied = true;
    result.stroke_seq = transaction->stroke_seq;
    result.logical_hash = logical_hash;
    result.published_revision = entry.store->revision();
    result.undo_depth = entry.undo_stack.size();
    result.redo_depth = entry.redo_stack.size();
    return result;
}

GpuPaintStoreHistoryResult GpuPaintCommitCoordinator::undo(int mesh_idx)
{
    return apply_history(mesh_idx, true);
}

GpuPaintStoreHistoryResult GpuPaintCommitCoordinator::redo(int mesh_idx)
{
    return apply_history(mesh_idx, false);
}

GpuPaintStoreHistoryResult GpuPaintCommitCoordinator::reconcile(
    int mesh_idx, const GpuPaintStoreDomainState& target)
{
    GpuPaintStoreHistoryResult result;
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end()) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }

    MeshEntry& entry = position->second;
    if (entry.implicit_root_projection) {
        if (entry.root_overlay == nullptr) {
            result.error = GpuPaintStoreHistoryError::UnknownMesh;
            return result;
        }
        const GpuPaintRootOverlayVersionPtr live = entry.root_overlay;
        const SurfacePaintStoreRevision live_revision = live->revision();
        if (target.revision.mesh_revision != live_revision.mesh_revision ||
            target.revision.domain_revision !=
                live_revision.domain_revision) {
            result.error = GpuPaintStoreHistoryError::RevisionMismatch;
            return result;
        }
        if (target.volume_id != live->volume_id() ||
            !domain_layout_matches(true, entry.facet_count,
                                   entry.domain_keys, target)) {
            result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
            return result;
        }

        GpuPaintRootOverlayCandidate target_candidate;
        const GpuPaintRootOverlayStatus target_status =
            gpu_paint_prepare_root_overlay_seed(
                live_revision, target.volume_id, target.facet_count,
                target.keys, target.states, target_candidate);
        result.store_result = root_overlay_store_result(target_status);
        if (target_status != GpuPaintRootOverlayStatus::Prepared ||
            !target_candidate.ready() ||
            target_candidate.prepared_version() == nullptr) {
            result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
            return result;
        }
        const GpuPaintRootOverlayVersionPtr normalized_target =
            target_candidate.prepared_version();
        if (normalized_target->logical_hash() == live->logical_hash() &&
            gpu_paint_root_overlay_content_equal(
                normalized_target->content(), live->content())) {
            result.already_current = true;
            result.logical_hash = live->logical_hash();
            result.published_revision = live_revision;
            result.undo_depth = entry.undo_stack.size();
            result.redo_depth = entry.redo_stack.size();
            return result;
        }
        if (!entry.undo_stack.empty() &&
            entry.undo_stack.back() != nullptr &&
            entry.undo_stack.back()->before_hash ==
                normalized_target->logical_hash() &&
            gpu_paint_root_overlay_content_equal(
                entry.undo_stack.back()->before_root_overlay,
                normalized_target->content()))
            return apply_implicit_root_history(mesh_idx, true);
        if (!entry.redo_stack.empty() &&
            entry.redo_stack.back() != nullptr &&
            entry.redo_stack.back()->after_hash ==
                normalized_target->logical_hash() &&
            gpu_paint_root_overlay_content_equal(
                entry.redo_stack.back()->after_root_overlay,
                normalized_target->content()))
            return apply_implicit_root_history(mesh_idx, false);

        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        result.logical_hash = live->logical_hash();
        result.published_revision = live_revision;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    const SurfacePaintStoreRevision live_revision = entry.store->revision();
    if (target.revision.mesh_revision != live_revision.mesh_revision ||
        target.revision.domain_revision != live_revision.domain_revision) {
        result.error = GpuPaintStoreHistoryError::RevisionMismatch;
        return result;
    }
    if (!domain_layout_matches(entry.implicit_root_projection,
                               entry.facet_count, entry.domain_keys,
                               target)) {
        result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
        return result;
    }

    GpuPaintStoreDomainState normalized_target = target;
    normalized_target.revision = live_revision;
    SurfacePaintStore target_store;
    result.store_result = build_store(normalized_target, entry.store->budget(), target_store);
    if (result.store_result != SurfacePaintStoreResult::Applied) {
        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        return result;
    }

    const uint64_t target_hash = target_store.logical_hash();
    const uint64_t live_hash = entry.store->logical_hash();
    if (target_hash == live_hash) {
        result.already_current = true;
        result.logical_hash = live_hash;
        result.published_revision = live_revision;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }
    if (!entry.undo_stack.empty() && entry.undo_stack.back() != nullptr &&
        entry.undo_stack.back()->before_hash == target_hash)
        return apply_history(mesh_idx, true);
    if (!entry.redo_stack.empty() && entry.redo_stack.back() != nullptr &&
        entry.redo_stack.back()->after_hash == target_hash)
        return apply_history(mesh_idx, false);

    result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
    result.logical_hash = live_hash;
    result.published_revision = live_revision;
    result.undo_depth = entry.undo_stack.size();
    result.redo_depth = entry.redo_stack.size();
    return result;
}

GpuPaintStoreHistoryResult GpuPaintCommitCoordinator::reconcile_direction(
    int mesh_idx, const GpuPaintStoreDomainState& target, int direction)
{
    GpuPaintStoreHistoryResult result;
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end()) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }
    MeshEntry& entry = position->second;
    if (entry.implicit_root_projection) {
        if (entry.root_overlay == nullptr) {
            result.error = GpuPaintStoreHistoryError::UnknownMesh;
            return result;
        }
        const GpuPaintRootOverlayVersionPtr live = entry.root_overlay;
        const SurfacePaintStoreRevision live_revision = live->revision();
        if (direction < -1 || direction > 1 ||
            target.revision.mesh_revision != live_revision.mesh_revision ||
            target.revision.domain_revision !=
                live_revision.domain_revision) {
            result.error = GpuPaintStoreHistoryError::RevisionMismatch;
            return result;
        }
        if (target.volume_id != live->volume_id() ||
            !domain_layout_matches(true, entry.facet_count,
                                   entry.domain_keys, target)) {
            result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
            return result;
        }

        GpuPaintRootOverlayCandidate target_candidate;
        const GpuPaintRootOverlayStatus target_status =
            gpu_paint_prepare_root_overlay_seed(
                live_revision, target.volume_id, target.facet_count,
                target.keys, target.states, target_candidate);
        result.store_result = root_overlay_store_result(target_status);
        if (target_status != GpuPaintRootOverlayStatus::Prepared ||
            !target_candidate.ready() ||
            target_candidate.prepared_version() == nullptr) {
            result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
            return result;
        }
        const GpuPaintRootOverlayVersionPtr normalized_target =
            target_candidate.prepared_version();
        if (direction == 0) {
            if (normalized_target->logical_hash() != live->logical_hash() ||
                !gpu_paint_root_overlay_content_equal(
                    normalized_target->content(), live->content())) {
                result.error =
                    GpuPaintStoreHistoryError::TargetStateMismatch;
                return result;
            }
            result.already_current = true;
            result.logical_hash = live->logical_hash();
            result.published_revision = live_revision;
            result.undo_depth = entry.undo_stack.size();
            result.redo_depth = entry.redo_stack.size();
            return result;
        }

        const bool reverse = direction < 0;
        const auto& source = reverse ? entry.undo_stack : entry.redo_stack;
        if (source.empty() || source.back() == nullptr) {
            result.error = GpuPaintStoreHistoryError::NoTransaction;
            result.undo_depth = entry.undo_stack.size();
            result.redo_depth = entry.redo_stack.size();
            return result;
        }
        const GpuPaintRootOverlayContentPtr& directional_content = reverse ?
            source.back()->before_root_overlay :
            source.back()->after_root_overlay;
        const uint64_t directional_hash = reverse ?
            source.back()->before_hash : source.back()->after_hash;
        if (directional_hash != normalized_target->logical_hash() ||
            !gpu_paint_root_overlay_content_equal(
                directional_content, normalized_target->content())) {
            result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
            return result;
        }
        return apply_implicit_root_history(mesh_idx, reverse);
    }

    const SurfacePaintStoreRevision live_revision = entry.store->revision();
    if ((direction < -1 || direction > 1) ||
        target.revision.mesh_revision != live_revision.mesh_revision ||
        target.revision.domain_revision != live_revision.domain_revision) {
        result.error = GpuPaintStoreHistoryError::RevisionMismatch;
        return result;
    }
    if (!domain_layout_matches(entry.implicit_root_projection,
                               entry.facet_count, entry.domain_keys,
                               target)) {
        result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
        return result;
    }

    GpuPaintStoreDomainState normalized_target = target;
    normalized_target.revision = live_revision;
    SurfacePaintStore target_store;
    result.store_result = build_store(
        normalized_target, entry.store->budget(), target_store);
    if (result.store_result != SurfacePaintStoreResult::Applied) {
        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        return result;
    }
    const uint64_t target_hash = target_store.logical_hash();
    if (direction == 0) {
        if (target_hash != entry.store->logical_hash()) {
            result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
            return result;
        }
        result.already_current = true;
        result.logical_hash = target_hash;
        result.published_revision = live_revision;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    const bool reverse = direction < 0;
    const auto& source =
        reverse ? entry.undo_stack : entry.redo_stack;
    if (source.empty()) {
        result.error = GpuPaintStoreHistoryError::NoTransaction;
        return result;
    }
    if (source.back() == nullptr) {
        result.error = GpuPaintStoreHistoryError::NoTransaction;
        return result;
    }
    const uint64_t directional_hash = reverse ? source.back()->before_hash :
                                                source.back()->after_hash;
    if (directional_hash != target_hash) {
        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        return result;
    }
    return apply_history(mesh_idx, reverse);
}

GpuPaintStoreHistoryResult
GpuPaintCommitCoordinator::rebase_authority_projection(
    int mesh_idx,
    const GpuPaintStoreDomainState& target,
    const SurfacePaintRevision& canonical_revision,
    int navigation_direction)
{
    GpuPaintStoreHistoryResult result;
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end()) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }

    MeshEntry& entry = position->second;
    if ((entry.implicit_root_projection && entry.root_overlay == nullptr) ||
        (!entry.implicit_root_projection && entry.store == nullptr)) {
        result.error = GpuPaintStoreHistoryError::UnknownMesh;
        return result;
    }
    const SurfacePaintStoreRevision live_revision =
        entry.implicit_root_projection ? entry.root_overlay->revision() :
                                         entry.store->revision();
    const SurfacePaintStoreRevision canonical_store_revision {
        canonical_revision.mesh_revision,
        canonical_revision.domain_revision,
        canonical_revision.commit_revision};
    const bool navigation_applied = navigation_direction != 0;
    const bool revision_advanced_once =
        live_revision.commit_revision != std::numeric_limits<uint64_t>::max() &&
        canonical_store_revision.commit_revision ==
            live_revision.commit_revision + 1u;
    if (navigation_direction < -1 || navigation_direction > 1 ||
        target.revision.mesh_revision != live_revision.mesh_revision ||
        target.revision.domain_revision != live_revision.domain_revision ||
        canonical_store_revision.mesh_revision != live_revision.mesh_revision ||
        canonical_store_revision.domain_revision != live_revision.domain_revision ||
        (navigation_applied ? !revision_advanced_once :
                              canonical_store_revision != live_revision)) {
        result.error = GpuPaintStoreHistoryError::RevisionMismatch;
        return result;
    }
    if (!domain_layout_matches(entry.implicit_root_projection,
                               entry.facet_count, entry.domain_keys,
                               target)) {
        result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
        return result;
    }

    if (entry.implicit_root_projection) {
        const GpuPaintRootOverlayVersionPtr live = entry.root_overlay;
        if (target.volume_id != live->volume_id()) {
            result.error = GpuPaintStoreHistoryError::DomainLayoutMismatch;
            return result;
        }

        GpuPaintRootOverlayCandidate target_candidate;
        const GpuPaintRootOverlayStatus target_status =
            gpu_paint_prepare_root_overlay_seed(
                canonical_store_revision, target.volume_id,
                target.facet_count, target.keys, target.states,
                target_candidate);
        result.store_result = root_overlay_store_result(target_status);
        if (target_status != GpuPaintRootOverlayStatus::Prepared ||
            !target_candidate.ready() ||
            target_candidate.prepared_version() == nullptr) {
            result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
            return result;
        }
        const GpuPaintRootOverlayVersionPtr desired =
            target_candidate.prepared_version();
        const bool exact_projection_already_current =
            !navigation_applied &&
            desired->logical_hash() == live->logical_hash() &&
            gpu_paint_root_overlay_content_equal(
                desired->content(), live->content());
        if (exact_projection_already_current) {
            result.already_current = true;
            result.logical_hash = live->logical_hash();
            result.published_revision = live_revision;
            result.undo_depth = entry.undo_stack.size();
            result.redo_depth = entry.redo_stack.size();
            return result;
        }

        // Canonical hierarchy history owns the durable reversible state. A
        // rebase replaces this lossy root projection and retires only its
        // projection-local suffix; publication itself is one VersionPtr swap.
        std::vector<std::shared_ptr<const HistoryTransaction>>
            prepared_undo;
        std::vector<std::shared_ptr<const HistoryTransaction>>
            prepared_redo;
        if (entry.root_overlay != live) {
            result.error = GpuPaintStoreHistoryError::PublishConflict;
            return result;
        }
        entry.root_overlay = desired;
        entry.store.reset();
        entry.publisher.reset();
        entry.domain_keys.clear();
        using std::swap;
        swap(entry.undo_stack, prepared_undo);
        swap(entry.redo_stack, prepared_redo);

        result.applied = navigation_applied;
        result.already_current = !navigation_applied;
        result.projection_rebased = true;
        result.logical_hash = desired->logical_hash();
        result.published_revision = desired->revision();
        return result;
    }

    // Build the exact loaded compatibility value at the structural Store's
    // canonical revision. This deliberately does not replay the old projection
    // journal: adaptive mixed facets can materialize to a different explicit
    // value even though the structural hierarchy is unchanged.
    GpuPaintStoreDomainState normalized_target = target;
    normalized_target.revision = canonical_store_revision;
    SurfacePaintStore rebased_store;
    result.store_result = build_store(
        normalized_target, entry.store->budget(), rebased_store);
    if (result.store_result != SurfacePaintStoreResult::Applied) {
        result.error = GpuPaintStoreHistoryError::TargetStateMismatch;
        return result;
    }

    const uint64_t target_hash = rebased_store.logical_hash();
    const bool exact_projection_already_current =
        !navigation_applied &&
        (entry.implicit_root_projection ||
         target.keys == entry.domain_keys) &&
        target_hash == entry.store->logical_hash();
    if (exact_projection_already_current) {
        result.already_current = true;
        result.logical_hash = target_hash;
        result.published_revision = live_revision;
        result.undo_depth = entry.undo_stack.size();
        result.redo_depth = entry.redo_stack.size();
        return result;
    }

    // Everything that can allocate is complete before the immutable snapshot
    // CAS. The old projection journals describe the previous lossy encoding and
    // must not survive this boundary; canonical Undo/Redo remains fully retained
    // by SurfacePaintSparseStructuralStore and will rebase this derived view on
    // the next application-history navigation.
    std::vector<SurfacePaintCellKey> prepared_domain_keys;
    if (!entry.implicit_root_projection)
        prepared_domain_keys = target.keys;
    std::vector<std::shared_ptr<const HistoryTransaction>> prepared_undo;
    std::vector<std::shared_ptr<const HistoryTransaction>> prepared_redo;
    auto desired = std::make_shared<const SurfacePaintStoreSnapshot>(
        rebased_store.snapshot());
    auto prepared_store =
        std::make_unique<SurfacePaintStore>(std::move(rebased_store));
    auto expected = entry.publisher->load();
    if (expected == nullptr || expected->revision != live_revision ||
        !entry.publisher->compare_exchange(expected, desired)) {
        result.error = GpuPaintStoreHistoryError::PublishConflict;
        return result;
    }

    static_assert(std::is_nothrow_swappable_v<
                  std::vector<SurfacePaintCellKey>>);
    static_assert(std::is_nothrow_swappable_v<
                  std::vector<std::shared_ptr<const HistoryTransaction>>>);
    using std::swap;
    swap(entry.store, prepared_store);
    swap(entry.domain_keys, prepared_domain_keys);
    swap(entry.undo_stack, prepared_undo);
    swap(entry.redo_stack, prepared_redo);

    result.applied = navigation_applied;
    result.already_current = !navigation_applied;
    result.projection_rebased = true;
    result.logical_hash = target_hash;
    result.published_revision = canonical_store_revision;
    return result;
}

std::shared_ptr<const SurfacePaintStoreSnapshot> GpuPaintCommitCoordinator::committed_snapshot(int mesh_idx) const
{
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end())
        return nullptr;
    const MeshEntry& entry = position->second;
    if (!entry.implicit_root_projection)
        return entry.publisher != nullptr ? entry.publisher->load() : nullptr;
    if (entry.root_overlay == nullptr)
        return nullptr;

    SurfacePaintStoreSnapshot snapshot;
    if (gpu_paint_root_overlay_export_snapshot(
            entry.root_overlay, snapshot) !=
        GpuPaintRootOverlayStatus::Exported)
        return nullptr;
    try {
        return std::make_shared<const SurfacePaintStoreSnapshot>(
            std::move(snapshot));
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

bool GpuPaintCommitCoordinator::committed_revision(
    int mesh_idx, SurfacePaintStoreRevision& out_revision) const
{
    const auto position = m_meshes.find(mesh_idx);
    if (position == m_meshes.end())
        return false;
    const MeshEntry& entry = position->second;
    if (entry.implicit_root_projection) {
        if (entry.root_overlay == nullptr)
            return false;
        out_revision = entry.root_overlay->revision();
        return true;
    }
    if (entry.store == nullptr)
        return false;
    out_revision = entry.store->revision();
    return true;
}

} // namespace Slic3r::GUI
