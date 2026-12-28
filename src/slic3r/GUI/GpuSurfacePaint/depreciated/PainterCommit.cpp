// P4-W2 host integration for atomic CPU SurfacePaintStore publication.
// Interaction, GL readback, and fallback stay in GLGizmoPainterBase; the
// coordinator itself remains CPU-only and owns no selector or Model state.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Authority/PersistentHierarchyJournal.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/HierarchyRollout.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <memory>
#include <type_traits>

namespace Slic3r::GUI {
namespace {
enum class ProjectionError { None, MirrorLayoutMismatch, InvalidFacet, DomainLayoutMismatch, InvalidCellState };
struct ProjectionResult {
    bool no_change = false;
    ProjectionError error = ProjectionError::None;
    int first_failed_facet = -1;
};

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

struct CommitTotalTimer {
    const char* phase;
    std::chrono::steady_clock::time_point start =
        std::chrono::steady_clock::now();
    ~CommitTotalTimer() { log_elapsed_us(phase, start); }
};

struct ScopedStageTimer {
    const char* phase;
    std::chrono::steady_clock::time_point start =
        std::chrono::steady_clock::now();
    ~ScopedStageTimer() { log_elapsed_us(phase, start); }
};

bool make_implicit_root_store_domain_state(
    const GpuPaintStrokeSession& session,
    size_t source_facet_count,
    const CpuFacetStateMirror::MeshState& mirror,
    bool include_sparse_seed,
    GpuPaintStoreDomainState& out_state)
{
    if (source_facet_count == 0u ||
        source_facet_count > static_cast<size_t>(
                                 std::numeric_limits<int>::max()) ||
        mirror.domain_cell_states.size() != source_facet_count)
        return false;

    GpuPaintStoreDomainState state;
    state.revision = {session.mesh_revision, session.domain_revision,
                      session.base_commit_revision};
    state.volume_id = 0u;
    state.facet_count = static_cast<uint32_t>(source_facet_count);
    state.implicit_root_projection = true;
    if (include_sparse_seed) {
        for (uint32_t facet_id = 0u; facet_id < state.facet_count;
             ++facet_id) {
            const uint32_t raw = mirror.domain_cell_states[facet_id];
            if (raw > static_cast<uint32_t>(kSurfacePaintMaterialCount))
                return false;
            if (raw == static_cast<uint32_t>(
                           SurfacePaintState::Unpainted))
                continue;
            state.keys.emplace_back(surface_paint_root_cell_key(facet_id));
            state.states.emplace_back(static_cast<SurfacePaintState>(raw));
        }
    }
    out_state = std::move(state);
    return true;
}

// HierarchyAuthority needs only a coarse root projection for its CPU index;
// the exact TriangleSelector value remains the background compatibility
// product. Build the root journal and its in-place mirror patch without
// copying the facet-count-sized mirror or constructing selector imports.
ProjectionResult prepare_sparse_root_projection(
    const GpuPaintStrokeSession& session,
    const GpuPaintMeshResources& render_mesh,
    size_t source_facet_count,
    const CpuFacetStateMirror::MeshState& committed_mirror,
    const SurfacePaintSparseHierarchy& sparse_result,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    std::vector<int>& out_dirty_facets,
    std::vector<uint32_t>& out_states,
    std::vector<SurfacePaintJournalDelta>& out_deltas)
{
    ProjectionResult result;
    out_dirty_facets.clear();
    out_states.clear();
    out_deltas.clear();
    if (source_facet_count == 0u ||
        source_facet_count > static_cast<size_t>(
                                 std::numeric_limits<int>::max()) ||
        render_mesh.source_facet_count != source_facet_count ||
        render_mesh.domain_cell_count != source_facet_count ||
        !gpu_paint_domain_mode_uses_implicit_source_facets(
            render_mesh.domain_mode) ||
        committed_mirror.domain_cell_states.size() !=
            render_mesh.domain_cell_count ||
        committed_mirror.source_facet_states.size() != source_facet_count) {
        result.error = ProjectionError::MirrorLayoutMismatch;
        return result;
    }

    std::vector<uint32_t> facets;
    facets.reserve(touched_roots.size());
    for (const SurfacePaintCellKey& root : touched_roots) {
        if (!surface_paint_cell_key_is_valid(root) || root.level != 0u ||
            root.child_path != 0u || root.facet_id >= source_facet_count) {
            result.error = ProjectionError::InvalidFacet;
            result.first_failed_facet = static_cast<int>(root.facet_id);
            return result;
        }
        facets.emplace_back(root.facet_id);
    }
    std::sort(facets.begin(), facets.end());
    facets.erase(std::unique(facets.begin(), facets.end()), facets.end());

    out_dirty_facets.reserve(facets.size());
    out_states.reserve(facets.size());
    out_deltas.reserve(facets.size());
    const SurfacePaintRationalBarycentric centroid{{1u, 1u, 1u}, 3u};
    for (uint32_t facet_id : facets) {
        SurfacePaintCellKey resolved_key;
        SurfacePaintState after_state = SurfacePaintState::Unpainted;
        if (!sparse_result.query(
                facet_id, centroid, resolved_key, after_state)) {
            result.error = ProjectionError::DomainLayoutMismatch;
            result.first_failed_facet = static_cast<int>(facet_id);
            return result;
        }
        if (after_state == SurfacePaintState::Inherited)
            continue;

        const uint32_t old_raw = committed_mirror.domain_cell_states[facet_id];
        const uint32_t new_raw = static_cast<uint32_t>(after_state);
        if (old_raw > static_cast<uint32_t>(kSurfacePaintMaterialCount) ||
            new_raw > static_cast<uint32_t>(kSurfacePaintMaterialCount)) {
            result.error = ProjectionError::InvalidCellState;
            result.first_failed_facet = static_cast<int>(facet_id);
            return result;
        }
        if (old_raw == new_raw)
            continue;

        out_dirty_facets.emplace_back(
            static_cast<int>(facet_id));
        out_states.emplace_back(new_raw);
        SurfacePaintJournalDelta delta;
        delta.key = surface_paint_root_cell_key(facet_id);
        delta.kind = SurfacePaintJournalDeltaKind::Label;
        delta.old_state = static_cast<SurfacePaintState>(old_raw);
        delta.new_state = after_state;
        delta.stroke_seq = session.stroke_id;
        delta.domain_revision = session.domain_revision;
        out_deltas.emplace_back(std::move(delta));
    }
    result.no_change = out_deltas.empty();
    return result;
}

bool collect_physical_journal_touched_roots(
    const GpuPaintHostJournalRecords& records,
    uint32_t facet_count,
    std::vector<SurfacePaintCellKey>& out_roots)
{
    if (facet_count == 0u)
        return false;
    try {
        // One bit per source facet keeps both memory and deduplication bounded
        // by mesh size rather than stroke length. This compatibility path runs
        // only at LeftUp; the normal private-next path performs the same work
        // on its ordered background worker while dragging continues.
        std::vector<uint64_t> touched_words(
            (static_cast<size_t>(facet_count) + 63u) / 64u, 0u);
        for (const GpuPaintPersistentHierarchyJournalGpuRecord& record :
             records) {
            if (record.facet_id >= facet_count)
                return false;
            touched_words[record.facet_id >> 6u] |=
                UINT64_C(1) << (record.facet_id & 63u);
        }

        std::vector<SurfacePaintCellKey> roots;
        roots.reserve(std::min<size_t>(records.size(), facet_count));
        for (uint32_t facet_id = 0u; facet_id < facet_count; ++facet_id) {
            if ((touched_words[facet_id >> 6u] &
                 (UINT64_C(1) << (facet_id & 63u))) != 0u)
                roots.emplace_back(surface_paint_root_cell_key(facet_id));
        }
        out_roots = std::move(roots);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// Model-part ordering is the stable mesh_idx contract used by phase resources,
// selector arrays, and P4H compatibility ownership. The returned pointer is
// borrowed only for this owner-thread commit call; no Model lifetime escapes.
ModelVolume* model_part_volume_for_mesh_index(ModelObject* object, int mesh_idx)
{
    if (object == nullptr || mesh_idx < 0)
        return nullptr;
    int current_index = -1;
    for (ModelVolume* volume : object->volumes) {
        if (volume == nullptr || !volume->is_model_part())
            continue;
        ++current_index;
        if (current_index == mesh_idx)
            return volume;
    }
    return nullptr;
}

} // namespace

GpuPaintAuthorityCommitResult GLGizmoPainterBase::commit_gpu_paint_store_journal(
    int                                  mesh_idx,
    TriangleSelectorGUI&                 selector,
    CpuFacetStateMirror::MeshState&      mesh_state,
    GpuPaintMeshResources&               render_mesh,
    GpuPaintStrokeMeshResources&         stroke_mesh)
{
    CommitTotalTimer total_timer{"gpu_paint_commit_store_journal_total"};
    using CommitStage = GpuPaintAuthorityCommitStage;
    using CommitReason = GpuPaintAuthorityCommitFailureReason;
    const auto fail = [&](CommitStage stage, CommitReason reason) {
        const bool has_store_receipt =
            m_gpu_paint_stroke_session
                .persistent_hierarchy_working_journal
                .authoritative_store_transaction;
        const bool journal_authority_requested =
            m_gpu_paint_stroke_session
                .persistent_hierarchy_working_requested &&
            gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage());
        const bool replay_forbidden = journal_authority_requested &&
            gpu_paint_persistent_hierarchy_working_journal_transaction_fail_closed(
                stroke_mesh.persistent_hierarchy_working);
        const bool transaction_aborted = journal_authority_requested &&
            gpu_paint_persistent_hierarchy_working_abort_journal_transaction(
                stroke_mesh.persistent_hierarchy_working);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_commit_result"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=prepublish_failed"
                << " commit_stage="
                << gpu_paint_authority_commit_stage_name(stage)
                << " commit_reason="
                << gpu_paint_authority_commit_failure_reason_name(reason)
                << " journal_store_receipt="
                << PaintProfiling::bool_flag(has_store_receipt)
                << " journal_authority_requested="
                << PaintProfiling::bool_flag(journal_authority_requested)
                << " journal_transaction_aborted="
                << PaintProfiling::bool_flag(transaction_aborted)
                << " replay_forbidden="
                << PaintProfiling::bool_flag(replay_forbidden);
        });
        return GpuPaintAuthorityCommitResult::failure(
            stage, reason, replay_forbidden);
    };
    if (m_gpu_paint_stroke_pipeline == nullptr || !m_gpu_paint_stroke_session.active)
        return fail(CommitStage::Preconditions, CommitReason::PipelineUnavailable);

    const bool sparse_domain_rollout =
        m_gpu_paint_stroke_session.resolved_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        m_gpu_paint_stroke_session.resolved_path.commit == CommitBackend::StructuralStore;
    const GpuPaintHierarchyRolloutStage hierarchy_stage =
        gpu_paint_requested_hierarchy_rollout_stage();
    const GpuPaintStrokeSession& session = m_gpu_paint_stroke_session;
    // end_stroke()/cancel below clear the live session before the detached
    // page gate is queued. Retain the immutable operation identity needed by
    // Stage 3 authority qualification and strong Store reconciliation.
    const uint64_t frozen_stroke_id = session.stroke_id;
    const GpuPaintWorkingOperation frozen_working_operation =
        session.working_operation;
    const auto working_journal_failure_reason = [&]() {
        switch (session.persistent_hierarchy_failure_reason) {
        case GpuPaintHierarchyFailureReason::RuntimeCellVisitBudget:
        case GpuPaintHierarchyFailureReason::RuntimeSegmentCellTestBudget:
            return CommitReason::WorkBudget;
        case GpuPaintHierarchyFailureReason::RuntimeFrontierCapacity:
        case GpuPaintHierarchyFailureReason::FrontierLimit:
            return CommitReason::FrontierBudget;
        case GpuPaintHierarchyFailureReason::SegmentLimit:
            return CommitReason::SegmentLimit;
        case GpuPaintHierarchyFailureReason::RootLimit:
            return CommitReason::RootLimit;
        case GpuPaintHierarchyFailureReason::RuntimeJournalCapacity:
            return CommitReason::JournalCapacity;
        case GpuPaintHierarchyFailureReason::RuntimeCowRootCapacity:
        case GpuPaintHierarchyFailureReason::RuntimeCowPageCapacity:
            return CommitReason::CowCapacity;
        case GpuPaintHierarchyFailureReason::RuntimeTimeout:
            return CommitReason::Timeout;
        default:
            return CommitReason::WorkingJournalMissing;
        }
    };
    std::vector<int> projection_dirty_facets;
    ProjectionResult prepare_result;
    std::vector<SurfacePaintJournalDelta> journal;
    std::vector<uint32_t> hierarchy_projection_states;
    GpuPaintStoreCommitRequest store_request;

    // P2-C prepares the structural authority while every existing authority is
    // still untouched. The renderer-qualified GPU Journal-V2 is applied to the
    // current structural Store hierarchy (or the exact seed used for a fresh
    // owner), with no second CPU brush replay or diagnostic candidate.
    GpuPaintSparseHierarchyStoreCandidate hierarchy_store_candidate;
    GpuPaintSparseHierarchyStorePrepareReport hierarchy_store_report;
    SurfacePaintSparseHierarchy hierarchy_gpu_journal_candidate;
    SurfacePaintHierarchySnapshot hierarchy_gpu_journal_snapshot;
    std::shared_ptr<const SurfacePaintSparseHierarchy>
        hierarchy_private_next_result;
    const SurfacePaintSparseHierarchy* hierarchy_result_source = nullptr;
    std::vector<SurfacePaintCellKey> hierarchy_touched_roots;
    std::vector<SurfacePaintCellKey> hierarchy_physical_touched_roots;
    uint64_t hierarchy_gpu_journal_hash = 0u;
    bool hierarchy_private_next_consumed = false;
    bool hierarchy_canonical_rebase_prepared = false;
    SurfacePaintSparseStructuralIdentity hierarchy_private_next_result_identity;
    GpuPaintPersistentHierarchyPrivateNextStoreReport
        hierarchy_private_next_report;
    bool hierarchy_store_publication_ok = true;
    {
        const GpuPaintSparseHierarchyStoreOwner& hierarchy_owner =
            stroke_mesh.sparse_hierarchy_store;
        const SurfacePaintRevision structural_revision =
            hierarchy_owner.store.revision();
        const bool structural_baseline_qualified =
            hierarchy_owner.initialized &&
            hierarchy_owner.facet_count == stroke_mesh.source_facet_count &&
            structural_revision.mesh_revision ==
                m_gpu_paint_stroke_session.mesh_revision &&
            structural_revision.domain_revision ==
                m_gpu_paint_stroke_session.domain_revision &&
            structural_revision.commit_revision ==
                m_gpu_paint_stroke_session.base_commit_revision;
        const bool initial_baseline_qualified =
            !hierarchy_owner.initialized &&
            stroke_mesh.authority_baseline_initialized &&
            stroke_mesh.authority_baseline_mesh_revision ==
                m_gpu_paint_stroke_session.mesh_revision &&
            stroke_mesh.authority_baseline_domain_revision ==
                m_gpu_paint_stroke_session.domain_revision &&
            stroke_mesh.authority_baseline_commit_revision ==
                m_gpu_paint_stroke_session.base_commit_revision;
        const SurfacePaintSparseHierarchy* hierarchy_baseline =
            structural_baseline_qualified ?
                &hierarchy_owner.store.hierarchy() :
                (initial_baseline_qualified ?
                     &stroke_mesh.authority_baseline : nullptr);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_authority_baseline"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=" <<
                    (hierarchy_baseline != nullptr ? "qualified" : "rejected")
                << " source=" <<
                    (structural_baseline_qualified ? "structural_store" :
                     (initial_baseline_qualified ? "exact_shadow_seed" : "none"))
                << " structural_owner_initialized="
                << PaintProfiling::bool_flag(hierarchy_owner.initialized)
                << " base_commit_revision="
                << m_gpu_paint_stroke_session.base_commit_revision
                << " fallback_before_publish_candidate="
                << PaintProfiling::bool_flag(hierarchy_baseline == nullptr);
        });
        if (hierarchy_baseline == nullptr) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_store_prepare"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=blocked_before_publish"
                    << " reason=qualified_authority_baseline_missing"
                    << " structural_baseline_qualified="
                    << PaintProfiling::bool_flag(
                           structural_baseline_qualified)
                    << " initial_baseline_qualified="
                    << PaintProfiling::bool_flag(initial_baseline_qualified)
                    << " fallback_before_publish_policy=journal_transaction_gate";
            });
            return fail(CommitStage::HierarchyCandidate, CommitReason::HierarchyCandidateMissing);
        }

        // Structural Store values published by this path were bulk-built from
        // canonical snapshots, so they can be exported without copying and
        // canonicalizing their multi-million-node map. A fresh shadow seed is
        // still normalized through the defensive snapshot() path once.
        const auto baseline_snapshot_start =
            std::chrono::steady_clock::now();
        SurfacePaintHierarchySnapshot hierarchy_baseline_snapshot;
        SurfacePaintSparseStructuralIdentity hierarchy_baseline_identity;
        const auto& working_receipt =
            m_gpu_paint_stroke_session
                .persistent_hierarchy_working_journal;
        if (working_receipt.private_next_store_ready) {
            hierarchy_private_next_consumed =
                gpu_paint_persistent_hierarchy_working_take_private_next_store(
                    stroke_mesh.persistent_hierarchy_working,
                    working_receipt, hierarchy_baseline_snapshot,
                    hierarchy_baseline_identity,
                    hierarchy_gpu_journal_snapshot,
                    hierarchy_private_next_result_identity,
                    hierarchy_private_next_result,
                    hierarchy_touched_roots,
                    hierarchy_physical_touched_roots,
                    hierarchy_private_next_report,
                    hierarchy_store_candidate, hierarchy_store_report);
            if (!hierarchy_private_next_consumed) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_private_next_store"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id="
                        << m_gpu_paint_stroke_session.stroke_id
                        << " result=receipt_take_rejected"
                        << " fallback_before_publish_policy=fail_closed";
                });
                return fail(CommitStage::HierarchyCandidate,
                            CommitReason::HierarchyCandidateMissing);
            }
            hierarchy_result_source = hierarchy_private_next_result.get();
            hierarchy_gpu_journal_hash =
                hierarchy_private_next_report.transaction_hash;
        } else {
            hierarchy_baseline_snapshot =
                structural_baseline_qualified ?
                    hierarchy_baseline->snapshot_assuming_canonical() :
                    hierarchy_baseline->snapshot();
            if (!surface_paint_sparse_structural_identity(
                    hierarchy_baseline_snapshot,
                    hierarchy_baseline_identity))
                return fail(CommitStage::HierarchyCandidate,
                            CommitReason::HierarchyIdentityInvalid);
        }
        const SurfacePaintSparseStructuralIdentity live_baseline_identity =
            structural_baseline_qualified ? hierarchy_owner.store.identity() :
                surface_paint_sparse_structural_identity(*hierarchy_baseline);
        if (hierarchy_baseline_identity != live_baseline_identity)
            return fail(CommitStage::HierarchyCandidate,
                        CommitReason::HierarchyIdentityInvalid);
        log_elapsed_us("gpu_paint_commit_stage_authority_baseline_snapshot",
                       baseline_snapshot_start);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_baseline_snapshot"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " fast_path="
                << PaintProfiling::bool_flag(structural_baseline_qualified)
                << " explicit_node_count="
                << hierarchy_baseline_identity.explicit_node_count
                << " private_next_store="
                << PaintProfiling::bool_flag(
                       hierarchy_private_next_consumed)
                << " pointer_down_seed_copy=0";
        });

        // No page address is promoted to business identity. The compact GPU
        // journal is canonicalized into logical Journal-V2 and applied to the
        // unchanged authoritative baseline. A missing/stale/partial working
        // dispatch can only cause a pre-publication whole-stroke fallback.
        const auto working_journal_gate_reason =
            gpu_paint_persistent_hierarchy_journal_commit_gate_reason(
                m_gpu_paint_stroke_session);
        const bool working_journal_qualified =
            working_journal_gate_reason ==
            GpuPaintPersistentHierarchyJournalCommitGateReason::Ready;
        const bool source_facet_count_valid =
            stroke_mesh.source_facet_count != 0u &&
            stroke_mesh.source_facet_count <=
                std::numeric_limits<uint32_t>::max();
        if (!working_journal_qualified || !source_facet_count_valid) {
            const auto& working_journal =
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_working_journal;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_journal_gate"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=blocked_before_publish"
                    << " reason="
                    << (working_journal_qualified ?
                            "source_facet_count_invalid" :
                            gpu_paint_persistent_hierarchy_journal_commit_gate_reason_name(
                                working_journal_gate_reason))
                    << " journal_ready="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_journal_ready)
                    << " journal_failed="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_journal_failed)
                    << " session_active="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session.active)
                    << " working_requested="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_working_requested)
                    << " working_failed="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_working_failed)
                    << " capacity_blocked="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_capacity_blocked)
                    << " wire_pending="
                    << PaintProfiling::bool_flag(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_latest_wire_pending)
                    << " hierarchy_state="
                    << gpu_paint_hierarchy_sample_state_name(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_last_state)
                    << " hierarchy_failure_reason="
                    << gpu_paint_hierarchy_failure_reason_name(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_failure_reason)
                    << " capacity_issue_flags="
                    << m_gpu_paint_stroke_session
                           .persistent_hierarchy_capacity_issue_flags
                    << " accepted_serial="
                    << m_gpu_paint_stroke_session
                           .persistent_hierarchy_latest_accepted_sample_serial
                    << " hierarchy_serial="
                    << m_gpu_paint_stroke_session
                           .persistent_hierarchy_update_serial
                    << " ready_serial="
                    << m_gpu_paint_stroke_session
                           .persistent_hierarchy_latest_ready_serial
                    << " journal_abi=" << working_journal.abi_version
                    << " journal_stroke_id=" << working_journal.stroke_id
                    << " journal_mesh_revision="
                    << working_journal.mesh_revision
                    << " journal_domain_revision="
                    << working_journal.domain_revision
                    << " journal_base_commit_revision="
                    << working_journal.base_commit_revision
                    << " journal_update_serial="
                    << working_journal.update_serial
                    << " authoritative_store_transaction="
                    << PaintProfiling::bool_flag(
                           working_journal.authoritative_store_transaction)
                    << " streaming_store_transaction="
                    << PaintProfiling::bool_flag(
                           working_journal.streaming_store_transaction)
                    << " store_transaction_id="
                    << working_journal.store_transaction_id
                    << " store_transaction_generation="
                    << working_journal.store_transaction_generation
                    << " store_block_count="
                    << working_journal.store_block_count
                    << " store_raw_record_count="
                    << working_journal.store_raw_record_count
                    << " source_facet_count="
                    << stroke_mesh.source_facet_count
                    << " fallback_before_publish_policy=journal_transaction_gate";
            });
            return fail(CommitStage::WorkingJournal,
                        working_journal_failure_reason());
        }
        SurfacePaintRevision journal_revision;
        journal_revision.mesh_revision = m_gpu_paint_stroke_session.mesh_revision;
        journal_revision.domain_revision =
            m_gpu_paint_stroke_session.domain_revision;
        journal_revision.commit_revision =
            m_gpu_paint_stroke_session.base_commit_revision;
        journal_revision.stroke_id = m_gpu_paint_stroke_session.stroke_id;
        SurfacePaintHierarchyJournalV2 hierarchy_journal;
        GpuPaintPersistentHierarchyJournalReport journal_report;
        GpuPaintPersistentHierarchyJournalReport apply_report;
        GpuPaintPersistentHierarchyJournalStatus canonical_status =
            GpuPaintPersistentHierarchyJournalStatus::InvalidInput;
        GpuPaintPersistentHierarchyJournalStatus apply_status =
            GpuPaintPersistentHierarchyJournalStatus::InvalidInput;
        // A streamed Store may contain more historical mutations than can fit
        // in one GPU journal even though readback has already coalesced them
        // to a much smaller set of logical keys. The old physical-pool ceiling
        // therefore became an artificial commit rejection for exactly the long
        // strokes Stage 2 is intended to support. Use the already stream-folded,
        // allocation-checked vector size as the raw-input bound; the later
        // hierarchy apply still enforces gpu_paint_sparse_hierarchy_node_budget() on
        // the final reachable authority tree.
        const uint64_t hierarchy_journal_record_budget = std::max<uint64_t>(
            static_cast<uint64_t>(gpu_paint_sparse_hierarchy_node_budget()),
            static_cast<uint64_t>(m_gpu_paint_stroke_session
                                      .persistent_hierarchy_working_journal
                                      .records.size()));

        if (hierarchy_private_next_consumed) {
            const bool changed = hierarchy_baseline_identity !=
                hierarchy_private_next_result_identity;
            canonical_status = changed ?
                GpuPaintPersistentHierarchyJournalStatus::Applied :
                GpuPaintPersistentHierarchyJournalStatus::NoChange;
            apply_status = canonical_status;
            journal_report.status = canonical_status;
            journal_report.update_serial =
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_update_serial;
            journal_report.record_count =
                hierarchy_private_next_report.applied_record_count;
            journal_report.canonical_delta_count =
                hierarchy_private_next_report.applied_delta_count;
            journal_report.journal_identity_hash =
                hierarchy_private_next_report.transaction_hash;
            apply_report.status = apply_status;
            apply_report.canonical_delta_count =
                hierarchy_private_next_report.applied_delta_count;
            apply_report.snapshot_materialization_us =
                hierarchy_private_next_report.snapshot_apply_us;
            apply_report.hierarchy_bulk_build_us =
                hierarchy_private_next_report.hierarchy_bulk_build_us;
            apply_report.materialized_node_count =
                hierarchy_private_next_result_identity.explicit_node_count;
            apply_report.touched_roots = hierarchy_touched_roots;
            apply_report.actual_identity =
                hierarchy_private_next_result_identity;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id="
                    << m_gpu_paint_stroke_session.stroke_id
                    << " result=commit_candidate_consumed"
                    << " applied_block_count="
                    << hierarchy_private_next_report.applied_block_count
                    << " applied_record_count="
                    << hierarchy_private_next_report.applied_record_count
                    << " applied_delta_count="
                    << hierarchy_private_next_report.applied_delta_count
                    << " tail_record_count="
                    << hierarchy_private_next_report.tail_record_count
                    << " worker_wait_us="
                    << hierarchy_private_next_report.worker_wait_us
                    << " snapshot_apply_us="
                    << hierarchy_private_next_report.snapshot_apply_us
                    << " hierarchy_bulk_build_us="
                    << hierarchy_private_next_report.hierarchy_bulk_build_us
                    << " baseline_snapshot_us="
                    << hierarchy_private_next_report.baseline_snapshot_us
                    << " journal_canonicalize_us="
                    << hierarchy_private_next_report.journal_canonicalize_us
                    << " root_partition_apply_count="
                    << hierarchy_private_next_report
                           .root_partition_apply_count
                    << " root_partition_snapshot_input_node_count="
                    << hierarchy_private_next_report
                           .root_partition_snapshot_input_node_count
                    << " root_partition_snapshot_output_node_count="
                    << hierarchy_private_next_report
                           .root_partition_snapshot_output_node_count
                    << " peak_root_partition_count="
                    << hierarchy_private_next_report
                           .peak_root_partition_count
                    << " retired_logical_key_count="
                    << hierarchy_private_next_report
                           .retired_logical_key_count
                    << " retired_root_partition_count="
                    << hierarchy_private_next_report
                           .retired_root_partition_count
                    << " retired_descendant_index_entry_count="
                    << hierarchy_private_next_report
                           .retired_descendant_index_entry_count
                    << " retired_descendant_index_run_count="
                    << hierarchy_private_next_report
                           .retired_descendant_index_run_count
                    << " background_reclaim_enqueued="
                    << PaintProfiling::bool_flag(
                           hierarchy_private_next_report
                               .background_reclaim_enqueued)
                    << " final_snapshot_merge_us="
                    << hierarchy_private_next_report.final_snapshot_merge_us
                    << " final_identity_us="
                    << hierarchy_private_next_report.final_identity_us
                    << " canonical_boundary_noop_count="
                    << hierarchy_private_next_report
                           .canonical_boundary_noop_count
                    << " implicit_ancestor_rebase_count="
                    << hierarchy_private_next_report
                           .implicit_ancestor_rebase_count
                    << " canonical_lineage_rebase_count="
                    << hierarchy_private_next_report
                           .canonical_lineage_rebase_count
                    << " descendant_index_query_count="
                    << hierarchy_private_next_report
                           .descendant_index_query_count
                    << " descendant_index_hit_count="
                    << hierarchy_private_next_report
                           .descendant_index_hit_count
                    << " descendant_index_probe_count="
                    << hierarchy_private_next_report
                           .descendant_index_probe_count
                    << " descendant_index_max_probe_count="
                    << hierarchy_private_next_report
                           .descendant_index_max_probe_count
                    << " descendant_index_compaction_count="
                    << hierarchy_private_next_report
                           .descendant_index_compaction_count
                    << " descendant_index_publish_us="
                    << hierarchy_private_next_report
                           .descendant_index_publish_us
                    << " physical_touched_root_count="
                    << hierarchy_private_next_report
                           .physical_touched_root_count
                    << " final_full_journal_canonicalize=0"
                    << " final_full_journal_apply=0"
                    << " private_next_drain_compression=1"
                    << " full_snapshot_per_checkpoint=0"
                    << " dense_touched_root_scan=0"
                    << " descendant_full_table_scan=0"
                    << " gui_cpu_container_reclaim=0";
            });
        } else {
            if (!collect_physical_journal_touched_roots(
                    m_gpu_paint_stroke_session
                        .persistent_hierarchy_working_journal.records,
                    static_cast<uint32_t>(stroke_mesh.source_facet_count),
                    hierarchy_physical_touched_roots)) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_persistent_hierarchy_canonical_rebase"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id="
                        << m_gpu_paint_stroke_session.stroke_id
                        << " result=physical_touched_receipt_failed"
                        << " fallback_before_publish_policy=journal_transaction_gate";
                });
                return fail(CommitStage::JournalCanonicalization,
                            CommitReason::JournalCanonicalizationFailed);
            }
            const auto canonical_start = std::chrono::steady_clock::now();
            canonical_status =
                gpu_paint_canonicalize_persistent_hierarchy_journal_readback(
                    m_gpu_paint_stroke_session
                        .persistent_hierarchy_working_journal,
                    journal_revision,
                    m_gpu_paint_stroke_session
                        .persistent_hierarchy_update_serial,
                    static_cast<uint32_t>(stroke_mesh.source_facet_count),
                    hierarchy_journal_record_budget, hierarchy_journal,
                    journal_report);
            log_elapsed_us("gpu_paint_commit_stage_journal_canonicalize",
                           canonical_start);
        }
        const bool canonical_ok =
            canonical_status ==
                GpuPaintPersistentHierarchyJournalStatus::Applied ||
            canonical_status ==
                GpuPaintPersistentHierarchyJournalStatus::NoChange;
        if (canonical_ok && !hierarchy_private_next_consumed) {
            const size_t released_record_count =
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_working_journal.records.size();
            GpuPaintHostJournalRecords().swap(
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_working_journal.records);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_raw_readback_release"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " released_record_count=" << released_record_count
                    << " released_bytes="
                    << static_cast<uint64_t>(released_record_count) *
                           sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
            });
        }
        if (!hierarchy_private_next_consumed) {
            const auto apply_start = std::chrono::steady_clock::now();
            apply_status = canonical_ok ?
                gpu_paint_apply_persistent_hierarchy_journal(
                    hierarchy_baseline_snapshot, hierarchy_journal,
                    journal_revision, gpu_paint_sparse_hierarchy_node_budget(),
                    hierarchy_gpu_journal_candidate,
                    hierarchy_gpu_journal_snapshot, apply_report) :
                GpuPaintPersistentHierarchyJournalStatus::InvalidInput;
            log_elapsed_us("gpu_paint_commit_stage_journal_apply", apply_start);
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_journal_apply_breakdown"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " before_validation_us=" << apply_report.before_validation_us
                << " snapshot_materialization_us="
                << apply_report.snapshot_materialization_us
                << " hierarchy_bulk_build_us="
                << apply_report.hierarchy_bulk_build_us
                << " materialized_node_count="
                << apply_report.materialized_node_count
                << " canonical_delta_count="
                << apply_report.canonical_delta_count;
        });
        const bool applied_ok =
            apply_status ==
                GpuPaintPersistentHierarchyJournalStatus::Applied ||
            apply_status ==
                GpuPaintPersistentHierarchyJournalStatus::NoChange;
        if (!applied_ok && apply_report.before_mismatch_valid) {
            // Failure-only lineage evidence. This record identifies the first
            // canonical key at which the journal's exact before-value diverged
            // from the structural Store baseline; successful commits pay no
            // logging or formatting cost for this diagnostic.
            const SurfacePaintCellKey& key =
                apply_report.before_mismatch_key;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_before_mismatch"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id="
                    << m_gpu_paint_stroke_session.stroke_id
                    << " source=final_apply"
                    << " update_serial="
                    << m_gpu_paint_stroke_session
                           .persistent_hierarchy_update_serial
                    << " delta_index="
                    << apply_report.before_mismatch_delta_index
                    << " facet_id=" << key.facet_id
                    << " level=" << key.level
                    << " child_path_lo="
                    << static_cast<uint32_t>(key.child_path & 0xffffffffu)
                    << " child_path_hi="
                    << static_cast<uint32_t>(key.child_path >> 32u)
                    << " actual_kind=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_actual.kind)
                    << " actual_state=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_actual.state)
                    << " actual_child_count=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_actual.child_count)
                    << " expected_kind=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_expected.kind)
                    << " expected_state=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_expected.state)
                    << " expected_child_count=" << static_cast<uint32_t>(
                           apply_report.before_mismatch_expected.child_count)
                    << " baseline_visible_hash="
                    << hierarchy_baseline_identity.visible_hash
                    << " baseline_structure_hash="
                    << hierarchy_baseline_identity.structure_hash
                    << " baseline_explicit_node_count="
                    << hierarchy_baseline_identity.explicit_node_count;
            });
        }
        if (applied_ok) {
            if (!hierarchy_private_next_consumed) {
                hierarchy_result_source = &hierarchy_gpu_journal_candidate;
                hierarchy_touched_roots = apply_report.touched_roots;
            }
        }
        hierarchy_gpu_journal_hash = journal_report.journal_identity_hash;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_journal_gate"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=" <<
                    (canonical_ok && applied_ok ?
                         "gpu_journal_authoritative_ready" :
                         "blocked_before_publish")
                << " authority_source=gpu_journal_v2"
                << " canonical_status=" <<
                    gpu_paint_persistent_hierarchy_journal_status_name(
                        canonical_status)
                << " apply_status="
                << gpu_paint_persistent_hierarchy_journal_status_name(
                       apply_status)
                << " raw_record_count=" << journal_report.record_count
                << " store_raw_record_count="
                << m_gpu_paint_stroke_session
                       .persistent_hierarchy_working_journal
                       .store_raw_record_count
                << " store_transaction_id="
                << m_gpu_paint_stroke_session
                       .persistent_hierarchy_working_journal
                       .store_transaction_id
                << " store_block_count="
                << m_gpu_paint_stroke_session
                       .persistent_hierarchy_working_journal
                       .store_block_count
                << " store_raw_materialization_bytes=0"
                << " canonical_delta_count=" <<
                    journal_report.canonical_delta_count
                << " dense_gpu_fast_path="
                << PaintProfiling::bool_flag(
                       journal_report.dense_gpu_fast_path)
                << " gpu_touched_root_count=" <<
                    apply_report.touched_roots.size()
                << " physical_journal_touched_root_count="
                << hierarchy_physical_touched_roots.size()
                << " journal_identity_hash=" << hierarchy_gpu_journal_hash
                << " visible_hash=" << apply_report.actual_identity.visible_hash
                << " structure_hash=" <<
                    apply_report.actual_identity.structure_hash
                << " fallback_before_publish_candidate=" <<
                    PaintProfiling::bool_flag(
                        !(canonical_ok && applied_ok));
        });
        if (!canonical_ok || !applied_ok)
            return fail(CommitStage::JournalCanonicalization,
                        CommitReason::JournalCanonicalizationFailed);
        const auto snapshot_start = std::chrono::steady_clock::now();
        const SurfacePaintHierarchySnapshot& result_snapshot = hierarchy_gpu_journal_snapshot;
        // Authoritative apply computed this identity from the exact canonical
        // snapshot used to construct hierarchy_gpu_journal_candidate.
        const SurfacePaintSparseStructuralIdentity result_identity =
            apply_report.actual_identity;
        if (result_identity.explicit_node_count != result_snapshot.nodes.size())
            return fail(CommitStage::JournalCanonicalization, CommitReason::HierarchyIdentityInvalid);
        log_elapsed_us("gpu_paint_commit_stage_result_snapshot",
                       snapshot_start);
        // visible_hash is exactly the canonical snapshot logical hash; reuse
        // it instead of a second full O(nodes) hash pass.
        const uint64_t working_logical_hash = result_identity.visible_hash;
        const bool working_qualified =
            gpu_paint_persistent_hierarchy_working_qualify_latest(
                stroke_mesh.persistent_hierarchy_working,
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_update_serial,
                result_identity, hierarchy_gpu_journal_hash);
        if (!working_qualified)
            return fail(CommitStage::JournalQualification, CommitReason::WorkingQualificationFailed);
        m_gpu_paint_stroke_session.journal_delta_count =
            static_cast<uint32_t>(journal_report.canonical_delta_count);
        m_gpu_paint_stroke_session.journal_logical_hash =
            hierarchy_gpu_journal_hash;

        if (m_gpu_paint_stroke_session.base_commit_revision ==
            std::numeric_limits<uint64_t>::max()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_store_prepare"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=blocked_before_publish"
                    << " reason=commit_revision_exhausted"
                    << " fallback_before_publish_policy=journal_transaction_gate";
            });
            return fail(CommitStage::StructuralStorePrepare, CommitReason::CommitRevisionExhausted);
        }
        const uint64_t expected_commit_revision =
            m_gpu_paint_stroke_session.base_commit_revision + 1u;
        // The private worker already built history and packed canonical pages.
        // Revalidate its immutable source against the live Store before using
        // that candidate; the existing dry publication/CAS remains mandatory.
        if (hierarchy_private_next_consumed && hierarchy_store_candidate.ready &&
            (hierarchy_store_candidate.source_revision !=
                 stroke_mesh.sparse_hierarchy_store.store.revision() ||
             hierarchy_store_candidate.source_identity !=
                 stroke_mesh.sparse_hierarchy_store.store.identity() ||
             hierarchy_store_candidate.source_last_stroke_id !=
                 stroke_mesh.sparse_hierarchy_store.last_stroke_id ||
             hierarchy_store_candidate.stroke_id !=
                 m_gpu_paint_stroke_session.stroke_id ||
             hierarchy_store_candidate.transaction.after_identity != result_identity))
            return fail(CommitStage::StructuralStorePrepare,
                        CommitReason::StructuralStorePrepareFailed);
        const auto prepare_start = std::chrono::steady_clock::now();
        const GpuPaintSparseHierarchyStoreBridgeStatus prepare_status =
            hierarchy_private_next_consumed ? hierarchy_store_report.status :
                gpu_paint_prepare_sparse_hierarchy_store_candidate_snapshot(
                    stroke_mesh.sparse_hierarchy_store,
                    *hierarchy_baseline, hierarchy_baseline_snapshot,
                    hierarchy_baseline_identity, result_snapshot,
                    result_identity, working_logical_hash,
                    m_gpu_paint_stroke_session.mesh_revision,
                    m_gpu_paint_stroke_session.domain_revision,
                    m_gpu_paint_stroke_session.base_commit_revision,
                    expected_commit_revision,
                    m_gpu_paint_stroke_session.stroke_id,
                    static_cast<uint32_t>(stroke_mesh.source_facet_count),
                    hierarchy_touched_roots,
                    gpu_paint_sparse_hierarchy_node_budget(),
                    hierarchy_store_candidate, hierarchy_store_report);
        log_elapsed_us("gpu_paint_commit_stage_store_prepare", prepare_start);
        const bool hierarchy_prepared =
            prepare_status ==
                GpuPaintSparseHierarchyStoreBridgeStatus::Prepared ||
            prepare_status ==
                GpuPaintSparseHierarchyStoreBridgeStatus::NoChange;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_hierarchy_store_prepare"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result="
                << gpu_paint_sparse_hierarchy_store_bridge_status_name(
                       prepare_status)
                << " structural_status="
                << surface_paint_sparse_structural_store_status_name(
                       hierarchy_store_report.structural_status)
                << " replacement_count="
                << hierarchy_store_report.replacement_count
                << " nodes_before="
                << hierarchy_store_report.explicit_nodes_before
                << " nodes_after="
                << hierarchy_store_report.explicit_nodes_after
                << " visible_hash_before="
                << hierarchy_store_report.visible_hash_before
                << " visible_hash_after="
                << hierarchy_store_report.visible_hash_after
                << " structure_hash_before="
                << hierarchy_store_report.structure_hash_before
                << " structure_hash_after="
                << hierarchy_store_report.structure_hash_after
                << " owner_reused="
                << PaintProfiling::bool_flag(
                       hierarchy_store_report.owner_reused)
                << " owner_reseeded="
                << PaintProfiling::bool_flag(
                       hierarchy_store_report.owner_reseeded)
                << " private_next_store="
                << PaintProfiling::bool_flag(
                       hierarchy_private_next_consumed)
                << " worker_prepared=" << (hierarchy_private_next_consumed ? 1 : 0)
                << " result_hierarchy_seed_copy="
                << (hierarchy_private_next_consumed ? 0 : 1)
                << " gpu_journal_identity_hash="
                << hierarchy_gpu_journal_hash
                << " fallback_before_publish_candidate="
                << PaintProfiling::bool_flag(!hierarchy_prepared);
        });
        if (!hierarchy_prepared)
            return fail(CommitStage::StructuralStorePrepare, CommitReason::StructuralStorePrepareFailed);

        // Prebuild the exact canonical overlay for every physically journal-
        // touched root while the Store transaction is still reversible. The
        // authority transaction remains net-change-only; roots that returned
        // to their old value are renderer normalization entries reconstructed
        // from the already-validated snapshots. Direct promotion after the CAS
        // still performs only noexcept ownership moves.
        hierarchy_canonical_rebase_prepared =
            gpu_paint_persistent_hierarchy_working_prepare_canonical_rebase(
                stroke_mesh.persistent_hierarchy_working,
                m_gpu_paint_stroke_session
                    .persistent_hierarchy_update_serial,
                hierarchy_store_candidate.transaction,
                hierarchy_baseline_snapshot, result_snapshot,
                hierarchy_physical_touched_roots);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_canonical_rebase"
                << " mesh_idx=" << mesh_idx
                << " stroke_id="
                << m_gpu_paint_stroke_session.stroke_id
                << " result=" << (hierarchy_canonical_rebase_prepared ?
                                      "prepublish_ready" :
                                      "prepublish_ineligible")
                << " replacement_count="
                << hierarchy_store_candidate.transaction.replacements.size()
                << " physical_journal_touched_root_count="
                << hierarchy_physical_touched_roots.size()
                << " normalization_only_root_count="
                << (hierarchy_physical_touched_roots.size() >=
                            hierarchy_store_candidate.transaction
                                .replacements.size() ?
                        hierarchy_physical_touched_roots.size() -
                            hierarchy_store_candidate.transaction
                                .replacements.size() :
                        0u)
                << " target_visible_hash="
                << hierarchy_store_candidate.transaction.after_identity
                       .visible_hash
                << " target_structure_hash="
                << hierarchy_store_candidate.transaction.after_identity
                       .structure_hash
                << " target_explicit_node_count="
                << hierarchy_store_candidate.transaction.after_identity
                       .explicit_node_count
                << " full_model_scan=0 full_root_upload=0";
        });
    }

    {
        prepare_result = prepare_sparse_root_projection(
            session, render_mesh, stroke_mesh.source_facet_count, mesh_state,
            hierarchy_result_source != nullptr ?
                *hierarchy_result_source : hierarchy_gpu_journal_candidate,
            hierarchy_touched_roots, projection_dirty_facets,
            hierarchy_projection_states, journal);
        if (prepare_result.error != ProjectionError::None) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_explicit_candidate"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=rejected"
                    << " first_failed_facet=" << prepare_result.first_failed_facet
                    << " fallback_before_publish_policy=journal_transaction_gate";
            });
            return fail(CommitStage::ProjectionPrepare, CommitReason::ProjectionPrepareFailed);
        }

        store_request.mesh_idx = mesh_idx;
        store_request.stroke_seq = session.stroke_id;
        const bool baseline_seed_required =
            m_gpu_paint_commit_coordinator.requires_baseline_seed(
                mesh_idx,
                {session.mesh_revision, session.domain_revision,
                 session.base_commit_revision});
        if (!make_implicit_root_store_domain_state(
                session, stroke_mesh.source_facet_count, mesh_state,
                baseline_seed_required, store_request.baseline) ||
            !make_implicit_root_store_domain_state(
                session, stroke_mesh.source_facet_count, mesh_state, false,
                store_request.resulting)) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_store_atomic_commit"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=prepublish_failed"
                    << " reason=domain_state_invalid"
                    << " replay_policy=journal_transaction_gate"
                    << " legacy_output_unchanged=1";
            });
            return fail(CommitStage::ProjectionPrepare, CommitReason::DomainStateInvalid);
        }
        store_request.journal = std::move(journal);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_projection_prepare"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=ready"
                << " touched_root_count=" << hierarchy_touched_roots.size()
                << " delta_count=" << store_request.journal.size()
                << " baseline_seed_required="
                << PaintProfiling::bool_flag(baseline_seed_required)
                << " baseline_non_default_root_count="
                << store_request.baseline.keys.size()
                << " full_domain_copy=0 selector_import_build=0";
        });
    }

    const bool hierarchy_transaction_changed =

        hierarchy_store_candidate.ready &&
        !hierarchy_store_candidate.no_change;
    if (
        hierarchy_store_candidate.no_change &&
        !prepare_result.no_change) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_hierarchy_store_atomic_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=blocked_before_publish"
                << " reason=explicit_changed_structural_unchanged"
                << " legacy_output_unchanged=1";
        });
        return fail(CommitStage::ProjectionPrepare, CommitReason::NoChangeInvariantFailed);
    }
    store_request.force_revision_advance_on_no_change =
        hierarchy_transaction_changed && prepare_result.no_change;

    // Dry-publish the structural candidate on a private owner before crossing
    // the existing Store CAS. Any structural validation failure therefore
    // leaves both live representations untouched. After the projection Store
    // publishes, moving this already validated owner is non-failing; no
    // post-publication structural validator can split the two representations.
    GpuPaintSparseHierarchyStoreOwner hierarchy_owner_after_publish;
    bool hierarchy_owner_after_publish_ready = false;
    {
        const uint64_t expected_projection_revision =
            m_gpu_paint_stroke_session.base_commit_revision +
            (hierarchy_transaction_changed ? 1u : 0u);
        if (!hierarchy_store_candidate.ready ||
            hierarchy_store_candidate.prepared_revision.commit_revision !=
                expected_projection_revision) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_sparse_hierarchy_store_atomic_preflight"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=blocked_before_publish"
                    << " reason=projection_revision_disagreement"
                    << " expected_revision=" << expected_projection_revision
                    << " candidate_revision="
                    << (hierarchy_store_candidate.ready ?
                            hierarchy_store_candidate.prepared_revision
                                .commit_revision : 0u)
                    << " legacy_output_unchanged=1";
            });
            return fail(CommitStage::StructuralPrepublish, CommitReason::StructuralRevisionMismatch);
        }

        hierarchy_owner_after_publish = stroke_mesh.sparse_hierarchy_store;
        GpuPaintSparseHierarchyStoreCandidate dry_candidate =
            hierarchy_store_candidate;
        const auto dry_publish_start = std::chrono::steady_clock::now();
        const GpuPaintSparseHierarchyStoreBridgeStatus dry_publish =
            gpu_paint_publish_sparse_hierarchy_store_candidate(
                hierarchy_owner_after_publish, dry_candidate,
                expected_projection_revision);
        log_elapsed_us("gpu_paint_commit_stage_store_dry_publish",
                       dry_publish_start);
        hierarchy_owner_after_publish_ready =
            dry_publish ==
                GpuPaintSparseHierarchyStoreBridgeStatus::Published ||
            dry_publish ==
                GpuPaintSparseHierarchyStoreBridgeStatus::NoChange;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_hierarchy_store_atomic_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result="
                << (hierarchy_owner_after_publish_ready ? "ready" :
                                                           "rejected")
                << " structural_status="
                << gpu_paint_sparse_hierarchy_store_bridge_status_name(
                       dry_publish)
                << " expected_revision=" << expected_projection_revision
                << " fallback_before_publish_candidate="
                << PaintProfiling::bool_flag(
                       !hierarchy_owner_after_publish_ready);
        });
        if (!hierarchy_owner_after_publish_ready)
            return fail(CommitStage::StructuralPrepublish, CommitReason::StructuralDryPublishFailed);
    }

    // Compatibility is a derived view of the already validated structural
    // authority. Mouse-up now records only the durable PublicationRequired
    // obligation and a scalar worker request. Exact plan/selector construction
    // starts after Store and renderer publication, using the immutable canonical
    // snapshot. This removes every O(node/facet count) compatibility pass from
    // the GUI commit path while save/slice remain fail-closed until publication.
    GpuPaintHierarchyCompatibilityOwner compatibility_owner_after_publish;
    bool compatibility_candidate_ready = false;
    bool compatibility_deferred = false;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    GpuPaintHierarchyCompatibilityStatus compatibility_status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    GpuPaintHierarchyCompatibilityPrepareRequest
        compatibility_background_request;
    bool compatibility_background_request_ready = false;
    const bool compatibility_authority_enabled =
        gpu_paint_hierarchy_authority_enabled(hierarchy_stage);
    if (compatibility_authority_enabled) {
        compatibility_owner_after_publish =
            stroke_mesh.hierarchy_compatibility;
        const GpuPaintHierarchyCompatibilityStatus obligation_status =
            gpu_paint_require_hierarchy_compatibility_publication(
                compatibility_owner_after_publish, hierarchy_stage);
        const bool compatibility_obligation_ready =
            obligation_status ==
                GpuPaintHierarchyCompatibilityStatus::StoreUnpublished &&
            compatibility_owner_after_publish
                .requires_compatibility_publication();
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        const bool cached_mesh_identity_ready = volume != nullptr &&
            stroke_mesh.authority_mesh_hash_valid &&
            stroke_mesh.authority_mesh_hash != 0u &&
            stroke_mesh.authority_mesh_hash_volume_id == volume->id().id &&
            stroke_mesh.authority_mesh_hash_mesh_revision ==
                stroke_mesh.mesh_revision;
        if (cached_mesh_identity_ready &&
            hierarchy_owner_after_publish_ready) {
            compatibility_background_request.rollout_stage = hierarchy_stage;
            compatibility_background_request.volume_id = volume->id().id;
            compatibility_background_request.revision =
                hierarchy_owner_after_publish.store.revision();
            compatibility_background_request.store_identity =
                hierarchy_owner_after_publish.store.identity();
            compatibility_background_request.structural_store_published = true;
            compatibility_background_request.has_pending_work = false;
            // GPU Authority rendering and the exact annotation do not require a
            // duplicate whole-mesh TriangleSelector at every commit. Legacy
            // tools synchronize that derived selector on their explicit
            // authority hand-off path.
            compatibility_background_request.require_live_selector_repair =
                false;
            compatibility_background_request.budget =
                gpu_paint_hierarchy_compatibility_default_budget();
            compatibility_background_request.mesh_hash =
                stroke_mesh.authority_mesh_hash;
            // Capture only the baseline timestamp on the owner thread. The
            // detached worker never borrows ModelVolume, while history reload
            // can later distinguish this unchanged commit baseline from a
            // real Undo/Redo or external annotation mutation in O(1).
            compatibility_background_request.source_annotation_timestamp =
                gpu_paint_target_annotation(*volume).timestamp();
            if (volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash ==
                    stroke_mesh.authority_mesh_hash) {
                compatibility_background_request.inherited_legacy_baseline =
                    volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data;
                // An inherited projection contains the immutable Legacy
                // baseline plus the structural overlay. Its exact plan may
                // legitimately exceed the latency-oriented 512 MiB stroke
                // budget, but this producer is already detached. Admit the
                // bounded consumer budget now instead of intentionally failing
                // and forcing save/slice to launch a second generation.
                compatibility_background_request.budget =
                    gpu_paint_hierarchy_compatibility_consumer_budget();
            }
            compatibility_background_request_ready = true;
            compatibility_status =
                GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
        }
        const GpuPaintAuthorityCompatibilityDisposition
            compatibility_disposition =
                gpu_paint_authority_compatibility_disposition(
                    compatibility_authority_enabled,
                    hierarchy_owner_after_publish_ready,
                    compatibility_obligation_ready,
                    compatibility_candidate_ready);
        if (!compatibility_disposition.authority_publish_allowed)
            return fail(CommitStage::CompatibilityPreflight,
                        CommitReason::CompatibilityObligationFailed);
        compatibility_deferred =
            compatibility_disposition.derived_publication_deferred;
        if (m_paint_stroke_active) {
            m_stroke_profile.gpu_compatibility_deferred =
                compatibility_deferred;
            m_stroke_profile.gpu_compatibility_prepare_status =
                compatibility_status;
            m_stroke_profile.gpu_compatibility_required_nodes =
                compatibility_report.materialization_report.required.nodes;
            m_stroke_profile.gpu_compatibility_required_leaves =
                compatibility_report.materialization_report.required.leaves;
            m_stroke_profile.gpu_compatibility_required_bytes =
                compatibility_report.materialization_report.required
                    .total_accounted_bytes;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_prepare"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=deferred_background"
                << " candidate_ready=" <<
                    PaintProfiling::bool_flag(
                        compatibility_candidate_ready)
                << " plan_hash=" <<
                    compatibility_report.expected_plan_hash
                << " selector_bits=" <<
                    compatibility_report.selector_bit_count
                << " materialization_result=" <<
                    surface_paint_compatibility_result_name(
                        compatibility_report.materialization_result)
                << " materialization_first_facet=" <<
                    compatibility_report.materialization_report
                        .first_failed_key.facet_id
                << " materialization_first_level=" <<
                    compatibility_report.materialization_report
                        .first_failed_key.level
                << " materialization_first_path=" <<
                    compatibility_report.materialization_report
                        .first_failed_key.child_path
                << " materialization_first_edge=" <<
                    compatibility_report.materialization_report
                        .first_failed_edge_index
                << " materialization_required_nodes=" <<
                    compatibility_report.materialization_report
                        .required.nodes
                << " materialization_required_leaves=" <<
                    compatibility_report.materialization_report
                        .required.leaves
                << " materialization_required_bytes=" <<
                    compatibility_report.materialization_report
                        .required.total_accounted_bytes
                << " live_selector_sync_policy=lazy_legacy_handoff"
                << " model_annotation_mutated=0"
                << " background_request_ready="
                << PaintProfiling::bool_flag(
                       compatibility_background_request_ready)
                << " authority_publish_disposition=deferred_derived_view"
                << " publication_required=" <<
                    PaintProfiling::bool_flag(
                        compatibility_owner_after_publish
                            .requires_compatibility_publication())
                << " fallback_before_publish_allowed=0";
        });
    }

    // Claim the project-lifetime publication obligation before the projection
#if 0 // A project obligation must not replace an older Published record before CAS.
    // Store CAS. This stable marker survives selection, gizmo, and Phase1
    // teardown. A rejected projection CAS demotes the exact claim below;
    // failure to demote intentionally remains fail-closed for save/slice.
    GpuPaintAuthorityProjectClaim project_authority_claim;
    bool project_authority_claimed = false;
    if (gpu_paint_hierarchy_authority_enabled(hierarchy_stage)) {
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        Model* model = object != nullptr ? object->get_model() : nullptr;
        uint64_t mesh_hash = 0u;
        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        GpuPaintAuthorityProjectReport registry_report;
        bool project_ready = model != nullptr && volume != nullptr &&
            hierarchy_owner_after_publish_ready &&
            gpu_paint_hierarchy_compatibility_mesh_hash(
                volume->mesh(), mesh_hash);
        if (project_ready &&
            registry.project_identity() != model->id().id) {
            const GpuPaintAuthorityProjectStatus reset_status =
                registry.reset_project(model->id().id, registry_report);
            if (reset_status == GpuPaintAuthorityProjectStatus::Applied)
                gpu_paint_retain_project_compatibility_only(
                    model->id().id);
            project_ready = reset_status ==
                                GpuPaintAuthorityProjectStatus::Applied ||
                reset_status == GpuPaintAuthorityProjectStatus::NoChange;
        }
        if (project_ready) {
            project_authority_claim.key.annotation_target = gpu_paint_annotation_target();
            project_authority_claim.key.project_identity = model->id().id;
            project_authority_claim.key.object_id = object->id().id;
            project_authority_claim.key.volume_id = volume->id().id;
            project_authority_claim.key.mesh_hash = mesh_hash;
            project_authority_claim.authority.volume_id = volume->id().id;
            project_authority_claim.authority.mesh_hash = mesh_hash;
            project_authority_claim.authority.store_revision =
                hierarchy_owner_after_publish.store.revision();
            project_authority_claim.authority.store_identity =
                hierarchy_owner_after_publish.store.identity();
            const GpuPaintAuthorityProjectStatus claim_status =
                registry.claim(project_authority_claim, registry_report);
            project_authority_claimed = claim_status ==
                                            GpuPaintAuthorityProjectStatus::Applied ||
                claim_status == GpuPaintAuthorityProjectStatus::NoChange;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " project_id=" <<
                    (model != nullptr ? model->id().id : 0u)
                << " object_id=" <<
                    (object != nullptr ? object->id().id : 0u)
                << " volume_id=" <<
                    (volume != nullptr ? volume->id().id : 0u)
                << " result=" <<
                    (project_authority_claimed ? "publication_required" :
                                                 "rejected")
                << " status=" << static_cast<uint32_t>(
                       registry_report.status)
    // Build the project-level PublicationRequired transition on a complete
    // private registry.  It includes the preceding Published records for all
    // other volumes and replaces only this volume's exact new Store identity.
    // A failed projection CAS simply destroys this value; after CAS, swap()
    // is the no-allocation fail-closed publication primitive.
    std::unique_ptr<GpuPaintAuthorityProjectRegistry>
        project_registry_after_publish;
    GpuPaintAuthorityProjectReport project_registry_report;
    // A semantic no-op keeps the exact same structural revision and identity.
    // Preserve the live registry record verbatim: copying the registry, hashing
    // a multi-million-facet mesh and swapping an equal canonical Store would be
    // pure GUI-thread work with no authority transition to publish.
    bool project_registry_candidate_ready =
        !gpu_paint_hierarchy_authority_enabled(hierarchy_stage) ||
        !hierarchy_transaction_changed;
    if (!project_registry_candidate_ready) {
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        Model* model = object != nullptr ? object->get_model() : nullptr;
        uint64_t mesh_hash = 0u;
        GpuPaintAuthorityProjectRegistry& live_registry =
            gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        bool preflight_ready = model != nullptr && volume != nullptr &&
            hierarchy_owner_after_publish_ready &&
            live_registry.project_identity() == model->id().id &&
            gpu_paint_hierarchy_compatibility_mesh_hash(
                volume->mesh(), mesh_hash);
        try {
            if (preflight_ready) {
                auto candidate =
                    std::make_unique<GpuPaintAuthorityProjectRegistry>(
                        live_registry);
                GpuPaintAuthorityProjectClaim claim;
                claim.key.annotation_target = gpu_paint_annotation_target();
                claim.key.project_identity = model->id().id;
                claim.key.object_id = object->id().id;
                claim.key.volume_id = volume->id().id;
                claim.key.mesh_hash = mesh_hash;
                claim.authority.volume_id = volume->id().id;
                claim.authority.mesh_hash = mesh_hash;
                claim.authority.store_revision =
                    hierarchy_owner_after_publish.store.revision();
                claim.authority.store_identity =
                    hierarchy_owner_after_publish.store.identity();
                const GpuPaintAuthorityProjectStatus status =
                    candidate->claim_canonical_store(
                        claim, hierarchy_owner_after_publish,
                        project_registry_report);
                preflight_ready = status ==
                                      GpuPaintAuthorityProjectStatus::Applied ||
                    status == GpuPaintAuthorityProjectStatus::NoChange;
                if (preflight_ready)
                    project_registry_after_publish = std::move(candidate);
            }
        } catch (const std::bad_alloc&) {
            preflight_ready = false;
        }
        project_registry_candidate_ready = preflight_ready;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " project_id=" <<
                    (model != nullptr ? model->id().id : 0u)
                << " object_id=" <<
                    (object != nullptr ? object->id().id : 0u)
                << " volume_id=" <<
                    (volume != nullptr ? volume->id().id : 0u)
                << " result=" <<
                    (preflight_ready ? "private_ready" : "rejected")
                << " status=" << static_cast<uint32_t>(
                       project_registry_report.status)
                << " live_registry_mutated=0"
                << " projection_store_published=0";
        });
        if (!project_registry_candidate_ready)
            return fail(CommitStage::ProjectPreflight, CommitReason::ProjectRegistryPrepareFailed);
    }

                << " core_status=" <<
                    surface_paint_authority_obligation_status_name(
                        registry_report.core_status)
                << " before_projection_store_publish=1";
        });
        if (!project_authority_claimed)
            return fail(CommitStage::ProjectPreflight, CommitReason::ProjectRegistryPrepareFailed);
    }
#endif

    // Build the project-level PublicationRequired transition on a complete
    // private registry. It includes the preceding Published records for all
    // other volumes and replaces only this volume's exact new Store identity.
    // A failed projection CAS simply destroys this value; after CAS, swap()
    // is the no-allocation fail-closed publication primitive.
    std::unique_ptr<GpuPaintAuthorityProjectRegistry>
        project_registry_after_publish;
    GpuPaintAuthorityProjectReport project_registry_report;
    // A semantic no-op keeps the exact same structural revision and identity.
    // Preserve the live registry record verbatim: copying the registry, hashing
    // a multi-million-facet mesh and swapping an equal canonical Store would be
    // pure GUI-thread work with no authority transition to publish.
    bool project_registry_candidate_ready =
        !gpu_paint_hierarchy_authority_enabled(hierarchy_stage) ||
        !hierarchy_transaction_changed;
    if (!project_registry_candidate_ready) {
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        Model* model = object != nullptr ? object->get_model() : nullptr;
        // Phase-1 already computed and pinned this versioned mesh identity for
        // the exact mesh owner. Rehashing millions of triangles on every
        // mouse-up made an otherwise constant-time project claim linear in
        // model size.
        const bool cached_mesh_identity_ready =
            volume != nullptr &&
            stroke_mesh.authority_mesh_hash_valid &&
            stroke_mesh.authority_mesh_hash != 0u &&
            stroke_mesh.authority_mesh_identity != nullptr &&
            stroke_mesh.authority_mesh_identity.get() ==
                volume->mesh_ptr().get() &&
            stroke_mesh.authority_mesh_hash_volume_id == volume->id().id &&
            stroke_mesh.authority_mesh_hash_mesh_revision ==
                stroke_mesh.mesh_revision;
        const uint64_t mesh_hash = cached_mesh_identity_ready ?
            stroke_mesh.authority_mesh_hash : 0u;
        GpuPaintAuthorityProjectRegistry& live_registry =
            gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        bool preflight_ready = model != nullptr && volume != nullptr &&
            hierarchy_owner_after_publish_ready &&
            live_registry.project_identity() == model->id().id &&
            cached_mesh_identity_ready;
        try {
            if (preflight_ready) {
                auto candidate =
                    std::make_unique<GpuPaintAuthorityProjectRegistry>(
                        live_registry);
                GpuPaintAuthorityProjectClaim claim;
                claim.key.annotation_target = gpu_paint_annotation_target();
                claim.key.project_identity = model->id().id;
                claim.key.object_id = object->id().id;
                claim.key.volume_id = volume->id().id;
                claim.key.mesh_hash = mesh_hash;
                claim.authority.volume_id = volume->id().id;
                claim.authority.mesh_hash = mesh_hash;
                claim.authority.store_revision =
                    hierarchy_owner_after_publish.store.revision();
                claim.authority.store_identity =
                    hierarchy_owner_after_publish.store.identity();
                const GpuPaintAuthorityProjectStatus status =
                    candidate->claim_canonical_store(
                        claim, hierarchy_owner_after_publish,
                        project_registry_report);
                preflight_ready = status ==
                                      GpuPaintAuthorityProjectStatus::Applied ||
                    status == GpuPaintAuthorityProjectStatus::NoChange;
                if (preflight_ready)
                    project_registry_after_publish = std::move(candidate);
            }
        } catch (const std::bad_alloc&) {
            preflight_ready = false;
        }
        project_registry_candidate_ready = preflight_ready;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " project_id=" <<
                    (model != nullptr ? model->id().id : 0u)
                << " object_id=" <<
                    (object != nullptr ? object->id().id : 0u)
                << " volume_id=" <<
                    (volume != nullptr ? volume->id().id : 0u)
                << " result=" <<
                    (preflight_ready ? "private_ready" : "rejected")
                << " status=" << static_cast<uint32_t>(
                       project_registry_report.status)
                << " mesh_hash_cached="
                << PaintProfiling::bool_flag(cached_mesh_identity_ready)
                << " live_registry_mutated=0"
                << " projection_store_published=0";
        });
        if (!project_registry_candidate_ready)
            return fail(CommitStage::ProjectPreflight, CommitReason::ProjectRegistryPrepareFailed);
    }

    // Build every allocation-owning part of the post-publication history
    // identity before the projection Store CAS. Once the Store advances, the
    // identity publication below is only a pair of noexcept vector swaps.
    const auto tail_preflight_start = std::chrono::steady_clock::now();
    std::vector<uint64_t> prepared_history_volume_ids;
    std::vector<uint64_t> prepared_history_mesh_signatures;
    if (!prepare_gpu_paint_history_identity(
            prepared_history_volume_ids,
            prepared_history_mesh_signatures)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_history_identity_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=allocation_failed"
                << " projection_store_published=0";
        });
        return fail(CommitStage::HistoryPreflight, CommitReason::HistoryAllocationFailed);
    }

    // The projection Store CAS below is the irreversible publication point.
    // Copy every value needed by the legacy derived-view adapter now, while an
    // allocation failure can still reject the whole stroke without advancing
    // either authority. Post-CAS code may move these values but must not copy
    // them for the first time.
    std::vector<int> prepared_dirty_source_facets;
    try {
        prepared_dirty_source_facets = projection_dirty_facets;

    } catch (const std::bad_alloc&) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_store_derived_preflight"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=allocation_failed"
                << " projection_store_published=0";
        });
        return fail(CommitStage::DerivedPreflight, CommitReason::DerivedAllocationFailed);
    }
    if (
        hierarchy_projection_states.size() !=
            prepared_dirty_source_facets.size())
        return fail(CommitStage::DerivedPreflight,
                    CommitReason::DerivedAllocationFailed);

    log_elapsed_us("gpu_paint_commit_stage_tail_preflight",
                   tail_preflight_start);

    const auto store_commit_start = std::chrono::steady_clock::now();
    const GpuPaintStoreCommitResult store_result =
        m_gpu_paint_commit_coordinator.commit(store_request);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_store_atomic_commit"
            << " mesh_idx=" << mesh_idx
            << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
            << " result=" << (store_result.published ? "published" : "prepublish_failed")
            << " error=" << gpu_paint_store_commit_error_name(store_result.error)
            << " store_result=" << static_cast<unsigned int>(store_result.store_result)
            << " delta_count=" << store_request.journal.size()
            << " logical_hash=" << store_result.logical_hash
            << " mesh_revision=" << store_request.baseline.revision.mesh_revision
            << " domain_revision=" << store_request.baseline.revision.domain_revision
            << " base_commit_revision=" << store_request.baseline.revision.commit_revision
            << " published_commit_revision=" << store_result.published_revision.commit_revision
            << " persistent_root_overlay_used="
            << PaintProfiling::bool_flag(
                   store_result.persistent_root_overlay_used)
            << " root_overlay_active_root_count="
            << store_result.root_overlay_active_root_count
            << " root_overlay_allocated_page_count="
            << store_result.root_overlay_allocated_page_count
            << " root_overlay_touched_page_count="
            << store_result.root_overlay_touched_page_count
            << " root_overlay_shared_page_count="
            << store_result.root_overlay_shared_page_count
            << " root_overlay_cloned_page_count="
            << store_result.root_overlay_cloned_page_count
            << " root_overlay_hash_scan_root_count="
            << store_result.root_overlay_hash_scan_root_count
            << " root_overlay_prepare_us="
            << store_result.root_overlay_prepare_us
            << " root_overlay_publish_us="
            << store_result.root_overlay_publish_us
            << " constant_time_publication="
            << PaintProfiling::bool_flag(
                   store_result.constant_time_publication)
            << " full_store_clone_count="
            << (store_result.persistent_root_overlay_used ? 0 : -1)
            << " snapshot_export_count="
            << (store_result.persistent_root_overlay_used ? 0 : -1)
            << " rollout_stage=" << gpu_paint_hierarchy_rollout_stage_name(
                   m_gpu_paint_stroke_session.resolved_path.rollout_stage)
            << " route_locked=1"
            << " selector_commit_authority=" << PaintProfiling::bool_flag(!sparse_domain_rollout)
            << " replay_forbidden=" << PaintProfiling::bool_flag(store_result.published)
            << " legacy_output_unchanged=" << PaintProfiling::bool_flag(!store_result.published);
    });
    log_elapsed_us("gpu_paint_commit_stage_tail_store_atomic_commit",
                   store_commit_start);
    ScopedStageTimer tail_publish_timer{
        "gpu_paint_commit_stage_tail_publish"};
    const auto tail_project_store_start = std::chrono::steady_clock::now();
    if (!store_result.published) {
#if 0 // No speculative project claim exists, so there is nothing to demote.
        if (project_authority_claimed) {
            GpuPaintAuthorityProjectReport rollback_report;
            const GpuPaintAuthorityProjectStatus rollback_status =
                gpu_paint_authority_project_registry(gpu_paint_annotation_target()).demote_legacy(
                    project_authority_claim, rollback_report);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_authority_project_claim_rollback"
    if (project_registry_after_publish != nullptr) {
        static_assert(
            std::is_nothrow_swappable<
                GpuPaintAuthorityProjectRegistry>::value,
            "Project authority publication must be a no-throw slot swap");
        gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
            *project_registry_after_publish);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=publication_required"
                << " projection_store_published=1"
                << " fail_closed=1";
        });
    }

                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=" << static_cast<uint32_t>(rollback_status)
                    << " projection_store_published=0";
            });
        }
#endif
        return fail(CommitStage::AtomicCommit, CommitReason::StoreAtomicCommitFailed);
    }
    // Legacy publication still owns a full private mirror. HierarchyAuthority
    // carries only a sparse in-place root patch and therefore never allocates
    // or copies a facet-count-sized mirror at this boundary.

#if 0 // Publication is deferred until the structural Store owner is installed.
    if (project_registry_after_publish != nullptr) {
        static_assert(
            std::is_nothrow_swappable<
                GpuPaintAuthorityProjectRegistry>::value,
            "Project authority publication must be a no-throw slot swap");
        gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
            *project_registry_after_publish);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=publication_required"
                << " projection_store_published=1"
                << " fail_closed=1";
        });
    }
#endif
    // Projection CAS is irreversible. Install the already-prevalidated durable
    // PublicationRequired value immediately afterward with a no-throw swap.
    // The following structural owner move is also allocation-free; if its
    // invariant nevertheless fails, this marker deliberately remains Required
    // so save/slice cannot approve the preceding sparse revision using an older
    // compatibility token.
    if (project_registry_after_publish != nullptr) {
        static_assert(
            std::is_nothrow_swappable<
                GpuPaintAuthorityProjectRegistry>::value,
            "Project authority publication must be a no-throw slot swap");
        gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
            *project_registry_after_publish);
        project_registry_after_publish.reset();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=publication_required"
                << " projection_store_published=1"
                << " structural_store_prevalidated=1"
                << " fail_closed=1";
        });
    }

    {
        const bool hierarchy_published =
            hierarchy_owner_after_publish_ready &&
            hierarchy_owner_after_publish.store.revision().commit_revision ==
                store_result.published_revision.commit_revision;
        if (hierarchy_published) {
            stroke_mesh.sparse_hierarchy_store =
                std::move(hierarchy_owner_after_publish);
            hierarchy_store_candidate.clear();

            // CPU projection CAS and the prevalidated structural owner have now
            // crossed the one irreversible authority boundary. Only at this
            // point may the immutable journal receipt advance Sealed->Committed.
            // The transition is allocation-free and idempotent; a rejection is
            // an invariant fault after publication, never permission to replay.
            const bool journal_transaction_committed =
                gpu_paint_persistent_hierarchy_working_commit_journal_transaction(
                    stroke_mesh.persistent_hierarchy_working,
                    m_gpu_paint_stroke_session
                        .persistent_hierarchy_working_journal,
                    hierarchy_gpu_journal_hash,
                    store_result.published_revision.commit_revision);
            if (!journal_transaction_committed) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_authority_transaction_invariant"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id="
                        << m_gpu_paint_stroke_session.stroke_id
                        << " result=commit_receipt_rejected_after_publish"
                        << " published_commit_revision="
                        << store_result.published_revision.commit_revision
                        << " journal_identity_hash="
                        << hierarchy_gpu_journal_hash
                        << " authority_retained=1 replay_forbidden=1";
                });
            }
            if (compatibility_authority_enabled &&
                hierarchy_transaction_changed) {
                // Install PublicationRequired for the new structural revision
                // even when no compatibility candidate could be built. An
                // older annotation/candidate must never masquerade as the
                // derived view of this newly authoritative Store.
                stroke_mesh.hierarchy_compatibility =
                    std::move(compatibility_owner_after_publish);
                // The preceding revision's candidate must not survive the Store
                // CAS. The newest background task will install only an exact
                // revision/identity match after the undo boundary is available.
                stroke_mesh.hierarchy_compatibility_pending.reset();
                stroke_mesh.hierarchy_compatibility_auto_publish_suppressed =
                    false;
            }
            if (project_registry_after_publish != nullptr) {
                static_assert(
                    std::is_nothrow_swappable<
                        GpuPaintAuthorityProjectRegistry>::value,
                    "Project authority publication must be a no-throw slot swap");
                gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
                    *project_registry_after_publish);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_authority_project_claim"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                        << " result=publication_required"
                        << " projection_store_published=1"
                        << " structural_store_published=1"
                        << " registry_no_fail_swap=1";
                });
            }
            project_registry_after_publish.reset();
            project_registry_candidate_ready = true;
            if (compatibility_authority_enabled) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_obligation"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id="
                        << m_gpu_paint_stroke_session.stroke_id
                        << " result=" <<
                            (compatibility_candidate_ready ?
                                 "candidate_prepared" :
                                 "publication_deferred")
                        << " prepare_status=" <<
                            gpu_paint_hierarchy_compatibility_status_name(
                                compatibility_status)
                        << " commit_revision=" <<
                            store_result.published_revision.commit_revision
                        << " publication_required=" <<
                            PaintProfiling::bool_flag(
                                stroke_mesh.hierarchy_compatibility
                                    .requires_compatibility_publication())
                        << " project_registry_required=" <<
                            PaintProfiling::bool_flag(
                                project_registry_candidate_ready)
                        << " replay_forbidden=1";
                });
            }
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_hierarchy_store_publish"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result="
                << (hierarchy_published ? "atomic_published" :
                                          "atomic_revision_violation")
                << " hierarchy_stage="
                << gpu_paint_hierarchy_rollout_stage_name(hierarchy_stage)
                << " commit_revision="
                << store_result.published_revision.commit_revision
                << " visible_hash="
                << stroke_mesh.sparse_hierarchy_store.store.identity()
                       .visible_hash
                << " structure_hash="
                << stroke_mesh.sparse_hierarchy_store.store.identity()
                       .structure_hash
                << " structural_store_authoritative="
                << PaintProfiling::bool_flag(hierarchy_published)
                << " fallback_after_publish_forbidden=1";
        });
        if (!hierarchy_published) {
            // Dry publication makes this branch an invariant fault rather than
            // a recoverable validation result. The existing Store projection
            // is already published, so replay remains forbidden; invalidate
            // only the structural derivative. Do not construct a replacement
            // owner here: that would allocate after projection publication.
            // The retained older value is unreachable while initialized is
            // false, and the durable project marker remains fail-closed.
            stroke_mesh.sparse_hierarchy_store.initialized = false;
            hierarchy_store_publication_ok = false;
        }
    }

    if (sparse_domain_rollout) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_sparse_domain_promotion"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=published"
#if 0 // Moved below the sparse-domain telemetry block.
    // Install the durable project obligation only after the projection and
    // structural Stores crossed their prevalidated, no-fail publication
    // boundary. A pre-CAS claim would replace an older Published record and a
    // candidate demotion could not reconstruct that previous authority. From
    // here PublicationRequired intentionally survives any adapter failure so
    // save and slice remain fail-closed until the post-snapshot annotation is
    // published with the exact compatibility token.
    if ( hierarchy_store_publication_ok) {
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        Model* model = object != nullptr ? object->get_model() : nullptr;
        uint64_t mesh_hash = 0u;
        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        GpuPaintAuthorityProjectReport registry_report;
        bool project_ready = model != nullptr && volume != nullptr &&
            registry.project_identity() == model->id().id &&
            gpu_paint_hierarchy_compatibility_mesh_hash(
                volume->mesh(), mesh_hash);
        if (project_ready) {
            GpuPaintAuthorityProjectClaim claim;
            claim.key.annotation_target = gpu_paint_annotation_target();
            claim.key.project_identity = model->id().id;
            claim.key.object_id = object->id().id;
            claim.key.volume_id = volume->id().id;
            claim.key.mesh_hash = mesh_hash;
            claim.authority.volume_id = volume->id().id;
            claim.authority.mesh_hash = mesh_hash;
            claim.authority.store_revision =
                stroke_mesh.sparse_hierarchy_store.store.revision();
            claim.authority.store_identity =
                stroke_mesh.sparse_hierarchy_store.store.identity();
            const GpuPaintAuthorityProjectStatus status =
                registry.claim(claim, registry_report);
            project_ready = status ==
                                GpuPaintAuthorityProjectStatus::Applied ||
                status == GpuPaintAuthorityProjectStatus::NoChange;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " project_id=" <<
                    (model != nullptr ? model->id().id : 0u)
                << " object_id=" <<
                    (object != nullptr ? object->id().id : 0u)
                << " volume_id=" <<
                    (volume != nullptr ? volume->id().id : 0u)
                << " result=" <<
                    (project_ready ? "publication_required" : "rejected")
                << " status=" << static_cast<uint32_t>(
                       registry_report.status)
                << " core_status=" <<
                    surface_paint_authority_obligation_status_name(
                        registry_report.core_status)
                << " projection_store_published=1"
                << " structural_store_published=1";
        });
        if (!project_ready)
            hierarchy_store_publication_ok = false;
    }
#endif

                << " logical_hash=" << store_result.logical_hash
                << " commit_revision=" << store_result.published_revision.commit_revision
                << " store_authoritative=1 selector_authoritative=0"
                << " fallback_after_publish_forbidden=1 route_locked=1";
        });
    }
#if 0 // Replaced by the prevalidated no-throw registry swap at structural publication.
    // Install the durable project obligation only after the projection and
    // structural Stores crossed their prevalidated, no-fail publication
    // boundary. A pre-CAS claim would replace an older Published record and a
    // candidate demotion could not reconstruct that previous authority. From
    // here PublicationRequired intentionally survives any adapter failure so
    // save and slice remain fail-closed until the post-snapshot annotation is
    // published with the exact compatibility token.
    if ( hierarchy_store_publication_ok) {
        ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* volume =
            model_part_volume_for_mesh_index(object, mesh_idx);
        Model* model = object != nullptr ? object->get_model() : nullptr;
        uint64_t mesh_hash = 0u;
        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(gpu_paint_annotation_target());
        GpuPaintAuthorityProjectReport registry_report;
        bool project_ready = model != nullptr && volume != nullptr &&
            registry.project_identity() == model->id().id &&
            gpu_paint_hierarchy_compatibility_mesh_hash(
                volume->mesh(), mesh_hash);
        if (project_ready) {
            GpuPaintAuthorityProjectClaim claim;
            claim.key.annotation_target = gpu_paint_annotation_target();
            claim.key.project_identity = model->id().id;
            claim.key.object_id = object->id().id;
            claim.key.volume_id = volume->id().id;
            claim.key.mesh_hash = mesh_hash;
            claim.authority.volume_id = volume->id().id;
            claim.authority.mesh_hash = mesh_hash;
            claim.authority.store_revision =
                stroke_mesh.sparse_hierarchy_store.store.revision();
            claim.authority.store_identity =
                stroke_mesh.sparse_hierarchy_store.store.identity();
            const GpuPaintAuthorityProjectStatus status =
                registry.claim(claim, registry_report);
            project_ready = status ==
                                GpuPaintAuthorityProjectStatus::Applied ||
                status == GpuPaintAuthorityProjectStatus::NoChange;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_project_claim"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " project_id=" <<
                    (model != nullptr ? model->id().id : 0u)
                << " object_id=" <<
                    (object != nullptr ? object->id().id : 0u)
                << " volume_id=" <<
                    (volume != nullptr ? volume->id().id : 0u)
                << " result=" <<
                    (project_ready ? "publication_required" : "rejected")
                << " status=" << static_cast<uint32_t>(
                       registry_report.status)
                << " core_status=" <<
                    surface_paint_authority_obligation_status_name(
                        registry_report.core_status)
                << " projection_store_published=1"
                << " structural_store_published=1";
        });
        if (!project_ready)
            hierarchy_store_publication_ok = false;
    }
#endif

    log_elapsed_us("gpu_paint_commit_stage_tail_project_store",
                   tail_project_store_start);

    // Publish the prebuilt durable ModelVolume/geometry identity after Store
    // publication using only noexcept swaps. Undo/Redo may retain this history
    // across selector reload, while later object/mesh replacement fails exact
    // identity validation and takes the full-rebuild invalidation path.
    const auto tail_display_handoff_start = std::chrono::steady_clock::now();
    publish_gpu_paint_history_identity(
        std::move(prepared_history_volume_ids),
        std::move(prepared_history_mesh_signatures));

    // Publication is the no-replay boundary. End the GPU transaction before
    // deriving selector summaries so a later adapter failure can never trigger
    // whole-stroke replay over the already committed Store.
    // The next stroke leases the immutable committed Store directly. No separate
    // CPU replay candidate is required for baseline reuse or display handoff.
    {
        const GpuPaintSparseHierarchyStoreOwner& committed_owner =
            stroke_mesh.sparse_hierarchy_store;
        const SurfacePaintRevision committed_store_revision =
            committed_owner.store.revision();
        const SurfacePaintSparseStructuralIdentity committed_store_identity =
            committed_owner.store.identity();
        const std::shared_ptr<const SurfacePaintSparseHierarchy>
            committed_store_hierarchy =
                committed_owner.store.hierarchy_shared();
        const bool committed_store_shared_baseline_ready =
            committed_owner.initialized &&
            committed_owner.facet_count == stroke_mesh.source_facet_count &&
            committed_store_revision.mesh_revision ==
                m_gpu_paint_stroke_session.mesh_revision &&
            committed_store_revision.domain_revision ==
                m_gpu_paint_stroke_session.domain_revision &&
            committed_store_revision.commit_revision ==
                store_result.published_revision.commit_revision &&
            committed_store_hierarchy != nullptr &&
            committed_store_identity.explicit_node_count ==
                committed_store_hierarchy->explicit_node_count();
        if (committed_store_shared_baseline_ready) {
            m_gpu_paint_stroke_session
                .authority_baseline_status.published = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_baseline_publish"
                    << " mesh_idx=" << stroke_mesh.mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=published"
                    << " source=committed_store_shared"
                    << " published_commit_revision="
                    << committed_store_revision.commit_revision
                    << " explicit_node_count="
                    << committed_store_identity.explicit_node_count
                    << " logical_hash="
                    << committed_store_identity.visible_hash
                    << " immutable_lease_available=1"
                    << " hierarchy_copy_bytes=0 source_facet_scan=0"
                    << " authority=structural_store"
                    << " legacy_output_unchanged=1";
            });
        } else {
            // Authority publication has already crossed the no-replay boundary.
            // Preserve any older derived mirror for diagnostics, but never erase
            // it or attempt an O(facets) repair on this post-publication path.
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_baseline_publish"
                    << " mesh_idx=" << stroke_mesh.mesh_idx
                    << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                    << " result=unavailable"
                    << " reason=committed_store_shared_not_qualified"
                    << " published_commit_revision="
                    << store_result.published_revision.commit_revision
                    << " store_commit_revision="
                    << committed_store_revision.commit_revision
                    << " existing_baseline_preserved=1"
                    << " source_facet_scan=0 fail_closed=1"
                    << " authority=structural_store"
                    << " legacy_output_unchanged=1";
            });
        }
    }
    bool persistent_hierarchy_renderer_staged = false;
    bool persistent_hierarchy_direct_promoted = false;
    bool persistent_hierarchy_active_roots_published = false;
    if (gpu_paint_hierarchy_authority_enabled(hierarchy_stage)) {
        const bool renderer_source_published = hierarchy_store_publication_ok;
        // Committed residency is encoded from the exact structural Store.
        if (renderer_source_published) {
            const SurfacePaintSparseStructuralIdentity
                committed_structural_identity = stroke_mesh.sparse_hierarchy_store.store.identity();
            {
                // Publish the canonical Store's complete non-default L0 set
                // before selecting either the zero-copy direct view or the
                // flat staging fallback. This list is cumulative across every
                // prior stroke and is O(explicit nodes), never O(source facets).
                persistent_hierarchy_active_roots_published =
                    gpu_paint_upload_committed_active_roots(
                        render_mesh, hierarchy_gpu_journal_snapshot,
                        store_result.published_revision.commit_revision,
                        committed_structural_identity.visible_hash);
                // Journal-V2 proves the visible READY result, while the
                // prebuilt touched-root overlay carries the exact canonical
                // Store structure (visible/structure/node-count identity) into
                // the next stroke. Promote the existing GL owner directly: no
                // model-sized buffer allocation/upload and no second fence are
                // required on the LeftUp path. Store remains the canonical CPU
                // authority; this is only a zero-copy renderer residency move.
                persistent_hierarchy_direct_promoted =
                    hierarchy_canonical_rebase_prepared &&
                    m_gpu_paint_stroke_pipeline->
                        promote_persistent_hierarchy_working_ready(
                            stroke_mesh,
                            store_result.published_revision.commit_revision,
                            committed_structural_identity);
            }
            if (persistent_hierarchy_direct_promoted) {
                // A qualified flat Phase-0 image still names the preceding
                // revision. Invalidate only that renderer qualification so the
                // render loop selects the retained promoted view immediately;
                // GL storage remains alive as its immutable physical source.
                gpu_paint_invalidate_mesh_hierarchy(render_mesh);
                persistent_hierarchy_renderer_staged = true;
            } else {
                // Direct promotion is opportunistic. An unusual layered shape,
                // allocation pressure or validation mismatch falls back to the
                // established Store-to-Phase-0 path without weakening commit
                // authority or exposing the compatibility projection.
                (void)gpu_paint_persistent_hierarchy_working_prepare_render_handoff(
                        stroke_mesh.persistent_hierarchy_working, committed_structural_identity);
                persistent_hierarchy_renderer_staged =
                    m_gpu_paint_stroke_pipeline->
                        stage_persistent_hierarchy_preview(
                            render_mesh, stroke_mesh,
                            store_result.published_revision.commit_revision,
                            &hierarchy_gpu_journal_snapshot);
                {
                    // A verified paged READY remains drawable when an optional
                    // flat replacement cannot fit. Keep its exact ownership.
                    const bool handoff_retained = m_gpu_paint_stroke_pipeline->
                        retain_persistent_hierarchy_commit_handoff(
                            stroke_mesh,
                            store_result.published_revision.commit_revision,
                            committed_structural_identity);
                    persistent_hierarchy_renderer_staged =
                        persistent_hierarchy_renderer_staged || handoff_retained;
                }
            }
        } else {
            // Authority already advanced, so retaining renderer qualification
            // for the preceding READY image would expose stale paint. GL object
            // deletion remains deferred to the normal render-thread lifetime.
            gpu_paint_invalidate_mesh_hierarchy(render_mesh);
            gpu_paint_invalidate_committed_active_roots(render_mesh);
        }
    }

    if (m_gpu_paint_stroke_session.working_operation ==
            GpuPaintWorkingOperation::HeightRange &&
        hierarchy_store_publication_ok &&
        stroke_mesh.sparse_hierarchy_store.initialized) {
        const auto& committed_store =
            stroke_mesh.sparse_hierarchy_store.store;
        const GpuPaintPersistentHierarchyGlView final_handoff =
            m_gpu_paint_stroke_pipeline->
                persistent_hierarchy_commit_handoff_view(stroke_mesh);
        const bool exact_final_working =
            final_handoff.resident &&
            final_handoff.publication_verified &&
            final_handoff.root_count == stroke_mesh.source_facet_count &&
            final_handoff.working_revision ==
                stroke_mesh.
                    persistent_hierarchy_commit_handoff_working_revision &&
            final_handoff.logical_hash ==
                committed_store.identity().visible_hash;
        (void)gpu_paint_arm_committed_frame_cache_adoption(
            render_mesh, m_gpu_paint_stroke_session.height_range_preview,
            m_gpu_paint_stroke_session.base_commit_revision,
            committed_store.revision(), committed_store.identity(),
            committed_store.hierarchy().default_state(),
            exact_final_working);
    }

    bool compatibility_background_started = false;
    if ( compatibility_authority_enabled &&
        hierarchy_transaction_changed) {
        // The newly published structural revision supersedes any project-
        // owned producer handed off by an earlier gizmo lifetime. Cancel that
        // producer before starting this revision's local task so the shared
        // per-mesh lane does not spend seconds finishing obsolete work. The
        // current task below remains keyed by the new revision and identity.
        ModelObject* compatibility_object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        ModelVolume* compatibility_volume =
            model_part_volume_for_mesh_index(compatibility_object, mesh_idx);
        Model* compatibility_model = compatibility_object != nullptr ?
            compatibility_object->get_model() : nullptr;
        if (compatibility_model != nullptr &&
            compatibility_volume != nullptr &&
            stroke_mesh.authority_mesh_hash_valid &&
            stroke_mesh.authority_mesh_hash != 0u) {
            GpuPaintAuthorityModelVolumeKey compatibility_key;
                        compatibility_key.annotation_target = gpu_paint_annotation_target();
            compatibility_key.project_identity =
                compatibility_model->id().id;
            compatibility_key.object_id = compatibility_object->id().id;
            compatibility_key.volume_id = compatibility_volume->id().id;
            compatibility_key.mesh_hash = stroke_mesh.authority_mesh_hash;
            gpu_paint_invalidate_project_compatibility(
                compatibility_key);
        }
        // This commit owns the newest Store revision and therefore supersedes
        // any restore-time one-shot chained from a topology prewarm.
        stroke_mesh.hierarchy_compatibility_exact_autostart_pending = false;
        // Latest revision wins without waiting for an older detached worker.
        // Moving the canonical snapshot transfers its node storage in O(1).
        // Direct READY promotion never consumes this CPU snapshot; when the
        // staging fallback ran above it was that encoder's final synchronous
        // consumer. The task captures a history-free shared Store view and
        // therefore cannot race later Store publication or Undo/Redo.
        if (hierarchy_store_publication_ok &&
            compatibility_background_request_ready) {
            // start() cancels the preceding generation only after preserving
            // its shared worker lane. Resetting here first would lose that
            // lane and allow consecutive revisions to run their whole-model
            // compatibility builds concurrently.
            compatibility_background_started =
                gpu_paint_start_hierarchy_compatibility_materialization(
                    stroke_mesh.hierarchy_compatibility_materialization,
                    stroke_mesh.hierarchy_compatibility,
                    stroke_mesh.sparse_hierarchy_store.store,
                    std::move(hierarchy_gpu_journal_snapshot),
                    compatibility_background_request);
        } else {
            stroke_mesh.hierarchy_compatibility_materialization.reset();
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_background_start"
                << " mesh_idx=" << mesh_idx
                << " stroke_id="
                << m_gpu_paint_stroke_session.stroke_id
                << " commit_revision="
                << store_result.published_revision.commit_revision
                << " result="
                << (compatibility_background_started ? "started" :
                                                        "deferred")
                << " projection_mode=legacy_annotation_only"
                << " inherited_baseline="
                << PaintProfiling::bool_flag(
                       compatibility_background_request
                           .inherited_legacy_baseline != nullptr)
                << " latest_revision_wins=1"
                << " gui_materialization=0"
                << " publication_required=1";
        });
    }
    log_elapsed_us("gpu_paint_commit_stage_tail_display_handoff",
                   tail_display_handoff_start);
    const uint64_t page_receipt_update_serial = m_gpu_paint_stroke_session
        .persistent_hierarchy_working_journal.update_serial;
    m_gpu_paint_stroke_session.
            persistent_hierarchy_latest_commit_qualified_serial =
                m_gpu_paint_stroke_session.persistent_hierarchy_update_serial;
    if (m_paint_stroke_active)
        m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::GpuReadback;
    accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
    m_gpu_paint_stroke_pipeline->end_stroke(m_gpu_paint_stroke_session);
    cancel_gpu_paint_preview_stroke();

    // A structural-only sparse change may intentionally publish a revision
    // marker while the explicit compatibility projection has no label delta.
    // The CPU mirror still participates in the authority tuple, so advance its
    // scalar revision before every post-publication early return. No vector is
    // copied here and the Store CAS above remains the only publication point.
    mesh_state.commit_revision =
        store_result.published_revision.commit_revision;

    {
        // The implicit projection contains only one categorical value per
        // source facet. It is useful as a coarse Store index, but querying a
        // touched hierarchy at the facet centroid does not make it an exact
        // TriangleSelector representation. Publishing it here paints entire
        // long/sliver facets and the old code then incorrectly told the exact
        // compatibility candidate that the live selector was synchronized.
        // Keep the selector unchanged until the verified compatibility value
        // crosses update_model_object()'s undo boundary. During that interval
        // the final W2 image above remains the visible Authority source.
        for (size_t index = 0u;
             index < prepared_dirty_source_facets.size(); ++index) {
            const size_t facet_id = static_cast<size_t>(
                prepared_dirty_source_facets[index]);
            // prepare_sparse_root_projection() validated both arrays before
            // the Store CAS. These scalar writes are allocation-free.
            mesh_state.domain_cell_states[facet_id] =
                hierarchy_projection_states[index];
            mesh_state.source_facet_states[facet_id] =
                hierarchy_projection_states[index];
        }
        mesh_state.domain_cell_states_authoritative = false;
        m_gpu_paint_stroke_pipeline->invalidate_preview_working_state(
            stroke_mesh);
        render_mesh.uploaded_domain_cell_states_exact = false;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_store_derived_selector"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << store_request.stroke_seq
                << " result=suppressed_coarse_projection"
                << " reason=hierarchy_authority_requires_exact_compatibility"
                << " persistent_renderer_staged="
                << PaintProfiling::bool_flag(
                       persistent_hierarchy_renderer_staged)
                << " persistent_renderer_direct_promoted="
                << PaintProfiling::bool_flag(
                       persistent_hierarchy_direct_promoted)
                << " committed_active_roots_published="
                << PaintProfiling::bool_flag(
                       persistent_hierarchy_active_roots_published)
                << " committed_active_root_count="
                << render_mesh.committed_active_root_count
                << " sparse_projection_patch_count="
                << prepared_dirty_source_facets.size()
                << " full_mirror_copy=0"
                << " compatibility_candidate_ready="
                << PaintProfiling::bool_flag(
                       stroke_mesh.hierarchy_compatibility_pending != nullptr)
                << " legacy_output_unchanged=1";
        });
        // Queue the detached terminal-page / journal-Store comparison only
        // after every submit-critical handoff. Qualified Page-native operations
        // may retain authority; all other operations keep this exact same work
        // in shadow mode.
        if (hierarchy_store_publication_ok &&
            stroke_mesh.sparse_hierarchy_store.initialized) {
            const auto shadow_owner =
                render_mesh.paged_store_residency != nullptr ?
                    render_mesh.paged_store_residency->
                        canonical_store_owner() : nullptr;
            const bool page_native_operation =
                gpu_paint_working_operation_page_authority_enabled(frozen_working_operation);
            const bool page_authority_rollout_enabled =
                page_native_operation;
            bool page_authority_requested = false;
            try {
                const auto target_receipt =
                    stroke_mesh.sparse_hierarchy_store.store.snapshot_receipt();
                GpuPaintCanonicalPageReceiptShadowReport
                    prepublication_report;
                const auto prepublication_status =
                    gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(
                        stroke_mesh.persistent_hierarchy_working,
                        prepublication_report);
                const bool prepublication_ready =
                    prepublication_status ==
                        GpuPaintCanonicalPageReceiptShadowStatus::Match &&
                    prepublication_report.prepublication_candidate &&
                    prepublication_report.target_page_receipt != nullptr &&
                    prepublication_report.target_page_receipt->valid();
                // The O(1) Page candidate intentionally has no legacy Store
                // identity. If one is present it must match now; otherwise the
                // detached terminal shadow below performs the first strong
                // Store/Page comparison, but only after Page publication has
                // already committed.
                const bool prepublication_identity_match =
                    prepublication_ready &&
                    (!prepublication_report.
                         compatibility_identity_available ||
                     prepublication_report.target_identity ==
                         stroke_mesh.sparse_hierarchy_store.store.identity());
                const GpuPaintCanonicalPageBaseline installed_page_baseline =
                    render_mesh.paged_store_residency != nullptr ?
                        render_mesh.paged_store_residency->page_baseline() :
                        GpuPaintCanonicalPageBaseline {};
                const GpuPaintCanonicalPageBaseline owner_page_baseline =
                    shadow_owner != nullptr ?
                        shadow_owner->current_page_baseline() :
                        GpuPaintCanonicalPageBaseline {};
                const bool prepublication_committed =
                    m_gpu_paint_finalization_page_authority_published &&
                    prepublication_identity_match &&
                    installed_page_baseline.valid() &&
                    owner_page_baseline.valid() &&
                    installed_page_baseline.page_authority &&
                    owner_page_baseline.page_authority &&
                    shadow_owner != nullptr &&
                    shadow_owner->page_authority_active() &&
                    installed_page_baseline.revision ==
                        stroke_mesh.sparse_hierarchy_store.store.revision() &&
                    installed_page_baseline.semantic_identity ==
                        prepublication_report.target_page_identity &&
                    installed_page_baseline.receipt ==
                        prepublication_report.target_page_receipt &&
                    installed_page_baseline.revision ==
                        owner_page_baseline.revision &&
                    installed_page_baseline.semantic_identity ==
                        owner_page_baseline.semantic_identity &&
                    installed_page_baseline.receipt ==
                        owner_page_baseline.receipt &&
                    installed_page_baseline.archive ==
                        owner_page_baseline.archive &&
                    installed_page_baseline.canonical_source ==
                        owner_page_baseline.canonical_source;
                // Store reconciliation may retain Page authority only
                // after the exact terminal Page candidate was independently
                // published. Without that predecessor, this detached receipt is
                // a semantic shadow and must not advance or reject the owner.
                page_authority_requested =
                    page_native_operation &&
                    page_authority_rollout_enabled &&
                    prepublication_committed &&
                    !shadow_owner->page_authority_circuit_broken();
                const auto authority_operation =
                    page_authority_requested ?
                        gpu_paint_canonical_page_authority_operation(frozen_working_operation) :
                        GpuPaintCanonicalPageAuthorityOperation::ShadowOnly;
                PaintProfiling::log_info([&](auto& log) {
                    const bool circuit_broken = shadow_owner != nullptr &&
                        shadow_owner->page_authority_circuit_broken();
                    const char* reason = !page_native_operation ?
                        "operation_not_page_native" :
                        (!page_authority_rollout_enabled ?
                            "rollout_disabled" :
                         shadow_owner == nullptr ? "owner_unavailable" :
                         circuit_broken ? "circuit_broken" :
                         !prepublication_ready ?
                            "prepublication_unavailable" :
                         !prepublication_identity_match ?
                            "prepublication_identity_mismatch" :
                         !prepublication_committed ?
                            "prepublication_not_published" :
                            "qualified_operation_rollout");
                    log << "phase=gpu_paint_page_authority_gate"
                        << " mesh_idx=" << mesh_idx
                        << " stroke_id=" << frozen_stroke_id
                        << " result="
                        << (page_authority_requested ?
                                "terminal_validation_queued" : "shadow_only")
                        << " reason=" << reason
                        << " prepublication_candidate_ready="
                        << PaintProfiling::bool_flag(
                               prepublication_ready)
                        << " prepublication_identity_match="
                        << PaintProfiling::bool_flag(
                               prepublication_identity_match)
                        << " prepublication_compatibility_identity_available="
                        << PaintProfiling::bool_flag(
                               prepublication_report.
                                   compatibility_identity_available)
                        << " prepublication_committed="
                        << PaintProfiling::bool_flag(
                               prepublication_committed)
                        << " journal_full_materialization="
                        << (hierarchy_private_next_consumed ? 0 : 1)
                        << " cpu_store_materialization="
                        << (hierarchy_private_next_consumed ?
                                "private_next_background_completed_before_lift" :
                                "journal_store_fallback")
                        << " authority_publication_order="
                        << (page_authority_requested ?
                            "terminal_page_candidate_then_store_reconcile" :
                            "journal_store_then_shadow_validation")
                        << " fallback_retained=journal_store";
                });
                (void)gpu_paint_persistent_hierarchy_working_begin_page_receipt_shadow(
                    stroke_mesh.persistent_hierarchy_working, target_receipt,
                    stroke_mesh.sparse_hierarchy_store.store.revision(),
                    stroke_mesh.sparse_hierarchy_store.store.identity(),
                    static_cast<uint32_t>(stroke_mesh.source_facet_count),
                    stroke_mesh.sparse_hierarchy_store.store.hierarchy().default_state(),
                    page_receipt_update_serial, authority_operation,
                    shadow_owner);
            } catch (...) {
                GpuPaintCanonicalStoreShadowReport rejection_report;
                const bool authority_rejected =
                    page_authority_requested &&
                    shadow_owner != nullptr;
                if (authority_rejected) {
                    (void)shadow_owner->reject_terminal_page_authority(
                        stroke_mesh.sparse_hierarchy_store.store.revision(),
                        GpuPaintCanonicalPageAuthorityFailureReceiptRejected,
                        rejection_report);
                    gpu_paint_log_canonical_store_shadow(
                        "terminal_receipt_allocation_rejected",
                        stroke_mesh.sparse_hierarchy_store.store.revision(),
                        rejection_report);
                }
                // Shadow receipt allocation must not throw across the already
                // completed Store/history publication boundary.
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_canonical_page_receipt"
                        << " stroke_id=" << stroke_mesh.sparse_hierarchy_store
                               .store.revision().stroke_id
                        << " result=shadow_rejected"
                        << " reason=target_receipt_allocation"
                        << " authority_circuit_broken="
                        << (authority_rejected ? 1 : 0)
                        << " fallback=journal_store"
                        << " authority_unchanged="
                        << (authority_rejected ? 0 : 1)
                        << " history_unchanged=1";
                });
            }
        }
        return GpuPaintAuthorityCommitResult::success();
    }

}

} // namespace Slic3r::GUI
