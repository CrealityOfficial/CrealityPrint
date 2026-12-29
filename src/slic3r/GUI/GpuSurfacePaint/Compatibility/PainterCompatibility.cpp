// P4H-W4 save/slice admission owned by the painter GUI thread.
//
// This adapter owns the GUI-thread boundary between canonical hierarchy
// authority and its derived TriangleSelector / FacetsAnnotation view. It may
// materialize a fully prepared compatibility candidate, but it publishes that
// candidate and the project-level obligation registry only after all fallible
// work succeeds; the final registry and selector transitions are no-throw
// swaps. It also proves save/slice barriers against the same canonical Store,
// annotation token, and topology-bound materialization plan. Lower rollout
// stages and genuinely unclaimed volumes remain on the legacy path.

#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/DisplayCache.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ConversionDisplay.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterProjectSave.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/EntryPreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityEntryImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityPublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityVolumeScope.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/Widgets/StyledDialog.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/ProgressBar.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <new>
#include <vector>
#include <future>
#include <chrono>
#include <thread>
#include <wx/glcanvas.h>
#include <wx/panel.h>
#include <wx/stattext.h>
#include <wx/sizer.h>
#include <wx/utils.h>

namespace Slic3r::GUI {

namespace {

// Native Show/Hide/Enable/Update calls can deliver focus or paint callbacks
// synchronously even without Yield/ShowModal. The painter may not yet have its
// common data or selectors (or may already be releasing them). Suppress canvas
// rendering only for the UI call stack, then let normal frames consume workers.
class GpuPaintConversionUiGuard {
public:
    explicit GpuPaintConversionUiGuard(GLCanvas3D& canvas)
        : m_canvas(canvas), m_rendering_was_enabled(canvas.is_rendering_enabled())
    {
        m_canvas.enable_render(false);
    }
    ~GpuPaintConversionUiGuard()
    {
        m_canvas.enable_render(m_rendering_was_enabled);
        if (m_rendering_was_enabled) {
            m_canvas.set_as_dirty();
            m_canvas.request_extra_frame();
        }
    }
    GpuPaintConversionUiGuard(const GpuPaintConversionUiGuard&) = delete;
    GpuPaintConversionUiGuard& operator=(const GpuPaintConversionUiGuard&) = delete;
private:
    GLCanvas3D& m_canvas;
    bool m_rendering_was_enabled;
};

enum class CompatibilityProducerGate : uint8_t {
    CandidateReady = 0,
    Deferred,
    Rejected
};
bool compatibility_usage_exceeds_budget(
    const SurfacePaintCompatibilityMemoryUsage& required,
    const SurfacePaintCompatibilityBudget& budget) noexcept
{
    return required.materialized_facets > budget.max_materialized_facets ||
        required.nodes > budget.max_nodes ||
        required.leaves > budget.max_leaves ||
        required.leaf_edges > budget.max_leaf_edges ||
        required.stitch_pairs > budget.max_stitch_pairs ||
        required.selector_nibbles > budget.max_selector_nibbles ||
        required.total_accounted_bytes > budget.max_accounted_bytes;
}


CompatibilityProducerGate ensure_compatibility_topology(
    GpuPaintStrokeMeshResources& resources, uint64_t volume_id, uint64_t mesh_hash,
    const char* requester, size_t mesh_index);

// Ensures that one and only one detached producer owns the requested Store
// tuple. This helper never snapshots the hierarchy, scans the mesh, constructs
// a compatibility plan, or waits for a worker on the GUI thread. A Ready task
// transfers its candidate by move; a Running task is reported as Deferred; and
// a missing/stale task is replaced by a worker that snapshots the shared
// immutable Store only after it acquires the per-mesh worker lane.
CompatibilityProducerGate ensure_gpu_paint_compatibility_producer(
    GpuPaintStrokeMeshResources& resources,
    ModelVolume& volume,
    const Slic3r::FacetsAnnotation& annotation,
    SurfacePaintAnnotationTarget annotation_target,
    GpuPaintHierarchyRolloutStage stage,
    uint64_t mesh_hash,
    const SurfacePaintCompatibilityBudget& requested_budget,
    const char* requester,
    size_t mesh_index)
{
    if (!resources.sparse_hierarchy_store.initialized || mesh_hash == 0u)
        return CompatibilityProducerGate::Rejected;

    const SurfacePaintSparseStructuralStore& store =
        resources.sparse_hierarchy_store.store;
    const SurfacePaintRevision target_revision = store.revision();
    const SurfacePaintSparseStructuralIdentity target_identity =
        store.identity();
    const uint64_t volume_id = volume.id().id;

    // Rapid re-entry may recreate Phase-1 resources while the exact task from
    // the preceding close is still owned by the project coordinator. Treat
    // that matching tuple as the one producer instead of starting another
    // model-sized build behind the same worker lane.
    if (!resources.hierarchy_compatibility_materialization.valid() &&
        resources.hierarchy_compatibility_pending == nullptr) {
        ModelObject* object = volume.get_object();
        Model* model = object != nullptr ? object->get_model() : nullptr;
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = annotation_target;
        if (model != nullptr) {
            key.project_identity = model->id().id;
            key.object_id = object->id().id;
            key.volume_id = volume_id;
            key.mesh_hash = mesh_hash;
        }
        std::optional<GpuPaintPageCompatibilityApplicationScope> current_page_scope;
        const auto* render = resources.render_mesh_resources;
        const auto residency = render ? render->paged_store_residency : nullptr;
        const auto page_owner = residency ? residency->canonical_store_owner() : nullptr;
        Plater* current_plater = wxTheApp ? wxGetApp().plater() : nullptr;
        if (model && current_plater && &current_plater->model() == model && page_owner &&
            !render->page_authority_residency_pending && residency->status() == GpuPaintPagedStoreResidencyStatus::Ready) {
            const auto baseline = page_owner->current_page_baseline();
            if (gpu_paint_same_compatibility_page_baseline(baseline, residency->page_baseline()) &&
                baseline.revision == target_revision && baseline.root_count == resources.source_facet_count &&
                baseline.root_count == render->source_facet_count &&
                baseline.revision.mesh_revision == resources.mesh_revision &&
                baseline.revision.domain_revision == resources.domain_revision &&
                baseline.revision.mesh_revision == render->mesh_revision &&
                baseline.revision.domain_revision == render->domain_revision &&
                resources.authority_mesh_hash_valid && resources.authority_mesh_hash_volume_id == volume_id &&
                resources.authority_mesh_hash == mesh_hash && resources.authority_mesh_identity == volume.mesh_ptr())
                current_page_scope.emplace(GpuPaintPageCompatibilityApplicationScope {key, page_owner, baseline,
                    volume.mesh_ptr(), annotation.timestamp(), current_plater->get_active_snapshot_time()});
        }
        GpuPaintHierarchyCompatibilityStatus project_failure =
            GpuPaintHierarchyCompatibilityStatus::InvalidInput;
        const GpuPaintProjectCompatibilityState project_state =
            model != nullptr ?
                gpu_paint_query_project_compatibility(
                    key, target_revision, target_identity,
                    annotation.timestamp(),
                    requested_budget, &project_failure, current_page_scope ? &*current_page_scope : nullptr,
                    &resources.sparse_hierarchy_store, &resources.sparse_hierarchy_page_projection_witness) :
                GpuPaintProjectCompatibilityState::NotOwned;
        if (project_state ==
                GpuPaintProjectCompatibilityState::DeterministicFailure) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result=rejected"
                    << " reason=matching_project_terminal_failure"
                    << " requester=" << requester
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume_id
                    << " commit_revision="
                    << target_revision.commit_revision
                    << " terminal_status="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           project_failure)
                    << " single_producer=1 retry_full_rebuild_allowed=0"
                    << " gui_materialization=0";
            });
            return CompatibilityProducerGate::Rejected;
        }
        if (project_state ==
            GpuPaintProjectCompatibilityState::InFlight) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result=deferred"
                    << " reason=matching_project_coordinator_running"
                    << " requester=" << requester
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume_id
                    << " commit_revision="
                    << target_revision.commit_revision
                    << " single_producer=1 gui_materialization=0";
            });
            return CompatibilityProducerGate::Deferred;
        }
    }

    if (resources.hierarchy_compatibility_pending != nullptr) {
        const GpuPaintHierarchyCompatibilityCandidate& pending =
            *resources.hierarchy_compatibility_pending;
        const bool exact_pending = pending.ready() &&
            pending.volume_id() == volume_id &&
            pending.mesh_hash() == mesh_hash &&
            pending.revision() == target_revision &&
            pending.store_identity() == target_identity &&
            pending.source_annotation_timestamp() != 0u &&
            pending.source_annotation_timestamp() ==
                annotation.timestamp();
        const bool diagnostic_rebuild = exact_pending &&
            pending.requires_full_plan_rebuild();
        if (exact_pending && !diagnostic_rebuild)
            return CompatibilityProducerGate::CandidateReady;

        // A different identity claiming the same logical revision is an
        // invariant conflict, not a stale cache entry. Preserve it for
        // diagnosis and fail closed. An older/newer revision, however, is only
        // a derived unpublished candidate; discard it so it cannot permanently
        // prevent the current Store revision from obtaining a producer.
        if (pending.revision() == target_revision && !diagnostic_rebuild) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result=rejected"
                    << " reason=same_revision_pending_conflict"
                    << " requester=" << requester
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume_id
                    << " commit_revision="
                    << target_revision.commit_revision;
            });
            return CompatibilityProducerGate::Rejected;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=stale_pending_discarded"
                << " reason=" << (diagnostic_rebuild ? "full_verification_requires_complete_plan" : "revision_changed")
                << " requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " pending_commit_revision="
                << pending.revision().commit_revision
                << " target_commit_revision="
                << target_revision.commit_revision
                << " store_retained=1 annotation_unchanged=1 history_mutated=0";
        });
        resources.hierarchy_compatibility_pending.reset();
        resources.hierarchy_compatibility_auto_publish_suppressed = false;
    }

    GpuPaintHierarchyCompatibilityMaterializationSnapshot observation;
    const GpuPaintHierarchyCompatibilityPrewarmStatus task_status =
        gpu_paint_poll_hierarchy_compatibility_materialization(
            resources.hierarchy_compatibility_materialization,
            observation);
    const uint64_t live_annotation_timestamp =
        annotation.timestamp();
    const bool same_store_target =
        task_status != GpuPaintHierarchyCompatibilityPrewarmStatus::Idle &&
        observation.volume_id == volume_id &&
        observation.mesh_hash == mesh_hash &&
        observation.revision == target_revision &&
        observation.store_identity == target_identity;
    const bool exact_target = same_store_target &&
        observation.source_annotation_timestamp != 0u &&
        observation.source_annotation_timestamp ==
            live_annotation_timestamp;

    if (same_store_target && !exact_target) {
        // The Store tuple is unchanged but the legacy Model baseline is not.
        // This is a real history/external mutation, not permission to launch a
        // second producer that would overwrite it. Ask the obsolete worker to
        // retire and leave exact reconciliation to the Model-history path.
        resources.hierarchy_compatibility_materialization.request_cancel();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=rejected"
                << " reason=source_annotation_changed"
                << " requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " commit_revision="
                << target_revision.commit_revision
                << " source_annotation_timestamp="
                << observation.source_annotation_timestamp
                << " live_annotation_timestamp="
                << live_annotation_timestamp
                << " authority_retained=1 gui_materialization=0";
        });
        return CompatibilityProducerGate::Rejected;
    }

    if (exact_target &&
        task_status ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=deferred reason=matching_background_running"
                << " requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " commit_revision="
                << target_revision.commit_revision
                << " single_producer=1 gui_materialization=0";
        });
        return CompatibilityProducerGate::Deferred;
    }

    if (exact_target &&
        task_status == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) {
        std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
        GpuPaintHierarchyCompatibilityReport report;
        uint64_t background_total_us = 0u;
        const GpuPaintHierarchyCompatibilityPrewarmStatus take_status =
            gpu_paint_take_hierarchy_compatibility_materialization(
                resources.hierarchy_compatibility_materialization,
                candidate, report, background_total_us);
        const bool candidate_matches =
            take_status == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
            candidate != nullptr && candidate->ready() &&
            candidate->volume_id() == volume_id &&
            candidate->mesh_hash() == mesh_hash &&
            candidate->revision() == target_revision &&
            candidate->store_identity() == target_identity &&
            candidate->source_annotation_timestamp() != 0u &&
            candidate->source_annotation_timestamp() ==
                live_annotation_timestamp;
        resources.hierarchy_compatibility_materialization.reset();
        if (!candidate_matches)
            return CompatibilityProducerGate::Rejected;
        resources.hierarchy_compatibility_pending = std::move(candidate);
        resources.hierarchy_compatibility_auto_publish_suppressed = false;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=candidate_installed requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " commit_revision="
                << target_revision.commit_revision
                << " background_total_us=" << background_total_us
                << " gui_install_constant_time=1";
        });
        return CompatibilityProducerGate::CandidateReady;
    }

    if (exact_target &&
        task_status == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
        std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> ignored;
        GpuPaintHierarchyCompatibilityReport failed_report;
        uint64_t background_total_us = 0u;
        gpu_paint_take_hierarchy_compatibility_materialization(
            resources.hierarchy_compatibility_materialization, ignored,
            failed_report, background_total_us);
        const SurfacePaintCompatibilityMemoryUsage& required =
            failed_report.materialization_report.required;
        const bool learned_retry_allowed =
            failed_report.status ==
                GpuPaintHierarchyCompatibilityStatus::BudgetExceeded &&
            failed_report.materialization_result ==
                SurfacePaintCompatibilityResult::BudgetExceeded &&
            compatibility_usage_exceeds_budget(required, observation.budget) &&
            !compatibility_usage_exceeds_budget(
                required, observation.retry_ceiling);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=rejected"
                << " reason=single_pass_terminal_failure"
                << " requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " prepare_status="
                << gpu_paint_hierarchy_compatibility_status_name(
                       failed_report.status)
                << " previous_budget_bytes="
                << observation.budget.max_accounted_bytes
                << " requested_budget_bytes="
                << requested_budget.max_accounted_bytes
                << " background_total_us=" << background_total_us
                << " learned_retry_allowed="
                << PaintProfiling::bool_flag(learned_retry_allowed)
                << " retry_ceiling_bytes="
                << observation.retry_ceiling.max_accounted_bytes;
        });
        if (!learned_retry_allowed) {
            const auto& conversion = failed_report.materialization_report;
            if (conversion.streamed_workspace_exceeded)
                BOOST_LOG_TRIVIAL(warning) << "GPU Paint compatibility batch exceeded workspace"
                    << " requester=" << requester << " volume_id=" << volume_id
                    << " batch_nodes=" << conversion.largest_batch_nodes
                    << " peak_batch_bytes=" << conversion.peak_batch_bytes
                    << " workspace_bytes=" << conversion.peak_concurrent_workspace_budget_bytes
                    << " total_budget_bytes=" << observation.budget.max_accounted_bytes;
            return CompatibilityProducerGate::Rejected;
        }

        // The exact report proved only that the initial estimate was low, not
        // that the bounded policy is impossible. The worker lane has already
        // retained this high-water mark; retire the terminal handle and let
        // the normal start tail below launch one enlarged generation. This is
        // never a blind loop: a retry is admitted only when required exceeds
        // the old budget and fits the captured promotion ceiling.
        resources.hierarchy_compatibility_materialization.reset();
    }

    // A task claiming the same revision with a different immutable identity is
    // not an ordinary stale generation. It is an invariant conflict and must
    // fail closed instead of silently replacing one producer with another.
    if (!exact_target &&
        task_status != GpuPaintHierarchyCompatibilityPrewarmStatus::Idle &&
        observation.revision == target_revision &&
        (observation.volume_id != volume_id ||
         observation.mesh_hash != mesh_hash ||
         observation.store_identity != target_identity)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                << " result=rejected reason=same_revision_target_conflict"
                << " requester=" << requester
                << " mesh_idx=" << mesh_index
                << " volume_id=" << volume_id
                << " commit_revision="
                << target_revision.commit_revision;
        });
        return CompatibilityProducerGate::Rejected;
    }

    const auto topology = ensure_compatibility_topology(resources, volume_id, mesh_hash, requester, mesh_index);
    if (topology != CompatibilityProducerGate::CandidateReady) return topology;

    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage = stage;
    request.volume_id = volume_id;
    request.revision = target_revision;
    request.store_identity = target_identity;
    request.mesh_hash = mesh_hash;
    request.source_annotation_timestamp =
        annotation.timestamp();
    request.structural_store_published = true;
    request.has_pending_work = false;
    request.require_live_selector_repair = false;
    request.budget = requested_budget;
    // Inherited composition now produces bounded immutable batches too;
    // its final Unpainted snapshot can use the same streamed plan proof.
    request.prefer_streamed_plan = true;
    if (volume.gpu_paint_legacy_baseline(annotation_target).mesh_hash == mesh_hash)
        request.inherited_legacy_baseline =
            volume.gpu_paint_legacy_baseline(annotation_target).data;
    if (store.hierarchy().default_state() == SurfacePaintState::Inherited &&
        request.inherited_legacy_baseline == nullptr)
        return CompatibilityProducerGate::Rejected;

    const bool started =
        gpu_paint_start_hierarchy_compatibility_materialization(
            resources.hierarchy_compatibility_materialization,
            resources.hierarchy_compatibility, store, std::nullopt, request);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
            << " result=" << (started ? "started" : "rejected")
            << " requester=" << requester
            << " mesh_idx=" << mesh_index
            << " volume_id=" << volume_id
            << " commit_revision=" << target_revision.commit_revision
            << " retry_full_rebuild_allowed=0"
            << " snapshot_source=shared_store_worker"
            << " gui_materialization=0 single_producer=1";
    });
    return started ? CompatibilityProducerGate::Deferred :
                     CompatibilityProducerGate::Rejected;
}

CompatibilityProducerGate ensure_compatibility_topology(
    GpuPaintStrokeMeshResources& resources, uint64_t volume_id, uint64_t mesh_hash,
    const char* requester, size_t mesh_index)
{
    // Exact materialization consumes the immutable topology/canonical cache.
    // A restored Store (and every non-largest model-part volume) may reach this
    // gate before Phase-1's opportunistic prewarm has populated that cache.
    // Start or reuse the topology worker and return Deferred; never reinterpret
    // a missing cache as Legacy and never build it synchronously on this GUI
    // consumer path.
    if (!gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
            resources.hierarchy_compatibility, mesh_hash)) {
        GpuPaintHierarchyCompatibilityPrewarmSnapshot prewarm;
        GpuPaintHierarchyCompatibilityPrewarmStatus prewarm_status =
            gpu_paint_poll_hierarchy_compatibility_prewarm(
                resources.hierarchy_compatibility_prewarm, prewarm);
        const bool exact_prewarm =
            prewarm_status !=
                GpuPaintHierarchyCompatibilityPrewarmStatus::Idle &&
            prewarm.volume_id == volume_id &&
            prewarm.mesh_hash == mesh_hash &&
            prewarm.mesh_revision == resources.mesh_revision &&
            prewarm.facet_count == resources.source_facet_count;

        if (prewarm_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running &&
            exact_prewarm) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result=deferred reason=topology_prewarm_running"
                    << " requester=" << requester
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume_id
                    << " gui_materialization=0 single_producer=1";
            });
            return CompatibilityProducerGate::Deferred;
        }

        if (prewarm_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
            exact_prewarm) {
            const GpuPaintHierarchyCompatibilityStatus install_status =
                gpu_paint_install_hierarchy_compatibility_prewarm(
                    resources.hierarchy_compatibility, prewarm);
            resources.hierarchy_compatibility_prewarm.reset();
            if (install_status !=
                GpuPaintHierarchyCompatibilityStatus::Prepared)
                return CompatibilityProducerGate::Rejected;
        } else if (prewarm_status ==
                       GpuPaintHierarchyCompatibilityPrewarmStatus::Failed &&
                   exact_prewarm) {
            resources.hierarchy_compatibility_prewarm.reset();
            return CompatibilityProducerGate::Rejected;
        } else {
            if (prewarm_status !=
                GpuPaintHierarchyCompatibilityPrewarmStatus::Idle)
                resources.hierarchy_compatibility_prewarm.reset();
            if (resources.facet_topology == nullptr ||
                resources.source_facet_count == 0u ||
                resources.source_facet_count >
                    std::numeric_limits<uint32_t>::max())
                return CompatibilityProducerGate::Rejected;
            const bool prewarm_started =
                gpu_paint_start_hierarchy_compatibility_prewarm(
                    resources.hierarchy_compatibility_prewarm, volume_id,
                    std::static_pointer_cast<
                        const SurfacePaintFacetTopology>(
                            resources.facet_topology),
                    static_cast<uint32_t>(resources.source_facet_count),
                    mesh_hash, resources.mesh_revision);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_producer_gate"
                    << " result="
                    << (prewarm_started ? "deferred" : "rejected")
                    << " reason=topology_prewarm_start"
                    << " requester=" << requester
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume_id
                    << " gui_materialization=0 single_producer=1";
            });
            return prewarm_started ? CompatibilityProducerGate::Deferred :
                                     CompatibilityProducerGate::Rejected;
        }
    }
    return CompatibilityProducerGate::CandidateReady;
}

} // namespace

struct GLGizmoPainterBase::GpuPaintPageCloseState {
    uint64_t generation = 0u, project = 0u, object = 0u, started_us = 0u;
    size_t snapshot = 0u, mesh_index = 0u;
    uint64_t volume = 0u, annotation_timestamp = 0u;
    bool source_installed = false;
    bool page_final_fallback = false;
    bool history_conflict = false;
    GpuPaintHierarchyCompatibilityMaterializationTask page_final_task;
    size_t memory_wait_mesh = std::numeric_limits<size_t>::max();
    uint64_t memory_wait_started_us = 0u, memory_next_probe_us = 0u;
    GpuPaintCanonicalPageBaseline memory_wait_baseline;
    std::shared_ptr<GpuPaintPageMaterializationReport> projection_report;
    std::shared_ptr<GpuPaintPageStoreProjectionWitness> projection_witness;
    std::shared_ptr<const TriangleMesh> mesh;
    GpuPaintCanonicalPageBaseline baseline;
    std::future<std::unique_ptr<GpuPaintSparseHierarchyStoreOwner>> prepared;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    std::unique_ptr<GpuPaintProgressWakeup> wakeup;
    ~GpuPaintPageCloseState() { cancel->store(true, std::memory_order_relaxed); }
};

namespace {

wxString conversion_title(PainterGizmoType tool, bool entering, bool remap)
{
    if (remap) return _L("Updating filament colors");
    if (!entering) return _L("Finishing painting");
    switch (tool) {
    case PainterGizmoType::FDM_SUPPORTS: return _L("Preparing support painting");
    case PainterGizmoType::SEAM:        return _L("Preparing seam painting");
    case PainterGizmoType::FUZZY_SKIN:  return _L("Preparing fuzzy skin painting");
    default:                            return _L("Preparing painting");
    }
}

// Share the import dialog's chrome and controls, but never pump a nested
// event loop here. The paint coordinator owns both the wakeup and input lock.
class PaintProgressDialog final : public StyledDialog {
public:
    PaintProgressDialog(wxWindow* parent, const wxString& title, bool entering, bool remap)
        : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
                       wxCAPTION | (entering && !remap ? wxCLOSE_BOX : 0))
    {
        SetName("gpu_paint_preparation");
        auto* content = new wxBoxSizer(wxVERTICAL);
        m_message = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                     wxDefaultSize, wxST_NO_AUTORESIZE | wxST_ELLIPSIZE_END);
        m_message->SetFont(::Label::Body_14);
        m_message->SetForegroundColour(DialogStyle::Text());
        m_message->SetBackgroundColour(DialogStyle::Surface());
        content->Add(m_message, 0, wxEXPAND | wxBOTTOM, FromDIP(14));
        m_bar = new ::ProgressBar(this, wxID_ANY, GpuPaintConversionDisplay::range);
        m_bar->SetBackgroundColour(DialogStyle::Surface());
        m_bar->SetProgressForedColour(DialogStyle::Divider());
        m_bar->SetProgressBackgroundColour(wxColour("#1FCA63"));
        content->Add(m_bar, 0, wxEXPAND);

        auto* layout = new wxBoxSizer(wxVERTICAL);
        layout->Add(content, 1, wxEXPAND | wxALL, FromDIP(20));
        if (entering || remap) {
            auto* footer = new wxPanel(this);
            DialogStyle::StyleFooter(*footer);
            auto* actions = new wxBoxSizer(wxHORIZONTAL);
            actions->AddStretchSpacer();
            m_cancel = new ::Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
            m_cancel->SetName("gpu_paint_preparation_cancel");
            DialogStyle::StyleAction(*m_cancel);
            m_cancel->SetPaddingSize(FromDIP(wxSize(10, 0)));
            // An in-place palette change is cancellable only after publication.
            m_cancel->Enable(entering);
            actions->Add(m_cancel, 0, wxALIGN_CENTER_VERTICAL);
            actions->AddSpacer(FromDIP(16));
            DialogStyle::SetFooterActions(*footer, actions);
            layout->Add(footer, 0, wxEXPAND);
        }
        SetDialogContentSizer(layout, m_cancel != nullptr, HeaderSize::Compact);
        set_progress(0, _L("Preparing painting data. Please wait."));
        fit_content();
    }

    void enable_cancel(bool enabled)
    {
        if (m_cancel) m_cancel->Enable(enabled);
    }

    void set_progress(int value, const wxString& message)
    {
        if (m_message->GetLabelText() != message) {
            m_message->SetLabelText(message);
            m_message->SetToolTip(message);
        }
        m_bar->SetValue(value);
        if (IsShown()) Update();
    }

    void complete()
    {
        m_bar->SetValue(GpuPaintConversionDisplay::range);
        Update();
    }

private:
    void fit_content()
    {
        // Reserve a stable line. A translated stage change must not move Cancel.
        m_message->SetMinSize(wxSize(FromDIP(336), -1));
        if (m_cancel) m_cancel->SetMinSize(FromDIP(wxSize(72, 24)));
        m_bar->SetHeight(FromDIP(6));
        Fit();
        Layout();
    }

    void on_dpi_changed(const wxRect&) override
    {
        fit_content();
        RefreshDialogChrome();
    }

    wxStaticText* m_message = nullptr;
    ::ProgressBar* m_bar = nullptr;
    ::Button* m_cancel = nullptr;
};

} // namespace

struct GLGizmoPainterBase::GpuPaintConversionState {
    explicit GpuPaintConversionState(GLCanvas3D& owner) : canvas(owner) {}
    GLCanvas3D& canvas;
    bool entering = false, completion_queued = false, rejected = false;
    bool filament_remap = false;
    enum class RemapFrame { Preparing, RedrawRequested, Drawn };
    RemapFrame remap_frame = RemapFrame::Preparing;
    bool awaiting_scene = false, awaiting_publication = false;
    bool scene_presented = false, cancel_requested = false;
    bool entry_failed = false;
    PaintEntryIssue entry_issue = PaintEntryIssue::Preparation;
    uint64_t scene_present_count = 0u, scene_wait_started_us = 0u;
    uint64_t scene_wait_last_log_us = 0u;
    GpuPaintSceneWait scene_wait;
    uint64_t project = 0u, object = 0u;
    size_t completed = 0u, total = 1u;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = Clock::now();
    GpuPaintConversionDisplay display;
    PaintProgressDialog* dialog = nullptr;
    std::unique_ptr<wxWindowDisabler> disabler;
    std::unique_ptr<GpuPaintProgressWakeup> wakeup;

    void show_if_due()
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
        if (!dialog || !display.reveal(elapsed)) return;
        const GpuPaintConversionUiGuard guard(canvas);
        dialog->CentreOnParent();
        dialog->Show();
        if (!dialog || !dialog->IsShown()) return;
        dialog->Update();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_conversion result=shown entering=" << entering
                << " object_id=" << object << " elapsed_ms=" << elapsed.count();
        });
    }

    void close_dialog(bool completed = false)
    {
        if (!dialog) return;
        const GpuPaintConversionUiGuard guard(canvas);
        auto* closing = std::exchange(dialog, nullptr);
        if (completed && closing->IsShown()) closing->complete();
        disabler.reset();
        closing->Hide();
        closing->Destroy();
    }
    ~GpuPaintConversionState() {
        wakeup.reset();
        close_dialog();
    }
};

bool GLGizmoMmuSegmentation::filament_remap_pending() const
{
    return m_filament_remap_requests.pending() || m_filament_remap_applying ||
           (m_gpu_paint_conversion && m_gpu_paint_conversion->filament_remap);
}

bool GLGizmoMmuSegmentation::hold_filament_remap_frame() const
{
    if (m_state != On) return false;
    if (m_filament_remap_applying) return true;
    const auto& state = m_gpu_paint_conversion;
    if (!state || !state->filament_remap || !state->entering) return false;

    // Called at the end of a normal canvas frame, never during offscreen capture.
    // A worker finishing on the GUI timer alone does not prove the new palette
    // has been drawn. Let the timer recheck the mesh receipts after this pass.
    using Frame = GpuPaintConversionState::RemapFrame;
    if (state->remap_frame == Frame::RedrawRequested && !m_gpu_paint_resources_dirty &&
        !m_triangle_selectors.empty() && !m_gpu_paint_entry_abort_pending)
        state->remap_frame = Frame::Drawn;
    return true;
}

GLGizmoPainterBase::GpuPaintConversionProgress
GLGizmoPainterBase::gpu_paint_conversion_progress() const
{
    if (!m_gpu_paint_conversion) return {};
    const auto& s = *m_gpu_paint_conversion;
    return {true, s.entering, s.completed, s.total,
        s.entering ? "entering" :
        (s.awaiting_scene ? "scene_display" :
         (s.awaiting_publication ? "publishing" : "finishing"))};
}

void GLGizmoPainterBase::begin_gpu_paint_conversion(bool entering)
{
    if (entering) {
        // Tool switches may open the next painter before the old 50 ms poll.
        // Release the old window disabler BEFORE creating the new one; nested
        // disablers otherwise let the old close re-enable the new painter.
        for (auto type : {GLGizmosManager::MmuSegmentation, GLGizmosManager::FdmSupports,
                          GLGizmosManager::Seam, GLGizmosManager::FuzzySkin, GLGizmosManager::SimplePaint}) {
            auto* painter = dynamic_cast<GLGizmoPainterBase*>(m_parent.get_gizmos_manager().get_gizmo(type));
            if (painter && painter != this && painter->gpu_paint_scene_handoff_pending())
                painter->finish_gpu_paint_conversion();
        }
    }
    if (m_gpu_paint_conversion && m_gpu_paint_conversion->entering == entering) {
        m_gpu_paint_conversion->completion_queued = false;
        return;
    }
    const GpuPaintConversionUiGuard guard(m_parent);
    const auto* mmu = dynamic_cast<const GLGizmoMmuSegmentation*>(this);
    const bool remap = mmu && mmu->filament_remap_pending();
    auto* plater = wxGetApp().plater();
    // Publication and re-import belong to the same palette edit. Keep the
    // disabler, dialog and wakeup alive across the synchronous scene reload.
    if (entering && remap && m_gpu_paint_conversion && m_gpu_paint_conversion->filament_remap) {
        const auto state = m_gpu_paint_conversion;
        const int selected = m_parent.get_selection().get_object_idx();
        if (plater && plater->model().id().id == state->project && selected >= 0 &&
            size_t(selected) < plater->model().objects.size() &&
            plater->model().objects[size_t(selected)]->id().id == state->object) {
            gpu_paint_finish_compact_transfer(m_parent, false);
            state->entering = m_gpu_paint_entry_conversion_active = true;
            state->completion_queued = false;
            state->dialog->enable_cancel(true);
            update_gpu_paint_conversion(0u, 1u, _L("Preparing GPU painting data..."));
            try {
                gpu_paint_begin_compact_entry_transfer(m_parent, plater->model(), *plater->model().objects[size_t(selected)]);
                begin_gpu_paint_entry_transaction();
            } catch (const std::bad_alloc&) {
                abort_gpu_paint_entry(true);
                return;
            }
            if (!state->wakeup->StartOnce(50)) abort_gpu_paint_entry(false);
            return;
        }
    }
    finish_gpu_paint_conversion();
    const int index = m_parent.get_selection().get_object_idx();
    if (!plater || index < 0 || size_t(index) >= plater->model().objects.size()) return;
    auto state = std::make_shared<GpuPaintConversionState>(m_parent);
    state->entering = entering;
    state->filament_remap = remap;
    state->project = plater->model().id().id;
    state->object = plater->model().objects[size_t(index)]->id().id;
    if (entering && gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation)
        gpu_paint_begin_compact_entry_transfer(m_parent, plater->model(),
            *plater->model().objects[size_t(index)]);
    state->dialog = new PaintProgressDialog(plater, conversion_title(get_painter_type(), entering, remap),
                                            entering, remap);
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const std::weak_ptr<GpuPaintConversionState> weak = state;
    const auto cancel_entry = [this, lifetime, weak] {
        const auto current = weak.lock();
        if (lifetime.expired() || !current || current != m_gpu_paint_conversion ||
            !current->entering || current->cancel_requested) return;
        current->cancel_requested = true;
        m_gpu_paint_entry_abort_pending = true;
        m_gpu_paint_entry_import_failed = true;
        cancel_gpu_paint_entry_imports();
        current->dialog->enable_cancel(false);
        update_gpu_paint_conversion(current->completed, current->total, _L("Cancelling painting preparation..."));
        if (current->wakeup) current->wakeup->StartOnce(50);
    };
    state->dialog->Bind(wxEVT_BUTTON, [cancel_entry](wxCommandEvent&) { cancel_entry(); }, wxID_CANCEL);
    state->dialog->Bind(wxEVT_CLOSE_WINDOW, [cancel_entry](wxCloseEvent& event) {
        cancel_entry();
        if (event.CanVeto()) event.Veto();
    });
    state->dialog->Bind(wxEVT_CHAR_HOOK, [cancel_entry](wxKeyEvent& event) {
        if (event.GetKeyCode() == WXK_ESCAPE) cancel_entry(); else event.Skip();
    });
    state->wakeup = std::make_unique<GpuPaintProgressWakeup>(
        [this, lifetime, weak](const GpuPaintProgressDelivery&) {
            if (lifetime.expired() || weak.expired()) return;
            wxGetApp().CallAfter([this, lifetime, weak] {
                if (lifetime.expired()) return;
                const auto expected = weak.lock();
                if (expected && expected == m_gpu_paint_conversion) {
                    advance_gpu_paint_conversion();
                    // Some waits (e.g. mesh preparation) have no new progress.
                    if (!lifetime.expired() && expected == m_gpu_paint_conversion)
                        expected->show_if_due();
                }
            });
        });
    m_gpu_paint_entry_conversion_active = entering;
    m_gpu_paint_conversion = state;
    if (entering) try {
        // Capture before the first strict importer as well: cancelling a later
        // volume must retire the first volume's newly imported native owner.
        begin_gpu_paint_entry_transaction();
    } catch (const std::bad_alloc&) {
        abort_gpu_paint_entry(true);
    }
    // Block input immediately even when a short conversion never shows a dialog.
    // Passing a hidden window to Cocoa's modal disabler would show it immediately.
#ifdef __WXOSX__
    state->disabler = std::make_unique<wxWindowDisabler>();
#else
    state->disabler = std::make_unique<wxWindowDisabler>(state->dialog);
#endif
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_conversion result=started entering=" << entering
            << " object_id=" << state->object << " progress_units=stages"
            << " native_ui_render_guard=1";
    });
    if (!state->wakeup->StartOnce(50)) {
        if (entering) abort_gpu_paint_entry(false);
        else finish_gpu_paint_conversion();
    }
}

void GLGizmoPainterBase::update_gpu_paint_conversion(
    size_t completed, size_t total, const wxString& message)
{
    if (!m_gpu_paint_conversion) return;
    const GpuPaintConversionUiGuard guard(m_parent);
    const auto keep_alive = m_gpu_paint_conversion;
    auto& state = *keep_alive;
    state.completed = completed; state.total = std::max(size_t(1u), total);
    using Stage = GpuPaintConversionDisplay::Stage;
    const Stage stage = state.filament_remap ? (state.entering ? Stage::RemapIn : Stage::RemapOut) :
                        state.entering ? Stage::Prepare :
                        (state.awaiting_scene || state.awaiting_publication) ? Stage::Publish : Stage::Finish;
    state.dialog->set_progress(state.display.advance(completed, state.total, stage), message);
    // A synchronous geometry/import stage may not dispatch a timer event.
    // A final progress report may immediately close, so let the poll check it.
    if (completed < state.total) state.show_if_due();
}

bool GLGizmoPainterBase::gpu_paint_scene_handoff_pending() const
{
    return m_gpu_paint_conversion && m_gpu_paint_conversion->awaiting_scene;
}

bool GLGizmoPainterBase::gpu_paint_project_publication_barrier_pending(
    uint64_t project_identity) const noexcept
{
    // A non-MMU painter can already have published all its data when it
    // goes Off. Hold navigation until the exit frame too: Home hides the
    // Prepare canvas and would prevent that frame from ever being drawn.
    if (m_gpu_paint_conversion && m_gpu_paint_conversion->project == project_identity &&
        (m_gpu_paint_conversion->entering || m_gpu_paint_conversion->awaiting_publication ||
         (m_state == Off && m_gpu_paint_conversion->awaiting_scene)))
        return true;
    // A terminal Page obligation can move back to the active painter when
    // native Scene staging is unavailable. Keep project consumers behind that
    // local close, including a rejected attempt that retains unpublished Page
    // authority for an explicit retry.
    if (m_state != On ||
        (!m_gpu_paint_page_close && !m_gpu_paint_page_legacy_materialization_required))
        return false;
    const ModelObject* object = m_c && m_c->selection_info() ?
        m_c->selection_info()->model_object() : nullptr;
    return object && object->get_model() &&
        object->get_model()->id().id == project_identity;
}

bool GLGizmoPainterBase::begin_gpu_paint_scene_handoff(bool stage_only)
{
    if (gpu_paint_scene_handoff_pending() ||
        (m_gpu_paint_conversion && m_gpu_paint_conversion->awaiting_publication))
        return true;
    const bool mandatory_page_scene = stage_only &&
        m_gpu_paint_page_legacy_materialization_required &&
        gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation;
    // Stage a Page-native display before the painter releases its GL owners.
    // Admission is all-or-nothing across model parts; every proof is checked
    // before the first resource move, while compatibility projection remains
    // a project-lifetime CPU continuation.
    bool page_native_staged = false;
    size_t published_receipts_reused = 0u, page_obligations_staged = 0u;
    const char* stage_failure = "scope";
    if (gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation &&
        m_gpu_paint_resources != nullptr && m_gpu_paint_resources->mesh_count() != 0u) {
        Plater* plater = wxGetApp().plater();
        ModelObject* object = m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
        if (plater != nullptr && object != nullptr && object->get_model() != nullptr) {
            stage_failure = "display_preflight";
            struct PageExitCandidate {
                ModelVolume* volume = nullptr;
                GpuPaintMeshResources* render = nullptr;
                GpuPaintStrokeMeshResources* stroke = nullptr;
                std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
                GpuPaintCanonicalPageBaseline baseline;
                uint64_t mesh_hash = 0u;
                size_t mesh_idx = 0u;
                bool already_published = false;
                GpuPaintAuthorityCompatibilityReceipt publication;
            };
            std::vector<PageExitCandidate> candidates;
            size_t mesh_idx = 0u, model_part_count = 0u;
            bool preflight_ok = true;
            for (ModelVolume* volume : object->volumes) {
                if (volume == nullptr || !volume->is_model_part()) continue;
                ++model_part_count;
                auto* render = m_gpu_paint_resources->mesh(static_cast<int>(mesh_idx));
                auto* stroke = gpu_paint_stroke_mesh(static_cast<int>(mesh_idx));
                if (render == nullptr || stroke == nullptr ||
                    !render->paged_store_residency ||
                    !stroke->authority_mesh_hash_valid ||
                    stroke->authority_mesh_hash == 0u ||
                    stroke->authority_mesh_hash_volume_id != volume->id().id ||
                    stroke->authority_mesh_identity.get() != volume->mesh_ptr().get()) {
                    preflight_ok = false;
                    ++mesh_idx;
                    continue;
                }
                auto owner = render->paged_store_residency->canonical_store_owner();
                const auto baseline = owner ? owner->current_page_baseline() :
                    GpuPaintCanonicalPageBaseline {};
                if (!owner || !baseline.valid() ||
                    baseline.root_count != render->source_facet_count ||
                    baseline.root_count != volume->mesh().facets_count() ||
                    !gpu_paint_can_stage_page_scene_handoff(
                        m_parent, plater->model(), *object, *volume,
                        stroke->authority_mesh_hash, baseline, owner, *render)) {
                    preflight_ok = false;
                    ++mesh_idx;
                    continue;
                }
                PageExitCandidate candidate;
                candidate.volume = volume; candidate.render = render; candidate.stroke = stroke;
                candidate.owner = std::move(owner); candidate.baseline = baseline;
                candidate.mesh_hash = stroke->authority_mesh_hash; candidate.mesh_idx = mesh_idx;
                candidate.already_published = gpu_paint_page_publication_current(
                    *volume, *stroke, candidate.owner, baseline, &candidate.publication);
                candidates.push_back(std::move(candidate));
                ++mesh_idx;
            }
            if (preflight_ok && model_part_count != 0u &&
                candidates.size() == model_part_count) {
                bool coordinator_ok = true;
                stage_failure = "project_handoff";
                std::vector<GpuPaintAuthorityModelVolumeKey> accepted_page_keys;
                accepted_page_keys.reserve(candidates.size());
                for (const auto& candidate : candidates) {
                    // An unchanged Published Page already has a durable exact
                    // receipt. Moving its display must not start a new producer.
                    if (candidate.already_published) continue;
                    GpuPaintAuthorityModelVolumeKey key;
                    key.annotation_target = gpu_paint_annotation_target();
                    key.project_identity = plater->model().id().id;
                    key.object_id = object->id().id;
                    key.volume_id = candidate.volume->id().id;
                    key.mesh_hash = candidate.mesh_hash;
                    auto topology = candidate.stroke->facet_topology;
                    GpuPaintPreparedPageCompatibility prepared;
                    const bool has_prepared = take_gpu_paint_page_preparation_for_scene(
                        static_cast<int>(candidate.mesh_idx), prepared);
                    bool newly_accepted = false;
                    if (!gpu_paint_handoff_page_compatibility_to_project(
                            key, candidate.baseline, candidate.owner,
                            candidate.stroke->hierarchy_compatibility_prewarm,
                            topology, candidate.volume->mesh_ptr(),
                            candidate.stroke->hierarchy_compatibility,
                            gpu_paint_target_annotation(*candidate.volume).timestamp(),
                            plater->get_active_snapshot_time(), &newly_accepted,
                            has_prepared ? &prepared : nullptr)) {
                        coordinator_ok = false;
                        break;
                    }
                    if (newly_accepted) accepted_page_keys.push_back(key);
                }
                if (!coordinator_ok) {
                    for (const auto& key : accepted_page_keys)
                        gpu_paint_cancel_page_compatibility_handoff(key);
                } else {
                    stage_failure = "native_move";
                    size_t staged = 0u;
                    for (const auto& candidate : candidates) {
                        if (gpu_paint_stage_page_scene_handoff(
                                m_parent, plater->model(), *object,
                                *candidate.volume, candidate.mesh_hash,
                                candidate.baseline, candidate.owner,
                                *candidate.render))
                            ++staged;
                    }
                    if (staged == candidates.size()) {
                        page_native_staged = true;
                        for (const auto& candidate : candidates) {
                            if (!candidate.already_published) { ++page_obligations_staged; continue; }
                            ++published_receipts_reused;
                            gpu_paint_record_compact_scene_publication(m_parent, plater->model(), *object,
                                *candidate.volume, candidate.mesh_hash, candidate.baseline,
                                candidate.publication.store_identity, candidate.publication.annotation_token);
                        }
                    } else {
                        for (const auto& key : accepted_page_keys)
                            gpu_paint_cancel_page_compatibility_handoff(key);
                        for (const auto& candidate : candidates)
                            gpu_paint_cancel_page_scene_handoff(
                                m_parent, candidate.volume->id().id);
                    }
                }
            }
        }
    }
    if (mandatory_page_scene && !page_native_staged) {
        // Keep the painter and its only complete colour derivative alive.
        // The caller may run the bounded legacy consumer fallback while On;
        // a failed fallback cancels that request and permits an explicit retry.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_two_stage_exit result=page_display_not_staged"
                << " reason=" << stage_failure
                << " painter_retained=1 close_obligation_retained=1 complete_frame_ack=0";
        });
        return false;
    }
    if (page_native_staged) {
        m_gpu_paint_page_legacy_materialization_required = false;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_two_stage_exit"
                << " result=page_display_staged"
                << " compatibility_projection=" << (page_obligations_staged ? "project_coordinator" : "published_receipt")
                << " page_obligations_staged=" << page_obligations_staged
                << " published_receipts_reused=" << published_receipts_reused
                << " allocation_bytes=0 upload_bytes=0 authority_retained=1";
        });
    }
    if (stage_only && page_native_staged) {
        // Page ownership has moved, but the scene still needs one complete
        // presented frame before the painter's conversion barrier can close.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_two_stage_exit"
                << " result=page_display_staged_waiting_scene"
                << " compatibility_projection=project_coordinator"
                << " complete_frame_confirmation=required";
        });
    }
    begin_gpu_paint_conversion(false);
    const auto state = m_gpu_paint_conversion;
    if (!state) return false;
    state->awaiting_scene = true;
    state->completion_queued = true;
    state->scene_present_count = m_parent.gpu_paint_scene_present_count();
    state->scene_wait_started_us = PaintProfiling::timestamp_us();
    state->scene_wait = {};
    update_gpu_paint_conversion(950u, 1000u, _L("Preparing scene display..."));
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_conversion result=waiting_scene entering=0"
            << " object_id=" << state->object
            << " after_present_count=" << state->scene_present_count;
    });
    m_parent.set_as_dirty(); m_parent.request_extra_frame();
    if (!state->wakeup->StartOnce(50)) finish_gpu_paint_conversion();
    return true;
}

void GLGizmoPainterBase::finish_gpu_paint_conversion(bool completed)
{
    if (m_gpu_paint_conversion && m_gpu_paint_conversion->entering)
        finish_gpu_paint_entry_transaction(completed);
    m_gpu_paint_entry_conversion_active = false;
    if (!m_gpu_paint_conversion) return;
    auto state = std::move(m_gpu_paint_conversion);
    if (!state->entering || !completed)
        gpu_paint_finish_compact_transfer(m_parent, state->entering);
    if (!completed && state->entering) {
        cancel_gpu_paint_entry_imports();
        m_gpu_paint_entry_handoff_pending.clear();
    }
    if (completed && state->entering) release_gpu_paint_entry_scene_cache();
    if (state->filament_remap && state->entering) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_filament_display result=" << (completed ? "ready" : "cancelled")
                << " object_id=" << state->object;
        });
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
    }
    // CallAfter/poll may still have a shared state on its stack. Release the UI
    // and input barrier now, independently of that last reference's lifetime.
    state->wakeup.reset();
    state->close_dialog(completed);
    if (state->awaiting_scene || state->awaiting_publication)
        gpu_paint_resume_project_compatibility_publication();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_conversion result=" << (completed ? "ready" : "cancelled")
            << " entering=" << state->entering << " object_id=" << state->object
            << " scene_presented=" << (completed && state->scene_presented)
            << " scene_present_count=" << m_parent.gpu_paint_scene_present_count()
            << " presented_frame_serial=" << m_parent.gpu_paint_scene_presented_frame_serial()
            << " scene_wait_us=" << (state->awaiting_scene ?
                PaintProfiling::timestamp_us() - state->scene_wait_started_us : 0u);
    });
}

void GLGizmoPainterBase::notify_gpu_paint_entry_failure(PaintEntryIssue issue, const char* stage) const
{
    // Entry failed before the snapshot or after rollback. Keep the original
    // cause across teardown and report only the latest attempt.
    const char* cause = "preparation";
    std::string message;
    switch (issue) {
    case PaintEntryIssue::History:
        cause = "history";
        message = _u8L("The painting could not be verified against the current history. Your painting is retained. In Prepare, return to the last working history state and reopen the painting tool.");
        break;
    case PaintEntryIssue::Display:
        cause = "display";
        message = _u8L("The painting preview could not be prepared. Your painting is retained. Reopen the painting tool. If this continues, try turning off GPU-accelerated painting in Preferences in Prepare.");
        break;
    case PaintEntryIssue::Unverified:
        cause = "unverified";
        message = _u8L("The painting data could not be verified. Your painting is retained. Wait for pending tasks to finish, then reopen the painting tool.");
        break;
    case PaintEntryIssue::DeviceLimit:
        cause = "device_headroom";
        message = _u8L("There is not enough graphics memory to display this model for painting. Your painting is still in this project. Close other graphics applications and reopen the tool.");
        break;
    case PaintEntryIssue::ResourceLimit:
        cause = "resource_admission";
        message = gpu_paint_acceleration_enabled() ?
            _u8L("Not enough memory to open the painting tool. Your painting is retained. Close other applications and try again, or select a smaller model.") :
            _u8L("Not enough memory to open this model for CPU painting. Your painting is retained. Close other applications and try again, or enable GPU-accelerated painting in Preferences if available.");
        break;
    case PaintEntryIssue::Preparation:
        message = _u8L("Painting could not be prepared. Your painting is retained. Select the model in Prepare and open the painting tool again.");
        break;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_entry_import result=returned_to_scene"
            << " reason=" << (issue == PaintEntryIssue::ResourceLimit || issue == PaintEntryIssue::DeviceLimit ?
                              "resource_admission" : "preparation_rejected")
            << " cause=" << cause
            << " selector_expansion_blocked=1 annotation_unchanged=1 history_mutated=0 auto_retry=0";
    });
    auto* plater = wxGetApp().plater();
    if (!plater) return;
    // The detailed painting profiler is off in release packages. Record only
    // failed attempts here. Never acquire a GL context or probe device support
    // during rollback, and never let diagnostics prevent the user's warning.
    try {
        const auto& objects = plater->model().objects;
        const int index = m_parent.get_selection().get_object_idx();
        const auto* object = index >= 0 && size_t(index) < objects.size() ? objects[size_t(index)] : nullptr;
        uint64_t facets = 0;
        if (object)
            for (const auto* volume : object->volumes)
                if (volume && volume->is_model_part())
                    facets += volume->mesh().facets_count();

        const auto host = surface_paint_query_host_memory();
        const auto ledger = surface_paint_host_memory().stats();
        const auto& gl = OpenGLManager::get_gl_info();
        BOOST_LOG_TRIVIAL(warning) << "phase=paint_entry_failure cause=" << cause
            << " stage=" << stage << " target=" << unsigned(gpu_paint_annotation_target())
            << " backend=" << (gpu_paint_acceleration_enabled() ? "gpu" : "cpu")
            << " object_id=" << (object ? object->id().id : 0) << " source_facets=" << facets
            << " host_available_valid=" << host.available_valid << " host_available_bytes=" << host.available_bytes
            << " host_total_bytes=" << host.total_bytes << " ledger_used_bytes=" << ledger.used_bytes
            << " ledger_limit_bytes=" << ledger.limit_bytes
            << " vendor=\"" << gl.get_vendor() << "\" renderer=\"" << gl.get_renderer()
            << "\" gl_version=\"" << gl.get_version() << "\"";
    } catch (...) {
        // A low-memory entry failure may also prevent formatting the log.
    }
    plater->get_notification_manager()->push_paint_issue(NotificationType::GpuPaintEntryStatus, message);
}

void GLGizmoPainterBase::abort_gpu_paint_entry(PaintEntryIssue issue)
{
    if (m_gpu_paint_entry_abort_pending) return;
    m_gpu_paint_entry_abort_pending = true;
    m_gpu_paint_entry_import_failed = true;
    if (m_gpu_paint_conversion && m_gpu_paint_conversion->entering) {
        auto& state = *m_gpu_paint_conversion;
        state.cancel_requested = true;
        state.entry_failed = true;
        state.entry_issue = issue;
        cancel_gpu_paint_entry_imports();
        state.dialog->enable_cancel(false);
        if (state.wakeup) state.wakeup->StartOnce(50);
        return;
    }
    // Keep the barrier until the next GUI turn. Do not destroy selectors or
    // resources in the middle of update_data()/renderer iteration.
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const auto generation = m_gpu_paint_callback_generation;
    wxGetApp().CallAfter([this, lifetime, generation, issue] {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
            m_state != On || !m_gpu_paint_entry_abort_pending) return;
        {
            // Off performs rollback while the barrier is still held. The
            // aborted entry must not create a LeavingGizmo snapshot that
            // would truncate the just-restored redo branch.
            Plater::SuppressSnapshots suppress(wxGetApp().plater());
            m_parent.get_gizmos_manager().reset_all_states();
            finish_gpu_paint_conversion(false);
        }
        notify_gpu_paint_entry_failure(issue, "deferred_rollback");
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
    });
}

bool GLGizmoPainterBase::cancel_and_drain_gpu_paint_entry()
{
    cancel_gpu_paint_entry_imports();
    bool done = !GpuPaintAuthorityEntryImport::worker_pending();
    for (auto& resources : m_gpu_paint_stroke_resources) {
        resources.hierarchy_compatibility_prewarm.request_cancel();
        resources.hierarchy_compatibility_materialization.request_cancel();
        GpuPaintHierarchyCompatibilityPrewarmSnapshot prewarm;
        GpuPaintHierarchyCompatibilityMaterializationSnapshot materialization;
        done &= gpu_paint_poll_hierarchy_compatibility_prewarm(resources.hierarchy_compatibility_prewarm, prewarm) !=
            GpuPaintHierarchyCompatibilityPrewarmStatus::Running;
        done &= gpu_paint_poll_hierarchy_compatibility_materialization(resources.hierarchy_compatibility_materialization, materialization) !=
            GpuPaintHierarchyCompatibilityPrewarmStatus::Running;
        auto* mesh = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(resources.mesh_idx) : nullptr;
        if (mesh) for (auto& residency : {mesh->paged_store_residency, mesh->page_authority_residency_pending})
            if (residency) done &= residency->cancel_preparation_and_poll();
    }
    return done && m_parent.make_current_for_postinit();
}

void GLGizmoPainterBase::advance_gpu_paint_conversion(bool allow_deferred_history_import)
{
    const auto state = m_gpu_paint_conversion;
    if (!state) return;
    if (state->cancel_requested) {
        // The cancelled worker owns its frozen source and private output until
        // it retires. Keep the modal barrier until that memory is released;
        // opening CPU painting must never overlap this rejected working set.
        // Undo/redo calls update_data() while the manager is serializing.
        // reset_all_states() is a no-op then, so keep the barrier and retry
        // after deserialization instead of leaving the scene hidden.
        if (m_parent.get_gizmos_manager().is_serializing() || !cancel_and_drain_gpu_paint_entry()) {
            if (state->wakeup) state->wakeup->StartOnce(50);
            return;
        }
        {
            Plater::SuppressSnapshots suppress(wxGetApp().plater());
            m_parent.get_gizmos_manager().reset_all_states();
            finish_gpu_paint_conversion(false);
        }
        // An async cancellation may finish after the original project closed.
        const auto* owner = wxGetApp().plater();
        if (state->entry_failed && owner && owner->model().id().id == state->project &&
            std::any_of(owner->model().objects.begin(), owner->model().objects.end(),
                [&](const ModelObject* object) { return object && object->id().id == state->object; }))
            notify_gpu_paint_entry_failure(state->entry_issue, "conversion_rollback");
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        return;
    }
    if (m_gpu_paint_entry_abort_pending) return;
    auto* plater = wxGetApp().plater();
    if (state->awaiting_scene) {
        // Off retires painter resources, not this UI barrier. Do not rely on
        // selection/common gizmo data, which deactivation may already clear.
        const bool same_object = plater && plater->model().id().id == state->project &&
            std::any_of(plater->model().objects.begin(), plater->model().objects.end(),
                [&](const ModelObject* object) { return object && object->id().id == state->object; });
        const auto* current = dynamic_cast<GLGizmoPainterBase*>(m_parent.get_gizmos_manager().get_current());
        if (!same_object || plater->get_current_canvas3D() != &m_parent ||
            (current && current != this && current->get_state() == On)) {
            // A project replacement or explicit switch to Preview/another
            // painter invalidates this scene receipt. Never lock a hidden UI.
            finish_gpu_paint_conversion(); return;
        }
        // Home can leave get_current_canvas3D() pointing to a hidden view.
        // Bound only the display wait, never a live stroke or Page publication.
        using SceneResult = GpuPaintSceneWait::Result;
        const auto* canvas = m_parent.get_wxglcanvas();
        const auto result = state->scene_wait.poll(m_state == Off,
            m_parent.gpu_paint_scene_presented_after(state->scene_present_count),
            canvas && canvas->IsShownOnScreen(), GpuPaintSceneWait::Clock::now());
        if (result != SceneResult::Waiting) {
            state->scene_presented = result == SceneResult::Presented;
            state->awaiting_scene = false;
            state->awaiting_publication = true;
            update_gpu_paint_conversion(1000u, 1000u,
                _L("Publishing painting data..."));
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_conversion result="
                    << (state->scene_presented ? "scene_presented_waiting_publication" : "scene_display_deferred")
                    << " reason=" << (state->scene_presented ? "presented" :
                        result == SceneResult::Hidden ? "hidden" : "timeout")
                    << " scene_wait_us=" << PaintProfiling::timestamp_us() - state->scene_wait_started_us
                    << " project_id=" << state->project
                    << " object_id=" << state->object
                    << " presented_frame_serial=" << m_parent.gpu_paint_scene_presented_frame_serial()
                    << " page_pending="
                    << PaintProfiling::bool_flag(gpu_paint_project_page_state(state->project) !=
                                                  GpuPaintProjectPageState::NotRequired);
            });
            // The coordinator waits for awaiting_scene to clear before it may
            // publish. Keep the UI barrier until the real Page state settles.
            gpu_paint_resume_project_compatibility_publication();
            m_parent.set_as_dirty(); m_parent.request_extra_frame();
            m_parent.schedule_extra_frame(0);
            if (!state->wakeup->StartOnce(50)) finish_gpu_paint_conversion();
            return;
        }
        const uint64_t now_us = PaintProfiling::timestamp_us();
        if (state->scene_wait_last_log_us == 0u ||
            now_us - state->scene_wait_last_log_us >= 1000000u) {
            state->scene_wait_last_log_us = now_us;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_conversion result=scene_poll_waiting"
                    << " object_id=" << state->object
                    << " painter_state=" << (m_state == Off ? "off" : "on")
                    << " rendering_enabled=" << PaintProfiling::bool_flag(m_parent.is_rendering_enabled())
                    << " frame_serial=" << m_parent.gpu_paint_scene_frame_serial()
                    << " presented_frame_serial=" << m_parent.gpu_paint_scene_presented_frame_serial()
                    << " after_present_count=" << state->scene_present_count
                    << " present_count=" << m_parent.gpu_paint_scene_present_count()
                    << " scene_wait_us=" << now_us - state->scene_wait_started_us;
            });
        }
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        // Wake the existing owner-thread render path explicitly; dirty flags
        // alone need not schedule canvas idle work while the native conversion
        // window owns focus. This request never acknowledges a frame.
        m_parent.schedule_extra_frame(0);
        if (!state->wakeup->StartOnce(50)) finish_gpu_paint_conversion();
        return;
    }
    if (state->awaiting_publication) {
        // The painter is already Off, but this modeless dialog remains the
        // project-level safety barrier. Consumer actions are held by the same
        // coordinator predicate until every exact Page entry is published.
        const bool same_project = plater && plater->model().id().id == state->project;
        const bool same_canvas = plater && plater->get_current_canvas3D() == &m_parent;
        const bool same_object = same_project && std::any_of(
            plater->model().objects.begin(), plater->model().objects.end(),
            [&](const ModelObject* object) {
                return object && object->id().id == state->object;
            });
        const auto page_state = same_project ?
            gpu_paint_project_page_state(state->project) :
            GpuPaintProjectPageState::Failed;
        if (!same_project || !same_canvas || !same_object ||
            page_state == GpuPaintProjectPageState::Failed ||
            page_state == GpuPaintProjectPageState::Superseded) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_conversion result=publication_failed"
                    << " project_id=" << state->project
                    << " page_state=" << static_cast<unsigned>(page_state)
                    << " page_authority_retained=1 consumer_blocked=1";
            });
            finish_gpu_paint_conversion(false); return;
        }
        if (page_state == GpuPaintProjectPageState::NotRequired) {
            finish_gpu_paint_conversion(true); return;
        }
        update_gpu_paint_conversion(1000u, 1000u,
            _L("Publishing painting data..."));
        gpu_paint_resume_project_compatibility_publication();
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        m_parent.schedule_extra_frame(0);
        if (!state->wakeup->StartOnce(50)) finish_gpu_paint_conversion();
        return;
    }
    const int index = m_parent.get_selection().get_object_idx();
    if (m_state != On || !plater || plater->model().id().id != state->project ||
        index < 0 || size_t(index) >= plater->model().objects.size() ||
        plater->model().objects[size_t(index)]->id().id != state->object) {
        finish_gpu_paint_conversion(); return;
    }
    const auto wait = [&] {
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        if (m_gpu_paint_conversion == state && !state->wakeup->StartOnce(50)) {
            if (state->entering) abort_gpu_paint_entry(false);
            else finish_gpu_paint_conversion();
        }
    };
    if (!state->entering) {
        if (m_gpu_paint_queue.failed ||
            (!state->completion_queued && !m_gpu_paint_queue_deactivation &&
             !m_gpu_paint_deferred_deactivation && !m_gpu_paint_page_close)) {
            finish_gpu_paint_conversion(); return;
        }
        const size_t total = 1u + 3u * m_gpu_paint_stroke_resources.size();
        const auto close = m_gpu_paint_page_close;
        const size_t completed = close ? 1u + 3u * close->mesh_index +
            (close->baseline.valid() ? (close->source_installed ? 2u : 1u) : 0u) : 0u;
        update_gpu_paint_conversion(completed, total,
            close ? _L("Converting painting data...") : _L("Completing paint strokes..."));
        wait(); return; // Existing commit/close coordinator owns publication.
    }
    // History loads the gizmo before publishing its final Registry receipt.
    // Capture that completed epoch, never the transient deserialize cursor.
    if (m_parent.get_gizmos_manager().is_serializing()) { wait(); return; }
    try { begin_gpu_paint_entry_transaction(); }
    catch (const std::bad_alloc&) { abort_gpu_paint_entry(true); return; }
    if (m_gpu_paint_resources_dirty || m_gpu_paint_history_reconcile_retry_pending) { wait(); return; }
    if (!m_parent.make_current_for_postinit()) { wait(); return; }
    if (state->filament_remap && !wxGetApp().get_shader("mm_gouraud")) {
        abort_gpu_paint_entry(PaintEntryIssue::Display);
        return;
    }
    if (m_gpu_paint_legacy_import_deferred_for_history) {
        if (!gpu_paint_entry_deferred_import_may_resume(
                m_gpu_paint_legacy_import_deferred_for_history, allow_deferred_history_import)) {
            wait(); return;
        }
        // The timer owns this continuation, after Model serialization. Rebuild
        // only transient stroke resources; retain geometry and the exact Model.
        resume_gpu_paint_legacy_import_for_edit();
        if (m_gpu_paint_entry_abort_pending) return;
        if (m_gpu_paint_history_reconcile_retry_pending) { wait(); return; }
    }
    // Poll CPU imports without rebuilding selectors, BVHs or GL resources.
    // The 50 ms wakeup continues even when the mouse and camera are idle.
    if (advance_gpu_paint_entry_imports()) { wait(); return; }
    if (m_gpu_paint_entry_abort_pending) return;
    bool pending = false, rejected = state->rejected || m_gpu_paint_entry_import_failed;
    size_t ready = 0u;
    for (auto& resources : m_gpu_paint_stroke_resources) {
        bool mesh_pending = false;
        auto* mesh = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(resources.mesh_idx) : nullptr;
        bool handoff_pending = false;
        bool handoff_adopted = false;
        // A Scene -> Painter transfer owns the exact Page revision and may
        // arrive before the ordinary entry residency is staged. Consume it
        // independently; otherwise conversion finish retires the only
        // history-bearing owner as unused.
        if (mesh && gpu_paint_compact_entry_transfer_pending(m_parent) &&
            gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation &&
            resources.authority_mesh_hash_valid && plater && index >= 0 &&
            size_t(index) < plater->model().objects.size()) {
            const auto* object = plater->model().objects[size_t(index)];
            if (object != nullptr) {
                for (const auto* volume : object->volumes) {
                    if (volume == nullptr || volume->id().id != resources.authority_mesh_hash_volume_id ||
                        volume->mesh_ptr().get() != resources.authority_mesh_identity.get())
                        continue;
                    const auto store_identity = resources.sparse_hierarchy_store.initialized ?
                        resources.sparse_hierarchy_store.store.identity() :
                        SurfacePaintSparseStructuralIdentity {};
                    std::vector<uint64_t> history_volume_ids, history_mesh_signatures;
                    if (!prepare_gpu_paint_history_identity(history_volume_ids, history_mesh_signatures)) {
                        abort_gpu_paint_entry(PaintEntryIssue::History); return;
                    }
                    const bool entry_handoff_was_pending =
                        resources.mesh_idx >= 0 &&
                        size_t(resources.mesh_idx) < m_gpu_paint_entry_handoff_pending.size() &&
                        m_gpu_paint_entry_handoff_pending[size_t(resources.mesh_idx)];
                    handoff_adopted = gpu_paint_consume_compact_entry_transfer(
                        m_parent, plater->model(), *object, *volume,
                        resources.authority_mesh_hash, store_identity, *mesh,
                        &handoff_pending);
                    if (handoff_adopted ||
                        (entry_handoff_was_pending && !handoff_pending)) {
                        if (resources.mesh_idx >= 0 &&
                            size_t(resources.mesh_idx) < m_gpu_paint_entry_handoff_pending.size())
                            m_gpu_paint_entry_handoff_pending[size_t(resources.mesh_idx)] = false;
                        if (!handoff_adopted && entry_handoff_was_pending)
                            m_gpu_paint_entry_import_failed = true;
                    }
                    if (handoff_adopted) {
                        const auto residency = mesh->paged_store_residency;
                        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
                        const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline {};
                        auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(resources.mesh_idx) : nullptr;
                        if (!mirror || !owner || owner->page_authority_circuit_broken() ||
                            !baseline.valid() ||
                            baseline.revision.mesh_revision != resources.mesh_revision ||
                            baseline.revision.domain_revision != resources.domain_revision ||
                            baseline.root_count != resources.source_facet_count ||
                            !residency->matches(baseline.revision, baseline.semantic_identity)) {
                            abort_gpu_paint_entry(PaintEntryIssue::History); return;
                        }
                        const uint64_t previous_revision = mirror->commit_revision;
                        const bool value_published = gpu_paint_page_publication_current(
                            *volume, resources, owner, baseline);
                        // Editing epoch only: preceding CPU selector/colors are
                        // still unavailable until an exact CPU projection arrives.
                        mirror->commit_revision = baseline.revision.commit_revision;
                        mirror->selector_state_deferred = true;
                        mirror->has_mixed_state = true;
                        resources.authority_baseline_initialized = false;
                        // The runtime restore token describes the live Model,
                        // not automatically the newer displayed Page. Preserve
                        // it only when the exact Published registry lease proved
                        // they are the same current value.
                        resources.authority_annotation_token_valid = value_published;
                        if (value_published)
                            resources.authority_annotation_token_commit_revision = baseline.revision.commit_revision;
                        else
                            m_gpu_paint_page_legacy_materialization_required = true;
                        publish_gpu_paint_history_identity(std::move(history_volume_ids), std::move(history_mesh_signatures));
                        if (resources.mesh_idx >= 0 && size_t(resources.mesh_idx) < m_gpu_paint_entry_page_seed_pending.size())
                            m_gpu_paint_entry_page_seed_pending[size_t(resources.mesh_idx)] = false;
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_entry_context result=restored volume_id=" << volume->id().id
                                << " previous_edit_revision=" << previous_revision
                                << " commit_revision=" << baseline.revision.commit_revision
                                << " cpu_mirror_exact=0 history_size=" << owner->history_size()
                                << " published_page_exact=" << (value_published && baseline.page_authority)
                                << " published_store_projection_exact=" << (value_published && !baseline.page_authority)
                                << " owner_kind=" << static_cast<unsigned>(owner->current()->kind())
                                << " page_authority=" << baseline.page_authority
                                << " compatibility_close_required=" << !value_published;
                        });
                    }
                    mesh_pending |= handoff_pending;
                    break;
                }
            }
        }
        if (mesh && mesh->paged_store_residency) {
            const auto status = mesh->paged_store_residency->poll();
            mesh_pending |= status == GpuPaintPagedStoreResidencyStatus::Pending;
            if (status == GpuPaintPagedStoreResidencyStatus::Rejected ||
                (status == GpuPaintPagedStoreResidencyStatus::Ready && !mesh->paged_store_residency->view().resident)) {
                abort_gpu_paint_entry(PaintEntryIssue::Display); return;
            }
            if (!handoff_pending && status == GpuPaintPagedStoreResidencyStatus::Ready && resources.mesh_idx >= 0 &&
                size_t(resources.mesh_idx) < m_gpu_paint_entry_page_seed_pending.size() &&
                m_gpu_paint_entry_page_seed_pending[size_t(resources.mesh_idx)]) {
                const auto owner = mesh->paged_store_residency->canonical_store_owner();
                const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
                // Initial Store projection has no Page-native request tuple.
                // page_baseline() exposes the receipt actually held by this
                // Ready residency for both Store and Page-native staging.
                const auto display = mesh->paged_store_residency->page_baseline();
                const auto& store = resources.sparse_hierarchy_store.store;
                const bool exact_seed = baseline.valid() && baseline.compatibility_identity_available &&
                    baseline.compatibility_identity == store.identity() && baseline.revision == store.revision() &&
                    baseline.default_state == SurfacePaintState::Unpainted && baseline.root_count == resources.source_facet_count &&
                    baseline.receipt == display.receipt && baseline.archive == display.archive && owner->history_size() == 0u;
                m_gpu_paint_entry_page_seed_pending[size_t(resources.mesh_idx)] = false;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_entry_import result=" << (exact_seed ? "page_seed_verified" : "page_seed_rejected")
                        << " volume_id=" << resources.authority_mesh_hash_volume_id
                        << " target=" << unsigned(gpu_paint_annotation_target())
                        << " initial_history_entries=" << (owner ? owner->history_size() : 0u);
                });
                if (!exact_seed) {
                    // The original annotation and complete CPU Store still
                    // agree. A failed disposable Page owner cannot admit input.
                    abort_gpu_paint_entry(PaintEntryIssue::Unverified);
                    return;
                }
            }
            // Lazy reentry draws only a provisional source body while exact
            // Page/compact display is preparing. Keep that behind the existing
            // entry dialog until an actual complete frame has been drawn.
            // CPU fallback materializes the selector and leaves this gate.
            if (status == GpuPaintPagedStoreResidencyStatus::Ready && mesh->paged_store_residency->view().resident &&
                resources.mesh_idx >= 0 && size_t(resources.mesh_idx) < m_triangle_selectors.size() &&
                (m_triangle_selectors[size_t(resources.mesh_idx)]->has_deferred_state() ||
                 m_triangle_selectors[size_t(resources.mesh_idx)]->source_geometry_deferred() ||
                 (m_cpu_facet_state_mirror && m_cpu_facet_state_mirror->mesh(resources.mesh_idx) &&
                  m_cpu_facet_state_mirror->mesh(resources.mesh_idx)->selector_state_deferred)))
                mesh_pending |= !mesh->last_render_used_gpu || mesh->last_render_provisional;
        }
        GpuPaintHierarchyCompatibilityPrewarmSnapshot prewarm;
        const auto topology = gpu_paint_poll_hierarchy_compatibility_prewarm(
            resources.hierarchy_compatibility_prewarm, prewarm);
        GpuPaintHierarchyCompatibilityMaterializationSnapshot materialization;
        const auto compatibility = gpu_paint_poll_hierarchy_compatibility_materialization(
            resources.hierarchy_compatibility_materialization, materialization);
        const bool publication_rejected = resources.hierarchy_compatibility_pending &&
            resources.hierarchy_compatibility_auto_publish_suppressed;
        if (topology == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed ||
            compatibility == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed || publication_rejected) {
            abort_gpu_paint_entry(PaintEntryIssue::Unverified); return;
        }
        // Renderer consumes Ready workers and publishes candidates on the GUI
        // thread. Keep the entry barrier until those handoffs have completed.
        mesh_pending |= topology == GpuPaintHierarchyCompatibilityPrewarmStatus::Running ||
            topology == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
            compatibility == GpuPaintHierarchyCompatibilityPrewarmStatus::Running ||
            compatibility == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
            resources.hierarchy_compatibility_exact_autostart_pending ||
            (resources.hierarchy_compatibility_pending != nullptr && !publication_rejected);
        pending |= mesh_pending;
        if (!mesh_pending) ++ready;
    }
    if (m_gpu_paint_entry_abort_pending) return;
    if (!pending && gpu_paint_compact_entry_transfer_pending(m_parent))
        pending = true;
    state->rejected = rejected;
    update_gpu_paint_conversion(3u + ready, 3u + m_gpu_paint_stroke_resources.size(),
        _L("Preparing GPU painting data..."));
    if (!pending) {
        // A CPU fallback for one volume cannot hide a missing display owner on
        // another. Deferred selectors may admit input only after an exact frame.
        for (size_t i = 0u; i < m_triangle_selectors.size(); ++i) {
            const auto* selector = m_triangle_selectors[i].get();
            const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(int(i)) : nullptr;
            if (!selector || (!selector->has_deferred_state() && !selector->source_geometry_deferred() &&
                              (!mirror || !mirror->selector_state_deferred))) continue;
            const auto* mesh = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(i)) : nullptr;
            if (!mesh || !mesh->paged_store_residency ||
                mesh->paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
                !mesh->paged_store_residency->view().resident ||
                !mesh->last_render_used_gpu || mesh->last_render_provisional) {
                abort_gpu_paint_entry(PaintEntryIssue::Display); return;
            }
        }
        if (rejected && !m_gpu_paint_entry_cpu_fallback) {
            abort_gpu_paint_entry(PaintEntryIssue::Unverified);
            return;
        }
        using Frame = GpuPaintConversionState::RemapFrame;
        if (state->filament_remap && state->remap_frame != Frame::Drawn) {
            if (m_triangle_selectors.empty()) {
                abort_gpu_paint_entry(PaintEntryIssue::Display);
                return;
            }
            if (state->remap_frame == Frame::Preparing) {
                // Reject images captured during import. Request a real draw even
                // for eager selectors that complete synchronously in data_changed.
                if (m_gpu_paint_resources) {
                    for (size_t i = 0; i < m_gpu_paint_resources->mesh_count(); ++i)
                        if (auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(i)))
                            gpu_paint_invalidate_remap_display_cache(*mesh);
                }
                state->remap_frame = Frame::RedrawRequested;
            }
            wait();
            return;
        }
        finish_gpu_paint_conversion(true);
        auto* notifications = plater->get_notification_manager();
        notifications->close_notification_of_type(NotificationType::GpuPaintEntryStatus);
        if (m_gpu_paint_entry_cpu_fallback)
            notifications->push_notification(NotificationType::GpuPaintEntryStatus,
                NotificationManager::NotificationLevel::PrintInfoNotificationLevel,
                _u8L("You can continue painting. Parts that cannot use GPU acceleration are using the CPU. Your painting is retained."));
        return;
    }
    wait();
}

bool GLGizmoPainterBase::gpu_paint_page_publication_current(const ModelVolume& volume,
    const GpuPaintStrokeMeshResources& resources,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    GpuPaintAuthorityCompatibilityReceipt* receipt) const
{
    const auto* plater = wxGetApp().plater();
    const auto* object = volume.get_object();
    if (!plater || !object || object->get_model() != &plater->model() ||
        !resources.authority_mesh_hash_valid || !resources.authority_mesh_hash ||
        resources.authority_mesh_hash_volume_id != volume.id().id ||
        resources.authority_mesh_identity != volume.mesh_ptr() ||
        resources.authority_mesh_hash_mesh_revision != resources.mesh_revision ||
        baseline.root_count != volume.mesh().facets_count() ||
        baseline.root_count != resources.source_facet_count ||
        baseline.revision.mesh_revision != resources.mesh_revision ||
        baseline.revision.domain_revision != resources.domain_revision ||
        !resources.authority_annotation_token_valid || !resources.authority_annotation_token ||
        resources.authority_annotation_token_volume_id != volume.id().id ||
        resources.authority_annotation_token_commit_revision != baseline.revision.commit_revision ||
        resources.model_annotation_timestamp == 0u ||
        resources.model_annotation_timestamp != gpu_paint_target_annotation(volume).timestamp())
        return false;
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = gpu_paint_annotation_target();
    key.project_identity = object->get_model()->id().id;
    key.object_id = object->id().id; key.volume_id = volume.id().id;
    key.mesh_hash = resources.authority_mesh_hash;
    return gpu_paint_page_close_publication_current(
        gpu_paint_authority_project_registry(key.annotation_target), key,
        owner, baseline, resources.authority_annotation_token, receipt);
}

bool GLGizmoPainterBase::gpu_paint_page_compatibility_close_required() const
{
    // A successful native move already belongs to Scene/project. A second
    // deactivation request must let the painter turn Off, so publication can
    // run after the required current Scene frame instead of deadlocking On.
    if (gpu_paint_scene_handoff_pending()) return false;
    const auto* plater = wxGetApp().plater();
    if (!plater || !m_gpu_paint_resources) return false;
    for (const auto& resources : m_gpu_paint_stroke_resources) {
        const auto* render = m_gpu_paint_resources->mesh(resources.mesh_idx);
        const auto owner = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        if (!baseline.valid() || !baseline.page_authority) continue;
        const ModelVolume* volume = nullptr;
        for (const auto* object : plater->model().objects) {
            if (!object) continue;
            for (const auto* part : object->volumes)
                if (part && part->id().id == resources.authority_mesh_hash_volume_id) { volume = part; break; }
            if (volume) break;
        }
        if (!volume || !gpu_paint_page_publication_current(*volume, resources, owner, baseline))
            return true;
    }
    return false;
}

bool GLGizmoPainterBase::gpu_paint_compatibility_close_required() const
{
    if (gpu_paint_page_compatibility_close_required()) return true;
    for (const auto& resources : m_gpu_paint_stroke_resources) {
        if (resources.sparse_hierarchy_store.initialized &&
            (resources.hierarchy_compatibility.requires_compatibility_publication() ||
             resources.hierarchy_compatibility_pending != nullptr ||
             resources.hierarchy_compatibility_materialization.valid() ||
             resources.hierarchy_compatibility_prewarm.valid())) return true;
    }
    return false;
}

void GLGizmoPainterBase::cancel_gpu_paint_page_close()
{
    cancel_gpu_paint_page_preparation("close_cancelled");
    if (m_gpu_paint_page_close) {
        m_gpu_paint_page_close->cancel->store(true, std::memory_order_relaxed);
        if (m_gpu_paint_page_close->source_installed) {
            if (auto* resources = gpu_paint_stroke_mesh(static_cast<int>(m_gpu_paint_page_close->mesh_index))) {
                resources->hierarchy_compatibility_materialization.request_cancel();
                resources->hierarchy_compatibility_pending.reset();
                resources->hierarchy_compatibility_auto_publish_suppressed = true;
                resources->hierarchy_compatibility_exact_autostart_pending = false;
            }
        }
    }
    m_gpu_paint_page_close.reset(); // Detached promise future destruction never joins.
}

void GLGizmoPainterBase::advance_gpu_paint_page_close()
{
    if (m_gpu_paint_queue_deactivation && m_gpu_paint_page_history_navigation_pending &&
        m_gpu_paint_history_reconcile_progress.terminal_proof_rejected) {
        // An unknown Model/history proof cannot publish the preceding visible
        // owner over the restored Model. Reject this close request explicitly,
        // rather than leaving its conversion dialog waiting forever.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_close result=rejected reason=history_annotation_rejected"
                << " page_owner_retained=1 annotation_fallback=0 auto_retry=0";
        });
        cancel_gpu_paint_page_close();
        auto cancelled_deactivation = std::move(m_gpu_paint_queue_deactivation);
        cancelled_deactivation.cancel();
        if (const auto* plater = wxGetApp().plater())
            gpu_paint_cancel_project_page_actions(plater->model().id().id);
        finish_gpu_paint_conversion();
        return;
    }
    if (!m_gpu_paint_queue_deactivation ||
        (!m_gpu_paint_page_legacy_materialization_required && !m_gpu_paint_page_close &&
         !gpu_paint_compatibility_close_required()) ||
        m_state != On || gpu_paint_finalization_active() || !m_gpu_paint_queue.pending.empty() ||
        m_gpu_paint_stroke_session.active || m_gpu_paint_page_history_navigation_pending)
        return;
    cancel_gpu_paint_idle_cold_history("page_close");
    auto* plater = wxGetApp().plater();
    ModelObject* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!plater || !object || !object->get_model() || object->id() != m_old_mo_id) {
        cancel_gpu_paint_page_close();
        auto cancelled_deactivation = std::move(m_gpu_paint_queue_deactivation);
        cancelled_deactivation.cancel();
        if (plater)
            gpu_paint_cancel_project_page_actions(plater->model().id().id);
        finish_gpu_paint_conversion();
        return;
    }
    const auto fail = [&](const char* reason, bool low_memory = false) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_close result=rejected reason=" << reason
                << " annotation_target=" << unsigned(gpu_paint_annotation_target())
                << " page_owner_retained=1 annotation_fallback=0 auto_retry=0";
        });
        BOOST_LOG_TRIVIAL(warning) << "GPU Paint close rejected target="
            << unsigned(gpu_paint_annotation_target()) << " reason=" << reason
            << " low_memory=" << low_memory << " painting_retained=1";
        const bool saving = m_gpu_paint_queue_deactivation.purpose() == GpuPaintDeferredActionPurpose::SaveProject;
        // Closing the same Page cannot repair a rejected history proof. Do
        // not offer an exit-and-retry loop or suggest a filesystem error.
        const bool history_conflict = saving && m_gpu_paint_page_close && m_gpu_paint_page_close->history_conflict;
        const bool save_notified = saving && !history_conflict && plater->gpu_paint_project_save().notify_prepare_failure();
        cancel_gpu_paint_page_close();
        auto cancelled_deactivation = std::move(m_gpu_paint_queue_deactivation);
        cancelled_deactivation.cancel();
        if (plater && plater->model().id().id != 0u)
            gpu_paint_cancel_project_page_actions(plater->model().id().id);
        finish_gpu_paint_conversion();
        if (!save_notified)
            plater->get_notification_manager()->push_paint_issue(NotificationType::GpuPaintFinishStatus,
                history_conflict ?
                    _u8L("The painting could not be verified. No file was written. Keep the project open, return to the last working undo or redo step, and try Save As again.") :
                low_memory ?
                    _u8L("Not enough memory to finish painting. Keep this project open. Close other applications and try finishing the painting again.") :
                    _u8L("Painting could not be finished. Keep this project open. Wait for processing to finish and try again."));
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
    };
    try {
        if (!m_gpu_paint_page_close) {
            auto state = std::make_shared<GpuPaintPageCloseState>();
            state->generation = m_gpu_paint_callback_generation;
            state->project = object->get_model()->id().id; state->object = object->id().id;
            state->snapshot = plater->get_active_snapshot_time();
            state->started_us = PaintProfiling::timestamp_us();
            const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
            const std::weak_ptr<GpuPaintPageCloseState> weak = state;
            // Deadline thread only posts. All identity checks, publication and
            // callbacks run on the GUI thread, independently of model redraws.
            state->wakeup = std::make_unique<GpuPaintProgressWakeup>(
                [this, lifetime, weak](const GpuPaintProgressDelivery&) {
                    if (lifetime.expired() || weak.expired()) return;
                    wxGetApp().CallAfter([this, lifetime, weak] {
                        if (lifetime.expired()) return;
                        auto expected = weak.lock();
                        if (!expected || m_gpu_paint_page_close != expected) return;
                        advance_gpu_paint_page_close();
                    });
                });
            m_gpu_paint_page_close = std::move(state);
            begin_gpu_paint_conversion(false);
        }
        const auto state = m_gpu_paint_page_close;
        if (state->generation != m_gpu_paint_callback_generation ||
            state->project != object->get_model()->id().id || state->object != object->id().id ||
            state->snapshot != plater->get_active_snapshot_time()) { fail("stale_scope"); return; }
        const auto wait = [&](int delay_ms = 50) {
            if (!state->wakeup->StartOnce(delay_ms)) fail("wakeup_failed");
        };
        size_t index = 0u;
        ModelVolume* volume = nullptr;
        for (auto* part : object->volumes) {
            if (!part || !part->is_model_part()) continue;
            if (index++ == state->mesh_index) { volume = part; break; }
        }
        if (!volume) {
            m_gpu_paint_page_legacy_materialization_required = false;
            auto continuation = std::move(m_gpu_paint_queue_deactivation);
            const auto conversion = m_gpu_paint_conversion;
            if (conversion) conversion->completion_queued = true;
            const auto generation = state->generation, project_id = state->project, object_id = state->object;
            const auto snapshot_time = state->snapshot;
            const uint64_t stroke_id = m_paint_stroke_id;
            const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_close result=ready elapsed_us=" << PaintProfiling::timestamp_us() - state->started_us
                    << " model_published=1 page_history_retained=1";
            });
            // A successful close resolves a finish error, but must not hide a cancelled last stroke.
            plater->get_notification_manager()->close_notification_of_type(NotificationType::GpuPaintFinishStatus);
            cancel_gpu_paint_page_close();
            wxGetApp().CallAfter([this, lifetime, conversion, generation, project_id, object_id, snapshot_time, stroke_id,
                                    continuation = std::move(continuation)] {
                if (lifetime.expired() || (conversion && conversion != m_gpu_paint_conversion)) {
                    continuation.cancel();
                    return;
                }
                auto* current_plater = wxGetApp().plater();
                auto* current = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
                if (!current_plater || !current || !current->get_model() || m_state != On ||
                    generation != m_gpu_paint_callback_generation || current->id().id != object_id ||
                    current->get_model()->id().id != project_id || m_paint_stroke_id != stroke_id ||
                    current_plater->get_active_snapshot_time() != snapshot_time ||
                    m_gpu_paint_page_legacy_materialization_required || m_gpu_paint_stroke_session.active ||
                    gpu_paint_finalization_active() || !m_gpu_paint_queue.pending.empty()) {
                    if (conversion == m_gpu_paint_conversion) finish_gpu_paint_conversion();
                    continuation.cancel();
                    return;
                }
                // Erase-all remains inside the painter. It needs exact Model
                // publication and its pre-clear Undo snapshot, never a Scene
                // frame whose qualification requires this painter to be Off.
                complete_gpu_paint_deferred_action(continuation);
                if (!lifetime.expired() && m_state == On && gpu_paint_scene_handoff_pending()) {
                    // The scene handoff owns the close barrier until a
                    // complete frame and final project publication arrive.
                    PaintProfiling::log_info([](auto& log) {
                        log << "phase=gpu_paint_conversion result=scene_handoff_retained"
                            << " reason=publication_barrier";
                    });
                }
            });
            return;
        }
        const int mesh_idx = static_cast<int>(state->mesh_index);
        auto* resources = gpu_paint_stroke_mesh(mesh_idx);
        auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        if (m_gpu_paint_resources && m_gpu_paint_renderer) {
            bool history_cached = false;
            for (size_t i = 0u; i < m_gpu_paint_resources->mesh_count(); ++i) {
                const auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(i));
                history_cached = history_cached ||
                    (mesh && !mesh->compact_display_history_cache.empty());
            }
            if (history_cached) {
                if (!m_parent.make_current_for_postinit()) { wait(); return; }
                // A consumer for one volume must not compete with another
                // volume's disposable history display. Preserve active frames.
                for (size_t i = 0u; i < m_gpu_paint_resources->mesh_count(); ++i) {
                    const auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(i));
                    if (mesh) m_gpu_paint_renderer->discard_compact_display_history_cache(*mesh);
                }
            }
        }
        auto owner = render && render->paged_store_residency ? render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto current = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        if (!current.valid()) {
            if (owner || state->baseline.valid()) { fail("page_owner_changed"); return; }
            // Non-Page GPU strokes can also leave an asynchronous annotation
            // producer behind. Normal exit must wait for and publish it too.
            if (resources && resources->sparse_hierarchy_store.initialized &&
                (resources->hierarchy_compatibility.requires_compatibility_publication() ||
                 resources->hierarchy_compatibility_materialization.valid() ||
                 resources->hierarchy_compatibility_prewarm.valid() ||
                 resources->hierarchy_compatibility_pending)) {
                if (!resources->authority_mesh_hash_valid ||
                    resources->authority_mesh_hash_volume_id != volume->id().id ||
                    resources->authority_mesh_identity.get() != volume->mesh_ptr().get()) {
                    fail("compatibility_mesh_identity"); return;
                }
                const auto& store = resources->sparse_hierarchy_store.store;
                if (resources->hierarchy_compatibility.published_value_matches(volume->id().id,
                        store.revision(), store.identity(), resources->authority_mesh_hash,
                        gpu_paint_target_annotation(*volume))) {
                    // Optional prewarm/obsolete producers need no second exact
                    // conversion. Retire them before releasing painter owners.
                    resources->hierarchy_compatibility_materialization.request_cancel();
                    resources->hierarchy_compatibility_prewarm.request_cancel();
                    GpuPaintHierarchyCompatibilityPrewarmSnapshot topology;
                    GpuPaintHierarchyCompatibilityMaterializationSnapshot materialization;
                    const auto t = gpu_paint_poll_hierarchy_compatibility_prewarm(
                        resources->hierarchy_compatibility_prewarm, topology);
                    const auto c = gpu_paint_poll_hierarchy_compatibility_materialization(
                        resources->hierarchy_compatibility_materialization, materialization);
                    if (t == GpuPaintHierarchyCompatibilityPrewarmStatus::Running ||
                        c == GpuPaintHierarchyCompatibilityPrewarmStatus::Running) { wait(); return; }
                    resources->hierarchy_compatibility_prewarm.reset();
                    resources->hierarchy_compatibility_materialization.reset();
                    resources->hierarchy_compatibility_pending.reset();
                    ++state->mesh_index; wait(); return;
                }
                const auto gate = ensure_gpu_paint_compatibility_producer(*resources, *volume,
                    gpu_paint_target_annotation(*volume), gpu_paint_annotation_target(),
                    gpu_paint_requested_hierarchy_rollout_stage(), resources->authority_mesh_hash,
                    gpu_paint_hierarchy_compatibility_consumer_budget(), "painter_close", state->mesh_index);
                if (gate == CompatibilityProducerGate::Rejected) { fail("compatibility_prepare"); return; }
                if (gate == CompatibilityProducerGate::Deferred) { wait(); return; }
                struct RestoreFlag { bool& flag; bool before; ~RestoreFlag() { flag = before; } } scope{
                    m_gpu_paint_compatibility_publication_only, m_gpu_paint_compatibility_publication_only};
                m_gpu_paint_compatibility_publication_only = true;
                update_model_object();
                if (m_gpu_paint_page_close != state || state->generation != m_gpu_paint_callback_generation) return;
                if (!resources->hierarchy_compatibility.published_value_matches(volume->id().id,
                        store.revision(), store.identity(), resources->authority_mesh_hash,
                        gpu_paint_target_annotation(*volume))) { fail("compatibility_publication"); return; }
            }
            ++state->mesh_index; wait(); return;
        }
        if (!resources || !resources->authority_mesh_hash_valid ||
            resources->authority_mesh_hash == 0u ||
            resources->authority_mesh_hash_volume_id != volume->id().id ||
            resources->authority_mesh_hash_mesh_revision != resources->mesh_revision ||
            resources->authority_mesh_identity.get() != volume->mesh_ptr().get() ||
            resources->source_facet_count != current.root_count) {
            fail("mesh_identity"); return;
        }
        if (!state->baseline.valid()) {
            // Native Scene staging may be unavailable after an exact Page
            // publication failure. The On painter now owns the close barrier;
            // transfer only that terminal obligation before the local Store
            // producer queries the coordinator. Other generations remain
            // fail-closed, and any later failure retains this Page while On.
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = state->project;
            key.object_id = state->object;
            key.volume_id = volume->id().id;
            key.mesh_hash = resources->authority_mesh_hash;
            if (!gpu_paint_take_over_failed_page_compatibility_for_local_close(
                    *this, key, current, owner, volume->mesh_ptr(),
                    gpu_paint_target_annotation(*volume).timestamp(), state->snapshot)) {
                fail("project_page_fallback_scope"); return;
            }
        }
        if (!state->baseline.valid() && !current.page_authority && current.compatibility_identity_available &&
            !gpu_paint_page_publication_current(*volume, *resources, owner, current)) {
            // Undo can restore an imported StoreProjection without a local
            // compatibility owner. Recover a stale scalar cache only from the
            // live Model bytes and the Registry's exact, retained Store proof.
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = state->project;
            key.object_id = state->object;
            key.volume_id = volume->id().id;
            key.mesh_hash = resources->authority_mesh_hash;
            const auto& annotation = gpu_paint_target_annotation(*volume);
            uint64_t token = 0;
            GpuPaintAuthorityProjectReport report;
            const bool verified = annotation.timestamp() &&
                gpu_paint_authority_annotation_token(annotation.get_data(), token) && token &&
                gpu_paint_authority_project_registry(key.annotation_target).verify_published_store_projection(
                    key, owner, current, token, report) == GpuPaintAuthorityProjectStatus::Ready;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_close_projection verified=" << verified << " mesh_idx=" << mesh_idx
                    << " owner_kind=" << unsigned(owner->current()->kind()) << " token=" << token
                    << " cached_token=" << resources->authority_annotation_token
                    << " cached_revision=" << resources->authority_annotation_token_commit_revision
                    << " cached_epoch=" << resources->model_annotation_timestamp << " epoch=" << annotation.timestamp()
                    << " registry=" << unsigned(report.status) << " core=" << unsigned(report.core_status);
            });
            if (verified) {
                resources->authority_annotation_token = token;
                resources->authority_annotation_token_valid = true;
                resources->authority_annotation_token_volume_id = key.volume_id;
                resources->authority_annotation_token_commit_revision = current.revision.commit_revision;
                resources->model_annotation_timestamp = annotation.timestamp();
            }
        }
        GpuPaintAuthorityCompatibilityReceipt publication;
        if (!state->baseline.valid() && gpu_paint_page_publication_current(
                *volume, *resources, owner, current, current.page_authority ? &publication : nullptr)) {
            // Both Page-native and StoreProjection display can already name
            // the exact Published Model value. Reuse its scalar proof without
            // decoding a selector or making a second CPU Store projection.
            if (gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation &&
                (current.page_authority || current.compatibility_identity_available))
                gpu_paint_record_compact_scene_publication(m_parent, *object->get_model(), *object,
                    *volume, resources->authority_mesh_hash, current,
                    current.page_authority ? publication.store_identity : current.compatibility_identity,
                    resources->authority_annotation_token);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_close result=published_value_reused volume_id=" << volume->id().id
                    << " commit_revision=" << current.revision.commit_revision
                    << " proof_kind=" << (current.page_authority ? "published_page" : "published_store_projection")
                    << " owner_kind=" << static_cast<unsigned>(owner->current()->kind())
                    << " cpu_store_projection_skipped=1 annotation_token=" << resources->authority_annotation_token;
            });
            ++state->mesh_index; wait(); return;
        }
        if (!state->baseline.valid() && current.compatibility_identity_available &&
            resources->sparse_hierarchy_store.initialized &&
            resources->sparse_hierarchy_store.store.revision() == current.revision &&
            resources->sparse_hierarchy_store.store.identity() == current.compatibility_identity &&
            resources->hierarchy_compatibility.published_value_matches(volume->id().id,
                current.revision, current.compatibility_identity, resources->authority_mesh_hash,
                gpu_paint_target_annotation(*volume))) {
            if (gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation)
                gpu_paint_record_compact_scene_publication(m_parent, *object->get_model(), *object,
                    *volume, resources->authority_mesh_hash, current, current.compatibility_identity,
                    resources->hierarchy_compatibility.published_annotation_token());
            ++state->mesh_index; wait(); return;
        }
        if (!state->baseline.valid()) {
            bool preparation_pending = false;
            if (consume_gpu_paint_page_preparation(mesh_idx, preparation_pending)) {
                state->baseline = current; state->mesh = volume->mesh_ptr();
                state->volume = volume->id().id;
                state->annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
                state->source_installed = true;
            } else if (preparation_pending) { wait(); return; }
        }
        if (!state->baseline.valid() || state->page_final_fallback) {
            // A resource fallback resumes the original close. Never take a
            // fresh annotation timestamp or apply it to a different Page.
            if (state->page_final_fallback &&
                (!gpu_paint_same_compatibility_page_baseline(current, state->baseline) ||
                 state->volume != volume->id().id || state->mesh.get() != volume->mesh_ptr().get() ||
                 state->annotation_timestamp != gpu_paint_target_annotation(*volume).timestamp())) {
                fail("stale_page_final_fallback"); return;
            }
            // Cancelled speculative materialization may still retain its CPU
            // Store. Retire it before a mandatory replacement builds another.
            if (!m_gpu_paint_page_preparation_retiring.expired() ||
                !m_gpu_paint_cold_history_retiring.expired()) { wait(); return; }
            const auto worker_busy = m_gpu_paint_page_close_worker_busy;
            if (worker_busy->load(std::memory_order_acquire)) { wait(); return; }
            // A save needs the same final annotation as Scene exit but keeps
            // the painter and history. Stream large roots directly instead of
            // expanding them into a legacy Store batch.
            const bool saving = m_gpu_paint_queue_deactivation.purpose() == GpuPaintDeferredActionPurpose::SaveProject;
            if ((saving || gpu_paint_annotation_target() != SurfacePaintAnnotationTarget::MmuSegmentation) &&
                !state->page_final_fallback && gpu_paint_page_final_eligible(current)) {
                const auto topology = ensure_compatibility_topology(*resources, volume->id().id,
                    resources->authority_mesh_hash, "page_final_close", state->mesh_index);
                if (topology == CompatibilityProducerGate::Deferred) { wait(); return; }
                if (topology == CompatibilityProducerGate::Rejected) { fail("page_final_topology"); return; }

                GpuPaintHierarchyCompatibilityPrepareRequest request;
                request.rollout_stage = gpu_paint_requested_hierarchy_rollout_stage();
                request.volume_id = volume->id().id;
                request.revision = current.revision;
                request.mesh_hash = resources->authority_mesh_hash;
                request.source_annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
                request.structural_store_published = true;
                request.has_pending_work = false;
                request.budget = gpu_paint_hierarchy_compatibility_consumer_budget();
                if (!gpu_paint_start_page_final_compatibility_materialization(
                        state->page_final_task, resources->hierarchy_compatibility, current, request)) {
                    fail("page_final_start"); return;
                }
                state->baseline = current; state->mesh = volume->mesh_ptr();
                state->volume = request.volume_id;
                state->annotation_timestamp = request.source_annotation_timestamp;
                wait(); return;
            }
            const auto now = PaintProfiling::timestamp_us();
            if (state->memory_wait_mesh != state->mesh_index) {
                state->memory_wait_mesh = state->mesh_index;
                state->memory_wait_started_us = state->memory_next_probe_us = 0u;
                state->memory_wait_baseline = {};
            }
            if (state->memory_wait_baseline.valid() &&
                (current.revision != state->memory_wait_baseline.revision ||
                 current.semantic_identity != state->memory_wait_baseline.semantic_identity ||
                 current.archive != state->memory_wait_baseline.archive ||
                 current.receipt != state->memory_wait_baseline.receipt)) {
                fail("stale_page_during_memory_wait"); return;
            }
            if (now < state->memory_next_probe_us) { wait(250); return; }
            gpu_paint_refresh_host_memory_budget("page_close", current.revision.stroke_id);
            const auto admission = surface_paint_host_memory().stats();
            const uint64_t available = admission.limit_bytes > admission.used_bytes ?
                admission.limit_bytes - admission.used_bytes : 0u;
            const uint64_t minimum = gpu_paint_page_projection_minimum_bytes(
                current.semantic_identity.logical_node_count, current.root_count);
            if (minimum > available) {
                // This value cannot fit even its node payload. Reclaim only
                // disposable legacy display geometry once, then allow a short
                // driver/allocator retirement window. Never discard Page/Undo
                // owners or start/restart a doomed multi-GiB Store projection.
                const bool first = state->memory_wait_started_us == 0u;
                if (first) {
                    state->memory_wait_started_us = now;
                    state->memory_wait_baseline = current;
                }
                const bool reclaimed = first && release_gpu_paint_obsolete_legacy_geometry(mesh_idx);
                const bool timed_out = now - state->memory_wait_started_us >= 2'000'000u;
                if (first || timed_out) PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_close result=" << (timed_out ? "memory_rejected" : "memory_wait")
                        << " reason=projection_minimum_exceeds_ledger volume_id=" << volume->id().id
                        << " commit_revision=" << current.revision.commit_revision
                        << " projection_minimum_bytes=" << minimum << " ledger_available_bytes=" << available
                        << " host_used_bytes=" << admission.used_bytes << " host_limit_bytes=" << admission.limit_bytes
                        << " reclaim_attempted=" << first << " reclaim_eligible=" << reclaimed
                        << " wait_limit_ms=2000 worker_started=0 page_owner_retained=1";
                });
                if (timed_out) { fail("store_memory_preflight", true); return; }
                state->memory_next_probe_us = now + 250'000u;
                wait(250); return;
            }
            if (state->memory_wait_started_us) PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_close result=memory_ready volume_id=" << volume->id().id
                    << " wait_us=" << now - state->memory_wait_started_us
                    << " projection_minimum_bytes=" << minimum << " ledger_available_bytes=" << available;
            });
            state->memory_wait_baseline = {};
            state->page_final_fallback = false;
            state->baseline = current; state->mesh = volume->mesh_ptr();
            state->volume = volume->id().id;
            state->annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
            state->projection_report = std::make_shared<GpuPaintPageMaterializationReport>();
            const auto projection_report = state->projection_report;
            state->projection_witness = std::make_shared<GpuPaintPageStoreProjectionWitness>();
            const auto projection_witness = state->projection_witness;
            std::promise<std::unique_ptr<GpuPaintSparseHierarchyStoreOwner>> promise;
            state->prepared = promise.get_future();
            const auto receipt = current.receipt;
            const auto target_revision = current.revision;
            const auto default_state = current.default_state;
            const auto root_count = current.root_count;
            const auto cancel = state->cancel;
            const auto node_budget = gpu_paint_sparse_hierarchy_node_budget();
            worker_busy->store(true, std::memory_order_release);
            try {
            std::thread([promise = std::move(promise), receipt, target_revision, default_state, root_count, cancel, node_budget,
                            worker_busy, projection_report, projection_witness]() mutable {
                struct ReleaseLane {
                    std::shared_ptr<std::atomic<bool>> busy;
                    ~ReleaseLane() { busy->store(false, std::memory_order_release); }
                } lane{worker_busy};
                // Retire an abandoned future result before releasing this lane.
                auto output = std::move(promise);
                using Failure = GpuPaintPageMaterializationFailure;
                auto& report = *projection_report;
                const auto started = PaintProfiling::timestamp_us();
                const auto memory_before = surface_paint_host_memory().stats();
                const uint64_t rejections_before = surface_paint_host_memory_thread_rejections();
                std::unique_ptr<GpuPaintSparseHierarchyStoreOwner> result;
                bool ready = false;
                try {
                    report.stage = "consumer_setup";
                    result = std::make_unique<GpuPaintSparseHierarchyStoreOwner>();
                    SurfacePaintSparseStructuralStore store;
                    ready = receipt && receipt->materialize_store(node_budget, store, cancel.get(),
                        std::numeric_limits<size_t>::max(), &report, true, nullptr, true,
                        projection_witness.get(), receipt);
                    // Undo may restore the trusted implicit-default Page
                    // origin, which deliberately owns no terminal receipt.
                    if (!receipt && !cancel->load(std::memory_order_relaxed)) {
                        report.stage = "implicit_default";
                        SurfacePaintHierarchySnapshot empty;
                        empty.default_state = default_state;
                        SurfacePaintSparseStructuralSnapshotReceipt validated;
                        ready = SurfacePaintSparseStructuralSnapshotReceipt::validate(empty, validated) &&
                            SurfacePaintSparseStructuralStore::build_shared_verified(target_revision, node_budget,
                                validated.hierarchy_shared(), validated.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied;
                        report.semantic_verified = ready;
                        if (!ready) report.failure = Failure::StoreBuild;
                    }
                    if (cancel->load(std::memory_order_relaxed)) {
                        ready = false; report.failure = Failure::Cancelled;
                    }
                    // History can bind a retained receipt to a newer live
                    // revision; GUI publication still checks the Page owner.
                    if (ready && store.revision() != target_revision) {
                        report.stage = "revision_rebind";
                        SurfacePaintSparseStructuralStore rebound;
                        ready = SurfacePaintSparseStructuralStore::build_shared_verified(target_revision, node_budget,
                            store.hierarchy_shared(), store.identity(), rebound) == SurfacePaintSparseStructuralStoreStatus::Applied;
                        if (ready) store = std::move(rebound);
                        else report.failure = Failure::StoreBuild;
                    }
                    if (ready) {
                        result->initialized = true; result->facet_count = root_count;
                        result->last_stroke_id = target_revision.stroke_id;
                        result->store = std::move(store);
                    }
                } catch (const SurfacePaintHostMemoryExceeded&) { report.failure = Failure::HostMemory; }
                  catch (const std::bad_alloc&) { report.failure = Failure::Allocation; }
                  catch (...) { report.failure = Failure::Exception; }
                report.host_rejections = surface_paint_host_memory_thread_rejections() - rejections_before;
                if (!ready || report.failure != Failure::None) {
                    ready = false;
                    if (report.detail == Failure::None) report.detail = report.failure;
                    if (report.host_rejections && report.failure != Failure::Cancelled) report.failure = Failure::HostMemory;
                    result.reset();
                }
                const auto memory_after = surface_paint_host_memory().stats();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_close result=" << (ready ? "store_prepared" : "store_rejected")
                        << " commit_revision=" << target_revision.commit_revision
                        << " worker_us=" << PaintProfiling::timestamp_us() - started
                        << " semantic_verified=" << report.semantic_verified << " gui_materialization=0"
                        << " failure=" << gpu_paint_page_materialization_failure_name(report.failure)
                        << " failure_detail=" << gpu_paint_page_materialization_failure_name(report.detail)
                        << " failure_stage=" << report.stage << " failure_facet=" << report.facet
                        << " failure_page=" << report.page << " completed_nodes=" << report.completed_nodes
                        << " node_budget=" << node_budget << " host_rejections=" << report.host_rejections
                        << " root_projection_us=" << report.root_projection_us
                        << " snapshot_validation_us=" << report.snapshot_validation_us
                        << " store_build_us=" << report.store_build_us
                        << " private_reader_used=" << report.private_reader_used
                        << " reader_cache_limit_bytes=" << report.reader_cache_limit_bytes
                        << " reader_cache_peak_bytes=" << report.reader_cache_peak_bytes
                        << " reader_materialized_pages=" << report.reader_materialized_pages
                        << " reader_encoded_blocks=" << report.reader_encoded_blocks
                        << " reader_encode_us=" << report.reader_encode_us
                        << " reader_cold_blocks=" << report.reader_cold_blocks
                        << " reader_cold_read_bytes=" << report.reader_cold_read_bytes
                        << " reader_cold_read_us=" << report.reader_cold_read_us
                        << " reader_policy=cold_adaptive_64_or_canonical_8_v1"
                        << " reader_cache_selected_blocks=" << report.reader_cache_selected_blocks
                        << " reader_cache_allocated_blocks=" << report.reader_cache_allocated_blocks
                        << " reader_cache_admission_fallbacks=" << report.reader_cache_admission_fallbacks
                        << " reader_cold_cached_pages=" << report.reader_cold_cached_pages
                        << " reader_cold_unique_blocks=" << report.reader_cold_unique_blocks
                        << " reader_cold_reload_blocks=" << report.reader_cold_reload_blocks
                        << " reader_cold_unique_read_bytes=" << report.reader_cold_unique_read_bytes
                        << " reader_cold_reload_read_bytes=" << report.reader_cold_reload_read_bytes
                        << " reader_cold_read_diagnostics_complete=" << report.reader_cold_read_diagnostics_complete
                        << " reader_cold_read_diagnostic_bytes=" << report.reader_cold_read_diagnostic_bytes
                        << " reader_cold_verified_payloads=" << report.reader_cold_blocks
                        << " reader_cold_read_includes_checksum=1"
                        << " reader_cache_misses=" << report.reader_cache_misses
                        << " reader_cache_evictions=" << report.reader_cache_evictions
                        << " reader_failed_blocks=" << report.reader_failed_blocks
                        << " host_used_before=" << memory_before.used_bytes << " host_limit_before=" << memory_before.limit_bytes
                        << " host_used_after=" << memory_after.used_bytes << " host_limit_after=" << memory_after.limit_bytes
                        << " host_last_rejected_bytes=" << memory_after.rejected_bytes;
                });
                output.set_value(std::move(result));
            }).detach();
            } catch (...) { worker_busy->store(false, std::memory_order_release); throw; }
            wait(); return;
        }
        if (current.revision != state->baseline.revision || current.semantic_identity != state->baseline.semantic_identity ||
            current.archive != state->baseline.archive || state->volume != volume->id().id ||
            state->mesh.get() != volume->mesh_ptr().get()) { fail("stale_page_value"); return; }
        if (state->page_final_task.valid()) {
            if (!gpu_paint_same_compatibility_page_baseline(current, state->baseline) ||
                gpu_paint_target_annotation(*volume).timestamp() != state->annotation_timestamp) {
                fail("stale_page_final"); return;
            }
            std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
            GpuPaintHierarchyCompatibilityReport report;
            uint64_t elapsed_us = 0;
            const auto status = gpu_paint_take_hierarchy_compatibility_materialization(
                state->page_final_task, candidate, report, elapsed_us);
            if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Running) { wait(); return; }
            state->page_final_task.reset();
            if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready || !candidate || !candidate->ready()) {
                const auto failure = static_cast<GpuPaintPageMaterializationFailure>(report.page_materialization_failure);
                if (report.page_final_producer && gpu_paint_page_final_projection_fallback(failure)) {
                    // Same bounded, one-way resource fallback as the project coordinator.
                    state->page_final_fallback = true;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_final_materialization result=consumer_fallback"
                            << " volume_id=" << state->volume << " page_failure=" << report.page_materialization_failure;
                    });
                    wait(); return;
                }
                fail("page_final_prepare", report.status == GpuPaintHierarchyCompatibilityStatus::BudgetExceeded);
                return;
            }
            resources->hierarchy_compatibility_materialization.reset();
            resources->hierarchy_compatibility_pending = std::move(candidate);
            resources->hierarchy_compatibility_auto_publish_suppressed = false;
            gpu_paint_require_hierarchy_compatibility_publication(resources->hierarchy_compatibility,
                gpu_paint_requested_hierarchy_rollout_stage());
            state->source_installed = true;
        }
        if (!state->source_installed) {
            if (state->prepared.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { wait(); return; }
            auto prepared = state->prepared.get();
            if (!prepared) {
                const auto failure = state->projection_report ? state->projection_report->failure :
                    GpuPaintPageMaterializationFailure::Exception;
                fail(gpu_paint_page_materialization_failure_name(failure),
                    failure == GpuPaintPageMaterializationFailure::HostMemory ||
                    failure == GpuPaintPageMaterializationFailure::Allocation);
                return;
            }
            if (gpu_paint_target_annotation(*volume).timestamp() != state->annotation_timestamp ||
                prepared->store.revision() != current.revision) { fail("store_prepare"); return; }
            // Page authority/history remain untouched. This Store is an exact
            // consumer projection, and its normal compatibility transaction
            // publishes Model plus the project registry atomically below.
            resources->hierarchy_compatibility_materialization.reset();
            resources->hierarchy_compatibility_pending.reset();
            resources->hierarchy_compatibility_auto_publish_suppressed = false;
            resources->sparse_hierarchy_store = std::move(*prepared);
            resources->sparse_hierarchy_page_projection_witness = state->projection_witness ?
                *state->projection_witness : GpuPaintPageStoreProjectionWitness{};
            gpu_paint_require_hierarchy_compatibility_publication(resources->hierarchy_compatibility,
                gpu_paint_requested_hierarchy_rollout_stage());
            state->source_installed = true;
        }
        const auto& pending = resources->hierarchy_compatibility_pending;
        const bool page_final = pending && pending->page_native();
        const auto published = [&] {
            if (page_final) return gpu_paint_page_publication_current(*volume, *resources, owner, current, &publication);
            return resources->hierarchy_compatibility.published_value_matches(volume->id().id,
                resources->sparse_hierarchy_store.store.revision(), resources->sparse_hierarchy_store.store.identity(),
                resources->authority_mesh_hash, gpu_paint_target_annotation(*volume));
        };
        if (page_final || !published()) {
            if (gpu_paint_target_annotation(*volume).timestamp() != state->annotation_timestamp) { fail("annotation_changed"); return; }
            if (!page_final) {
                const auto gate = ensure_gpu_paint_compatibility_producer(*resources, *volume,
                    gpu_paint_target_annotation(*volume), gpu_paint_annotation_target(),
                    gpu_paint_requested_hierarchy_rollout_stage(), resources->authority_mesh_hash,
                    gpu_paint_hierarchy_compatibility_consumer_budget(), "page_close", state->mesh_index);
                if (gate == CompatibilityProducerGate::Rejected) { fail("compatibility_prepare"); return; }
                if (gate == CompatibilityProducerGate::Deferred) { wait(); return; }
            }
            struct RestoreFlag { bool& flag; bool before; ~RestoreFlag() { flag = before; } } scope{
                m_gpu_paint_compatibility_publication_only, m_gpu_paint_compatibility_publication_only};
            m_gpu_paint_compatibility_publication_only = true;
            update_model_object();
            if (m_gpu_paint_page_close != state || state->generation != m_gpu_paint_callback_generation) return;
            if (!published()) { fail("compatibility_publication"); return; }
        }
        if (gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation)
            gpu_paint_record_compact_scene_publication(m_parent, *object->get_model(), *object,
                *volume, resources->authority_mesh_hash, current,
                page_final ? publication.store_identity : resources->sparse_hierarchy_store.store.identity(),
                page_final ? publication.annotation_token : resources->hierarchy_compatibility.published_annotation_token());
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_close result=volume_published volume_id=" << volume->id().id
                << " commit_revision=" << current.revision.commit_revision << " page_history_retained=1"
                << " page_final=" << page_final << " annotation_target=" << unsigned(gpu_paint_annotation_target());
        });
        ++state->mesh_index; state->baseline = {}; state->mesh.reset();
        state->source_installed = false;
        wait();
    } catch (...) { fail("allocation_or_prepare_exception"); }
}

bool GLGizmoPainterBase::drive_gpu_paint_hierarchy_compatibility_producer(
    int mesh_idx, ModelVolume& volume, const char* requester)
{
    if (mesh_idx < 0)
        return false;
    GpuPaintStrokeMeshResources* resources = gpu_paint_stroke_mesh(mesh_idx);
    if (resources == nullptr || !resources->authority_mesh_hash_valid ||
        resources->authority_mesh_hash == 0u ||
        resources->authority_mesh_hash_volume_id != volume.id().id ||
        resources->authority_mesh_identity == nullptr ||
        resources->authority_mesh_identity.get() != volume.mesh_ptr().get())
        return false;

    // This helper is the continuation of a deferred topology prewarm. The
    // original requester may have been save/slice, but the move-only prewarm
    // intentionally carries no consumer policy. Use the final bounded consumer
    // budget for this one idle-time exact producer so a large non-Inherited plan
    // cannot fail at 512 MiB and be rebuilt from scratch at 1 GiB on the next
    // save attempt. The budget is only a cap; it does not allocate eagerly.
    const SurfacePaintCompatibilityBudget budget =
        gpu_paint_hierarchy_compatibility_consumer_budget();
    const CompatibilityProducerGate gate =
        ensure_gpu_paint_compatibility_producer(
            *resources, volume,
            gpu_paint_target_annotation(volume),
            gpu_paint_annotation_target(),
            gpu_paint_requested_hierarchy_rollout_stage(),
            resources->authority_mesh_hash, budget, requester,
            static_cast<size_t>(mesh_idx));
    if (gate == CompatibilityProducerGate::CandidateReady)
        schedule_gpu_paint_compatibility_publication();
    if (gate == CompatibilityProducerGate::Deferred) {
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
    }
    return gate != CompatibilityProducerGate::Rejected;
}


uint64_t GLGizmoPainterBase::gpu_paint_scene_published_annotation_token(
    const ModelVolume& volume) const
{
    if (m_state == On || m_gpu_paint_stroke_session.active)
        return 0u;
    for (const auto& resources : m_gpu_paint_stroke_resources) {
        if (!resources.sparse_hierarchy_store.initialized ||
            !resources.authority_mesh_hash_valid ||
            resources.authority_mesh_hash_volume_id != volume.id().id)
            continue;
        const auto& store = resources.sparse_hierarchy_store.store;
        const auto& owner = resources.hierarchy_compatibility;
        if (owner.published_value_matches(volume.id().id, store.revision(),
                store.identity(), resources.authority_mesh_hash,
                gpu_paint_target_annotation(volume))) {
            return owner.published_annotation_token();
        }
    }
    const auto proof = m_gpu_paint_scene_publication_proofs.find(volume.id().id);
    const Plater* plater = wxGetApp().plater();
    if (proof != m_gpu_paint_scene_publication_proofs.end() &&
        plater != nullptr &&
        proof->second.project_id == plater->model().id().id &&
        proof->second.annotation_timestamp != 0u &&
        gpu_paint_target_annotation(volume).timestamp() ==
            proof->second.annotation_timestamp)
        return proof->second.annotation_token;
    return 0u;
}

void GLGizmoPainterBase::adopt_gpu_paint_project_compatibility(
    const ModelVolume& volume, uint64_t mesh_hash,
    const GpuPaintHierarchyCompatibilityOwner& published_owner)
{
    if (m_state == On || m_gpu_paint_stroke_session.active ||
        !published_owner.on_owner_thread())
        return;
    for (auto& resources : m_gpu_paint_stroke_resources) {
        if (!resources.sparse_hierarchy_store.initialized ||
            !resources.authority_mesh_hash_valid ||
            resources.authority_mesh_hash_volume_id != volume.id().id ||
            resources.authority_mesh_hash != mesh_hash ||
            resources.hierarchy_compatibility_materialization.valid())
            continue;
        const auto& store = resources.sparse_hierarchy_store.store;
        if (!published_owner.published_value_matches(volume.id().id,
                store.revision(), store.identity(), mesh_hash,
                gpu_paint_target_annotation(volume)))
            continue;
        // Both owners live on this GUI thread. The assignment only shares the
        // immutable compact publication; no second materialization or Model
        // write is needed, and an old local barrier must not start a new job.
        resources.hierarchy_compatibility = published_owner;
        resources.hierarchy_compatibility_pending.reset();
        resources.hierarchy_compatibility_auto_publish_suppressed = false;
        resources.authority_annotation_token_valid = false;
        resources.legacy_display_selector_valid = false;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_project_publication_adopt"
                << " volume_id=" << volume.id().id
                << " commit_revision=" << store.revision().commit_revision
                << " result=shared_published_owner"
                << " model_mutated=0 full_materialization=0";
        });
    }
}

bool GLGizmoPainterBase::publish_pending_gpu_paint_hierarchy_compatibility(
    int mesh_idx, ModelVolume& volume, bool& had_pending,
    bool& annotation_changed, bool explicit_retry)
{
    had_pending = false;
    annotation_changed = false;
    GpuPaintStrokeMeshResources* resources = gpu_paint_stroke_mesh(mesh_idx);
    if (resources == nullptr ||
        resources->hierarchy_compatibility_pending == nullptr)
        return true;

    had_pending = true;
    if (resources->hierarchy_compatibility_auto_publish_suppressed &&
        !explicit_retry) {
        // A prior automatic attempt already proved that this exact private
        // candidate could not cross the Model/registry boundary. Ordinary
        // sibling Model notifications must not retry that deterministic fault;
        // an explicit save consumer may retry without rebuilding the candidate.
        return false;
    }
    GpuPaintHierarchyCompatibilityReport report;
    GpuPaintHierarchyCompatibilityStatus status =
        GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
    GpuPaintAuthorityProjectStatus registry_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    GpuPaintAuthorityProjectReport registry_report;
    uint64_t annotation_token = 0u;
    bool registry_publication_ready = false;
    bool registry_claim_attempted = false;
    GpuPaintAuthorityProjectStatus registry_claim_status = GpuPaintAuthorityProjectStatus::InvalidInput;
    TriangleSelectorGUI* live_selector =
        mesh_idx >= 0 &&
                static_cast<size_t>(mesh_idx) < m_triangle_selectors.size() ?
            m_triangle_selectors[static_cast<size_t>(mesh_idx)].get() :
            nullptr;
    // Retain the swapped-out Registry through cache refresh and notifications.
    std::optional<GpuPaintCompatibilityPublicationAttempt> publication_attempt;
    auto& pending = *resources->hierarchy_compatibility_pending;
    const auto published_revision = pending.revision();
    const bool page_final = pending.page_native();
    if (page_final || resources->sparse_hierarchy_store.initialized) {
        ModelObject* object = volume.get_object();
        Model* model = object != nullptr ? object->get_model() : nullptr;
        uint64_t mesh_hash = 0u;
        // prepare() sealed mesh and annotation digests into an opaque receipt
        // after materialization validation. The bridge below rechecks that
        // receipt against the current Page or Store and frozen topology. Reusing its
        // scalars here removes two redundant whole-mesh/payload scans from the
        // GUI publication transaction.
        mesh_hash = pending.mesh_hash();
        annotation_token = pending.annotation_token();
        registry_publication_ready = model != nullptr && pending.ready() &&
            mesh_hash != 0u && annotation_token != 0u &&
            pending.volume_id() == volume.id().id &&
            pending.source_annotation_timestamp() != 0u &&
            pending.source_annotation_timestamp() ==
                gpu_paint_target_annotation(volume).timestamp() &&
            (page_final || (pending.revision() == resources->sparse_hierarchy_store.store.revision() &&
                            pending.store_identity() == resources->sparse_hierarchy_store.store.identity())) &&
            resources->authority_mesh_hash_valid &&
            resources->authority_mesh_hash_volume_id == volume.id().id &&
            resources->authority_mesh_hash == mesh_hash &&
            resources->authority_mesh_identity.get() == volume.mesh_ptr().get();
        if (registry_publication_ready) {
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = model->id().id;
            key.object_id = object->id().id;
            key.volume_id = volume.id().id;
            key.mesh_hash = mesh_hash;
            const auto* render = resources->render_mesh_resources;
            const auto residency = render != nullptr ? render->paged_store_residency : nullptr;
            const auto page_owner = residency != nullptr ? residency->canonical_store_owner() : nullptr;
            GpuPaintCompatibilityPublicationDestination destination {
                gpu_paint_authority_project_registry(key.annotation_target),
                resources->hierarchy_compatibility, key, volume.mesh(), gpu_paint_target_annotation(volume)};
            std::optional<GpuPaintCompatibilityPainterPageProjection> page;
            if (page_owner) {
                const auto baseline = page_owner->current_page_baseline();
                const auto installed = residency->page_baseline();
                const bool source_current = render->page_authority_residency_pending == nullptr &&
                    residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
                    gpu_paint_same_compatibility_page_baseline(installed, baseline) &&
                    baseline.revision == published_revision &&
                    baseline.revision.mesh_revision == resources->mesh_revision &&
                    baseline.revision.domain_revision == resources->domain_revision &&
                    baseline.revision.mesh_revision == render->mesh_revision &&
                    baseline.revision.domain_revision == render->domain_revision &&
                    baseline.root_count == render->source_facet_count &&
                    baseline.root_count == resources->source_facet_count;
                if (page_final) {
                    const auto& close = m_gpu_paint_page_close;
                    auto* plater = wxGetApp().plater();
                    if (source_current && plater && model == &plater->model() && close &&
                        close->mesh_index == size_t(mesh_idx) && close->volume == key.volume_id &&
                        close->object == key.object_id && close->project == key.project_identity &&
                        pending.page_baseline_matches(close->baseline) && pending.page_baseline_matches(baseline)) {
                        publication_attempt.emplace(gpu_paint_publish_compatibility(destination,
                            GpuPaintCompatibilityProjectPageFinalSource {
                                page_owner, baseline, close->snapshot, plater->get_active_snapshot_time()}, pending));
                        const auto core = publication_attempt->registry_report.core_status;
                        close->history_conflict = core == SurfacePaintAuthorityObligationStatus::RevisionMismatch ||
                            core == SurfacePaintAuthorityObligationStatus::AnnotationMismatch ||
                            core == SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch;
                    }
                } else {
                    page.emplace(GpuPaintCompatibilityPainterPageProjection {
                        {page_owner, baseline, resources->sparse_hierarchy_page_projection_witness},
                        source_current});
                }
            }
            if (!page_final)
                publication_attempt.emplace(gpu_paint_publish_compatibility(destination,
                    GpuPaintCompatibilityPainterStoreSource {
                        resources->sparse_hierarchy_store, std::move(page)}, pending));
        }
        if (publication_attempt) {
            const auto& attempt = *publication_attempt;
            status = attempt.compatibility_status;
            report = attempt.compatibility_report;
            registry_status = attempt.registry_status;
            registry_report = attempt.registry_report;
            registry_claim_status = attempt.claim_status;
            registry_claim_attempted = attempt.claim_attempted;
            registry_publication_ready = attempt.registry_publication_ready;
            annotation_token = attempt.annotation_token;
        } else {
            registry_publication_ready = false;
        }
    }
    const bool published =
        status == GpuPaintHierarchyCompatibilityStatus::Published;
    if (published) {
        annotation_changed = report.annotation_changed;
        // A Page or Store may keep the same commit revision while publication
        // replaces the Model annotation. Cache the sealed token only after
        // joint publication succeeds, or the next stroke sees false drift.
        resources->authority_annotation_token_valid = annotation_token != 0u;
        resources->authority_annotation_token = annotation_token;
        resources->authority_annotation_token_volume_id = volume.id().id;
        resources->authority_annotation_token_commit_revision =
            published_revision.commit_revision;
        resources->model_annotation_timestamp =
            gpu_paint_target_annotation(volume).timestamp();
        // A superseded terminal project obligation remains fail-closed until
        // this complete Model/owner/Registry publication has actually succeeded.
        if (Plater* plater = wxTheApp ? wxGetApp().plater() : nullptr) {
            const auto* render = resources->render_mesh_resources;
            const auto residency = render ? render->paged_store_residency : nullptr;
            const auto page_owner = residency ? residency->canonical_store_owner() : nullptr;
            ModelObject* object = volume.get_object();
            if (page_owner && object && object->get_model() == &plater->model()) {
                GpuPaintAuthorityModelVolumeKey key;
                key.annotation_target = gpu_paint_annotation_target();
                key.project_identity = plater->model().id().id; key.object_id = object->id().id;
                key.volume_id = volume.id().id; key.mesh_hash = resources->authority_mesh_hash;
                const GpuPaintPageCompatibilityApplicationScope scope {key, page_owner,
                    page_owner->current_page_baseline(), volume.mesh_ptr(),
                    gpu_paint_target_annotation(volume).timestamp(), plater->get_active_snapshot_time()};
                (void)gpu_paint_retire_fulfilled_page_compatibility(scope, annotation_token);
            }
        }
        resources->hierarchy_compatibility_pending.reset();
        resources->hierarchy_compatibility_auto_publish_suppressed = false;
    } else {
        // The candidate is still immutable and may be valuable to an explicit
        // save or Legacy hand-off retry. Stop only the automatic render-driven
        // publication loop; never mutate Store, annotation, or authority here.
        resources->hierarchy_compatibility_auto_publish_suppressed = true;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_snapshot_publish"
            << " mesh_idx=" << mesh_idx
            << " volume_id=" << volume.id().id
            << " result="
            << gpu_paint_hierarchy_compatibility_status_name(status)
            << " stale_reason="
            << gpu_paint_hierarchy_compatibility_stale_reason_name(
                   report.stale_reason)
            << " annotation_changed="
            << PaintProfiling::bool_flag(report.annotation_changed)
            << " publication_required="
            << PaintProfiling::bool_flag(
                   resources->hierarchy_compatibility
                       .requires_compatibility_publication())
            << " annotation_target=" << unsigned(gpu_paint_annotation_target())
            << " registry_claim_attempted=" << registry_claim_attempted
            << " registry_claim_status=" << static_cast<unsigned>(registry_claim_status)
            << " project_registry_ready="
            << PaintProfiling::bool_flag(registry_publication_ready)
            << " project_registry_status="
            << static_cast<uint32_t>(registry_status)
            << " project_registry_core_status="
            << surface_paint_authority_obligation_status_name(
                   registry_report.core_status)
            << " annotation_token=" << annotation_token
            << " expected_previous_annotation_token="
            << report.expected_previous_annotation_token
            << " actual_previous_annotation_token="
            << report.actual_previous_annotation_token
            << " expected_previous_annotation_timestamp="
            << report.expected_previous_annotation_timestamp
            << " actual_previous_annotation_timestamp="
            << report.actual_previous_annotation_timestamp
            << " live_annotation_timestamp="
            << report.live_annotation_timestamp
            << " previous_publication_scalar_match="
            << PaintProfiling::bool_flag(
                   report.previous_publication_scalar_match)
            << " previous_publication_exact_match="
            << PaintProfiling::bool_flag(
                   report.previous_publication_exact_match)
            << " live_annotation_timestamp_match="
            << PaintProfiling::bool_flag(
                   report.live_annotation_timestamp_match)
            << " live_annotation_exact_match="
            << PaintProfiling::bool_flag(
                   report.live_annotation_exact_match)
            << " live_prepared_annotation_exact_match="
            << PaintProfiling::bool_flag(report.live_prepared_annotation_exact_match)
            << " publication_baseline_rebased="
            << PaintProfiling::bool_flag(
                   report.publication_baseline_rebased)
            << " live_selector_synchronized="
            << PaintProfiling::bool_flag(
                   report.live_selector_synchronized)
            << " live_selector_sync_deferred="
            << PaintProfiling::bool_flag(
                   published && live_selector != nullptr)
            << " authority_annotation_cache_refreshed="
            << PaintProfiling::bool_flag(
                   published && annotation_token != 0u)
            << " authority_annotation_cache_commit_revision="
            << (published ?
                    resources->authority_annotation_token_commit_revision :
                    0u)
            << " after_undo_snapshot=1"
            << " selector_fallback_forbidden="
            << PaintProfiling::bool_flag(!published);
    });
    return published;
}

bool GLGizmoPainterBase::update_gpu_paint_model_annotation(
    int mesh_idx, ModelVolume& volume, FacetsAnnotation& annotation)
{
    if (mesh_idx < 0 ||
        static_cast<size_t>(mesh_idx) >= m_triangle_selectors.size() ||
        m_triangle_selectors[static_cast<size_t>(mesh_idx)] == nullptr)
        return false;

    bool had_pending_compatibility = false;
    bool compatibility_changed = false;
    const bool compatibility_published =
        publish_pending_gpu_paint_hierarchy_compatibility(
            mesh_idx, volume, had_pending_compatibility,
            compatibility_changed, false);
    if (had_pending_compatibility)
        return compatibility_published && compatibility_changed;

    const GpuPaintStrokeMeshResources* stroke_mesh =
        gpu_paint_stroke_mesh(mesh_idx);
    const bool compatibility_deferred =
        stroke_mesh != nullptr &&
        stroke_mesh->sparse_hierarchy_store.initialized &&
        stroke_mesh->hierarchy_compatibility
            .requires_compatibility_publication();
    if (compatibility_deferred) {
        // The Store is already canonical while the Model annotation still
        // represents its predecessor. Do not mistake the derived selector for
        // a Legacy edit while compatibility materialization is in flight.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_snapshot_publish"
                << " mesh_idx=" << mesh_idx
                << " volume_id=" << volume.id().id
                << " result=deferred_no_candidate"
                << " annotation_changed=0"
                << " publication_required=1"
                << " authority_retained=1"
                << " selector_demotion_forbidden=1";
        });
        return false;
    }

    // Detached compatibility completion invokes update_model_object() only to
    // publish ready Authority candidates. Unrelated model parts must not be
    // serialized or interpreted as Legacy edits during that callback.
    if (m_gpu_paint_compatibility_publication_only)
        return false;

    TriangleSelector::TriangleSplittingData selector_data =
        m_triangle_selectors[static_cast<size_t>(mesh_idx)]->serialize();
    if (selector_data == annotation.get_data())
        return false;

    if (!demote_gpu_paint_hierarchy_authority(
            mesh_idx, "legacy_selector_mutation"))
        return false;

    return annotation.set_serialized(std::move(selector_data));
}

bool GLGizmoPainterBase::prepare_exact_legacy_selector_from_authority(
    int mesh_idx, const char* reason, bool demote_after_sync, bool* deferred)
{
    if (deferred) *deferred = false;
    // This check precedes rollout/registry/materialization and selector swaps.
    // Page history cannot be transferred by an isolated legacy demotion.
    if (demote_after_sync && !gpu_paint_legacy_edit_allowed(reason)) return false;
    if (!gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage())) {
        // A rollout change cannot turn an existing GPU-only
        // source shell into an admitted CPU representation.
        const bool lazy_source = mesh_idx >= 0 &&
            static_cast<size_t>(mesh_idx) < m_triangle_selectors.size() &&
            m_triangle_selectors[static_cast<size_t>(mesh_idx)] != nullptr &&
            m_triangle_selectors[static_cast<size_t>(mesh_idx)]->source_geometry_deferred();
        return !lazy_source;
    }
    if (mesh_idx < 0 ||
        static_cast<size_t>(mesh_idx) >= m_triangle_selectors.size())
        return false;

    GpuPaintStrokeMeshResources* stroke = gpu_paint_stroke_mesh(mesh_idx);
    const bool has_runtime_authority = stroke != nullptr &&
        (stroke->sparse_hierarchy_store.initialized ||
         stroke->hierarchy_compatibility.requires_compatibility_publication() ||
         stroke->hierarchy_compatibility_pending != nullptr);
    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    ModelVolume* volume = nullptr;
    int part_index = -1;
    if (object != nullptr) {
        for (ModelVolume* candidate : object->volumes) {
            if (candidate == nullptr || !candidate->is_model_part())
                continue;
            if (++part_index == mesh_idx) {
                volume = candidate;
                break;
            }
        }
    }
    Model* model = object != nullptr ? object->get_model() : nullptr;
    if (volume == nullptr || model == nullptr)
        return false;

    TriangleSelectorGUI* live =
        m_triangle_selectors[static_cast<size_t>(mesh_idx)].get();
    if (live == nullptr)
        return false;

    // The project registry survives Phase1/resource teardown. Query it before
    // deciding that this is an ordinary Legacy volume; otherwise a failed
    // runtime restore could silently bypass a durable Published Store. Current
    // Model mesh/annotation identity is always supplied by value, and every
    // non-NotApplicable registry failure rejects the user operation.
    const uint64_t preflight_started = PaintProfiling::timestamp_us();
    const uint64_t annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
    const bool cached_mesh_exact = stroke != nullptr &&
        stroke->authority_mesh_hash_valid && stroke->authority_mesh_hash != 0u &&
        stroke->authority_mesh_hash_volume_id == volume->id().id &&
        stroke->authority_mesh_hash_mesh_revision == stroke->mesh_revision &&
        stroke->authority_mesh_identity != nullptr &&
        stroke->authority_mesh_identity.get() == volume->mesh_ptr().get();
    uint64_t mesh_hash = cached_mesh_exact ? stroke->authority_mesh_hash : 0u;
    uint64_t annotation_token = 0u;
    if (!cached_mesh_exact && !gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), mesh_hash))
        return false;
    const bool cached_annotation_exact = cached_mesh_exact &&
        stroke->legacy_display_selector_valid &&
        stroke->legacy_display_mesh_hash == mesh_hash && annotation_timestamp != 0u &&
        stroke->legacy_display_annotation_timestamp == annotation_timestamp &&
        stroke->legacy_display_annotation_token != 0u;
    if (cached_annotation_exact)
        annotation_token = stroke->legacy_display_annotation_token;
    else if (!gpu_paint_authority_annotation_token(
                 gpu_paint_target_annotation(*volume).get_data(), annotation_token))
        return false;
    GpuPaintAuthorityModelVolumeKey authority_key;
    authority_key.annotation_target = gpu_paint_annotation_target();
    authority_key.project_identity = model->id().id;
    authority_key.object_id = object->id().id;
    authority_key.volume_id = volume->id().id;
    authority_key.mesh_hash = mesh_hash;
    GpuPaintAuthorityProjectRegistry& registry =
        gpu_paint_authority_project_registry(gpu_paint_annotation_target());
    GpuPaintAuthorityProjectObservation authority_observation;
    GpuPaintAuthorityProjectReport observation_report;
    const GpuPaintAuthorityProjectStatus observation_status =
        registry.observe_volume(
            authority_key, annotation_token, false,
            authority_observation, observation_report);
    const bool has_registered_authority = observation_status ==
        GpuPaintAuthorityProjectStatus::Ready;
    const bool registry_not_applicable = observation_status ==
            GpuPaintAuthorityProjectStatus::NotApplicable &&
        observation_report.core_status ==
            SurfacePaintAuthorityObligationStatus::NotApplicable;
    if (!has_registered_authority && !registry_not_applicable)
        return false;
    if (!has_runtime_authority && !has_registered_authority) {
        // An entry-only source shell has no CPU geometry to admit.
        // Never treat the absence of an Authority owner as proof
        // that its empty mutable arrays represent the Model paint.
        if (live->source_geometry_deferred()) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                    << " mesh_idx=" << mesh_idx
                    << " result=rejected failure=lazy_source_without_authority"
                    << " reason=" << (reason != nullptr ? reason : "unspecified")
                    << " model_mutated=0 gui_materialization=0";
            });
            return false;
        }
        return true;
    }

    if (!gpu_paint_acceleration_enabled() && !has_runtime_authority && has_registered_authority) {
        // CPU entry already expanded the published Model annotation. A retained
        // Page display need not (and may not be able to) restore a CPU Store.
        // Prove the exact publication and selector before forgetting only this
        // volume's native authority; pending/mismatched publications still fail.
        SurfacePaintAuthorityAdmissionToken token;
        GpuPaintAuthorityProjectReport report;
        const bool published = registry.admit_volume(authority_observation, token, report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            token.volume_id == volume->id().id && token.mesh_hash == mesh_hash &&
            token.annotation_token == annotation_token &&
            token.store_revision == authority_observation.authority.store_revision &&
            token.store_identity == authority_observation.authority.store_identity &&
            report.published_barrier == token.barrier && report.published_annotation_token == annotation_token;
        if (!published || live->source_geometry_deferred() || live->has_deferred_state()) return false;
        try {
            if (live->serialize() != gpu_paint_target_annotation(*volume).get_data()) return false;
        } catch (const std::bad_alloc&) { return false; }
        const bool admitted = !demote_after_sync || demote_gpu_paint_hierarchy_authority(
            mesh_idx, reason, &token.store_revision, &token.store_identity);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_legacy_selector_preflight mesh_idx=" << mesh_idx
                << " result=" << (admitted ? "ready" : "rejected")
                << " source=published_cpu_selector demote=" << (admitted && demote_after_sync)
                << " model_mutated=0 native_store_restored=0";
        });
        return admitted;
    }

    // A local non-Store obligation is intentionally not recoverable through a
    // coarse selector. It remains fail-closed until its pending publication or
    // Store lifecycle is resolved.
    if (has_runtime_authority &&
        (stroke == nullptr || !stroke->sparse_hierarchy_store.initialized))
        return false;

    const GpuPaintSparseHierarchyStoreOwner* exact_store_owner =
        has_runtime_authority ? &stroke->sparse_hierarchy_store : nullptr;
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner>
        restored_registry_store;
    GpuPaintAuthorityProjectReport restore_report;
    if (exact_store_owner == nullptr && has_registered_authority) {
        if (volume->mesh().facets_count() == 0u ||
            volume->mesh().facets_count() >
                std::numeric_limits<uint32_t>::max())
            return false;
        try {
            restored_registry_store = std::make_unique<
                GpuPaintSparseHierarchyStoreOwner>();
            const GpuPaintAuthorityProjectStatus restore_status =
                registry.restore_canonical_store(
                    authority_key,
                    static_cast<uint32_t>(volume->mesh().facets_count()),
                    authority_observation.authority.store_revision
                        .mesh_revision,
                    authority_observation.authority.store_revision
                        .domain_revision,
                    annotation_token, *restored_registry_store,
                    restore_report);
            if (restore_status != GpuPaintAuthorityProjectStatus::Ready ||
                !restored_registry_store->initialized ||
                restored_registry_store->store.revision() !=
                    authority_observation.authority.store_revision ||
                restored_registry_store->store.identity() !=
                    authority_observation.authority.store_identity)
                return false;
            exact_store_owner = restored_registry_store.get();
        } catch (const std::bad_alloc&) {
            return false;
        } catch (...) {
            return false;
        }
    }
    if (exact_store_owner == nullptr || !exact_store_owner->initialized)
        return false;
    const SurfacePaintRevision exact_store_revision =
        exact_store_owner->store.revision();
    const SurfacePaintSparseStructuralIdentity exact_store_identity =
        exact_store_owner->store.identity();
    // A Page-native commit intentionally leaves the Model/Registry and the
    // live selector on the preceding compatibility revision. Once the exact
    // Page value has been materialized into this derived Store, it is safe to
    // synchronize the selector for a read-only region preflight even though
    // the durable registry has not caught up yet. This flag is strictly an
    // admission proof; it never demotes Page Authority or publishes Model.
    const auto page_residency = stroke != nullptr &&
        stroke->render_mesh_resources != nullptr ?
        (stroke->render_mesh_resources->paged_store_residency != nullptr ?
            stroke->render_mesh_resources->paged_store_residency :
            stroke->render_mesh_resources->page_authority_residency_pending) :
        nullptr;
    const auto page_owner = stroke != nullptr &&
        page_residency != nullptr ?
        page_residency->canonical_store_owner() : nullptr;
    const auto page_baseline = page_owner != nullptr ?
        page_owner->current_page_baseline() :
        GpuPaintCanonicalPageBaseline {};
    const auto installed_page = page_residency != nullptr ?
        page_residency->page_baseline() : GpuPaintCanonicalPageBaseline {};
    const bool implicit_page_source = page_baseline.valid() &&
        page_baseline.receipt == nullptr &&
        exact_store_owner->store.hierarchy().explicit_node_count() == 0u &&
        exact_store_owner->store.hierarchy().default_state() == page_baseline.default_state;
    const auto page_value = page_owner != nullptr ? page_owner->current() : nullptr;
    const bool page_projection_value_exact = implicit_page_source ||
        (page_baseline.compatibility_identity_available && page_baseline.compatibility_identity == exact_store_identity) ||
        (page_value != nullptr && page_value->matches(page_baseline.revision, page_baseline.semantic_identity) &&
         page_value->cpu_hierarchy_owner() == exact_store_owner->store.hierarchy_shared());
    const bool page_projection_source = page_projection_value_exact && page_owner != nullptr &&
        !page_owner->page_authority_circuit_broken() &&
        page_baseline.valid() && installed_page.valid() &&
        page_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        stroke->render_mesh_resources->paged_store_residency == page_residency &&
        stroke->render_mesh_resources->page_authority_residency_pending == nullptr &&
        ((page_owner->page_authority_active() && page_baseline.page_authority) ||
         implicit_page_source) &&
        installed_page.revision == page_baseline.revision &&
        installed_page.semantic_identity == page_baseline.semantic_identity &&
        installed_page.root_count == page_baseline.root_count &&
        installed_page.default_state == page_baseline.default_state &&
        installed_page.receipt == page_baseline.receipt &&
        installed_page.archive == page_baseline.archive &&
        installed_page.canonical_source == page_baseline.canonical_source &&
        installed_page.page_authority == page_baseline.page_authority &&
        installed_page.cpu_store_fallback_available == page_baseline.cpu_store_fallback_available &&
        installed_page.compatibility_identity_available == page_baseline.compatibility_identity_available &&
        (!page_baseline.compatibility_identity_available ||
         installed_page.compatibility_identity == page_baseline.compatibility_identity) &&
        page_baseline.root_count == stroke->source_facet_count &&
        page_baseline.revision.mesh_revision == stroke->mesh_revision &&
        page_baseline.revision.domain_revision == stroke->domain_revision &&
        page_baseline.revision == exact_store_revision &&
        exact_store_owner->store.hierarchy().default_state() == page_baseline.default_state &&
        (!page_baseline.compatibility_identity_available ||
         page_baseline.compatibility_identity == exact_store_identity);

    // A Published project-registry admission token is already the durable,
    // allocation-free proof that this exact Store tuple produced the current
    // Model annotation. This proof survives Phase-1/gizmo teardown, unlike
    // the transient compatibility owner. Requiring a second full hierarchy
    // materialization here made Legacy-only commands such as erase-all appear
    // to do nothing whenever that redundant reconstruction exceeded the
    // interactive compatibility budget. Admit the current observation and
    // use the immutable Model annotation directly when every published field
    // still matches. Any annotation, mesh, revision, Store-identity, pending
    // work, or publication drift is rejected by admit_volume().
    SurfacePaintAuthorityAdmissionToken registry_admission_token;
    GpuPaintAuthorityProjectReport registry_admission_report;
    GpuPaintAuthorityProjectStatus registry_admission_status =
        GpuPaintAuthorityProjectStatus::NotApplicable;
    bool registry_published_annotation_exact = false;
    if (has_registered_authority) {
        registry_admission_status = registry.admit_volume(
            authority_observation, registry_admission_token,
            registry_admission_report);
        registry_published_annotation_exact =
            registry_admission_status ==
                GpuPaintAuthorityProjectStatus::Ready &&
            registry_admission_token.volume_id == volume->id().id &&
            registry_admission_token.mesh_hash == mesh_hash &&
            registry_admission_token.store_revision ==
                exact_store_revision &&
            registry_admission_token.store_identity ==
                exact_store_identity &&
            registry_admission_token.annotation_token == annotation_token &&
            registry_admission_report.published_barrier ==
                registry_admission_token.barrier &&
            registry_admission_report.published_annotation_token ==
                annotation_token;
    }

    const bool local_annotation_exact = stroke != nullptr &&
        stroke->hierarchy_compatibility_pending == nullptr &&
        stroke->hierarchy_compatibility.published_value_matches(
            volume->id().id, exact_store_revision, exact_store_identity,
            mesh_hash, gpu_paint_target_annotation(*volume));
    const bool allow_async_snapshot = !demote_after_sync &&
        m_tool_type == ToolType::BUCKET_FILL && reason != nullptr &&
        (std::strcmp(reason, "unsupported_fill_preview") == 0 ||
         std::strcmp(reason, "legacy_tool_display") == 0);
    // Keep the project registry in the hot gate: a local display cache cannot
    // bypass a new durable obligation, pending publication or history restore.
    if (!demote_after_sync && cached_annotation_exact &&
        !live->gpu_fill_exact_snapshot_pending() &&
        !live->has_deferred_state() && !live->source_geometry_deferred() &&
        stroke->legacy_display_selector_address == live &&
        stroke->legacy_display_selector_content_revision == live->fill_region_revision() &&
        stroke->legacy_display_selector_revision == exact_store_revision &&
        stroke->legacy_display_store_identity == exact_store_identity &&
        (registry_published_annotation_exact || (registry_not_applicable && local_annotation_exact) ||
         (allow_async_snapshot && page_projection_source))) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                << " mesh_idx=" << mesh_idx
                << " result=ready source=verified_selector_cache demote=0"
                << " reason=" << (reason != nullptr ? reason : "unspecified")
                << " live_already_exact=1 mesh_hash_reused=1 selector_serialized=0"
                << " page_projection_cached=" << int(allow_async_snapshot && page_projection_source)
                << " total_us=" << PaintProfiling::timestamp_us() - preflight_started
                << " model_mutated=0";
        });
        return true;
    }
    if (stroke != nullptr &&
        exact_store_owner == &stroke->sparse_hierarchy_store &&
        !local_annotation_exact && !registry_published_annotation_exact) {
        const CompatibilityProducerGate producer_gate =
            ensure_gpu_paint_compatibility_producer(
                *stroke, *volume,
                gpu_paint_target_annotation(*volume),
                gpu_paint_annotation_target(),
                GpuPaintHierarchyRolloutStage::HierarchyAuthority,
                mesh_hash,
                gpu_paint_hierarchy_compatibility_consumer_budget(),
                "legacy_handoff", static_cast<size_t>(mesh_idx));
        if (producer_gate != CompatibilityProducerGate::CandidateReady) {
            if (producer_gate == CompatibilityProducerGate::Deferred) {
                if (deferred) *deferred = true;
                m_parent.set_as_dirty();
                m_parent.request_extra_frame();
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                    << " mesh_idx=" << mesh_idx
                    << " result="
                    << (producer_gate == CompatibilityProducerGate::Deferred ?
                            "deferred" : "rejected")
                    << " source=background_single_producer"
                    << " reason="
                    << (reason != nullptr ? reason : "unspecified")
                    << " model_mutated=0 authority_retained=1"
                    << " gui_materialization=0";
            });
            return false;
        }
    }

    // A project-registry-only restore has no Phase-1 task owner on which to
    // retain a detached result. Keep its rare synchronous recovery path. A
    // live runtime owner was handled above and may never perform this large
    // materialization on the GUI thread.
    GpuPaintHierarchyCompatibilityOwner recovered_owner;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>
        recovered_candidate;
    GpuPaintHierarchyCompatibilityReport recovered_report;
    const TriangleSelector::TriangleSplittingData* exact_data = nullptr;
    const char* source = "none";
    if (stroke != nullptr &&
        stroke->hierarchy_compatibility_pending != nullptr &&
        stroke->hierarchy_compatibility_pending->ready() &&
        stroke->hierarchy_compatibility_pending
                ->source_annotation_timestamp() != 0u &&
        stroke->hierarchy_compatibility_pending
                ->source_annotation_timestamp() ==
            gpu_paint_target_annotation(*volume).timestamp() &&
        stroke->hierarchy_compatibility_pending->revision() ==
            exact_store_revision &&
        stroke->hierarchy_compatibility_pending->store_identity() ==
            exact_store_identity) {
        exact_data = &stroke->hierarchy_compatibility_pending->selector_data();
        source = "pending_candidate";
    } else if (local_annotation_exact) {
        exact_data = &gpu_paint_target_annotation(*volume).get_data();
        source = "published_annotation";
    } else if (registry_published_annotation_exact) {
        exact_data = &gpu_paint_target_annotation(*volume).get_data();
        source = "published_registry_admission";
    } else if (stroke == nullptr) {
        GpuPaintHierarchyCompatibilityPrepareRequest request;
        request.rollout_stage =
            GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        request.volume_id = volume->id().id;
        request.revision = exact_store_revision;
        request.store_identity = exact_store_identity;
        request.structural_store_published = true;
        request.has_pending_work = false;
        request.budget = gpu_paint_hierarchy_compatibility_default_budget();
        request.mesh_hash = mesh_hash;
        if (volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash == mesh_hash)
            request.inherited_legacy_baseline =
                volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data;
        try {
            recovered_candidate = std::make_unique<
                GpuPaintHierarchyCompatibilityCandidate>();
            if (gpu_paint_prepare_hierarchy_compatibility_candidate(
                    recovered_owner, exact_store_owner->store,
                    volume->mesh(), request, *recovered_candidate,
                    recovered_report) ==
                    GpuPaintHierarchyCompatibilityStatus::Prepared &&
                recovered_candidate->ready() &&
                recovered_candidate->revision() == request.revision &&
                recovered_candidate->store_identity() ==
                    request.store_identity &&
                recovered_candidate->selector_data() ==
                    gpu_paint_target_annotation(*volume).get_data()) {
                exact_data = &recovered_candidate->selector_data();
                source = restored_registry_store != nullptr ?
                    "durable_registry_materialization" :
                    "restored_store_materialization";
            }
        } catch (const std::bad_alloc&) {
            exact_data = nullptr;
        } catch (...) {
            exact_data = nullptr;
        }
    }
    if (exact_data == nullptr) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                << " mesh_idx=" << mesh_idx
                << " result=rejected"
                << " source=" << source
                << " failure=exact_compatibility_unavailable"
                << " reason="
                << (reason != nullptr ? reason : "unspecified")
                << " registered_authority="
                << PaintProfiling::bool_flag(has_registered_authority)
                << " registry_admission_status="
                << static_cast<uint32_t>(registry_admission_status)
                << " registry_admission_core_status="
                << surface_paint_authority_obligation_status_name(
                       registry_admission_report.core_status)
                << " registry_annotation_exact="
                << PaintProfiling::bool_flag(
                       registry_published_annotation_exact)
                << " recovered_status="
                << gpu_paint_hierarchy_compatibility_status_name(
                       recovered_report.status)
                << " recovered_required_bytes="
                << recovered_report.materialization_report.required
                       .total_accounted_bytes
                << " model_mutated=0";
        });
        return false;
    }

    // Complete every allocating operation before project-registry demotion.
    // Once can_replace_mutable_state_from() succeeds, the eventual selector
    // publication is a no-throw swap against the same immutable mesh object.
    bool live_already_exact = false;
    std::unique_ptr<TriangleSelector> prepared_selector;
    TriangleSelector::StateOnlySyncPlan state_only_plan;
    bool state_only_prepared = false, async_snapshot_used = false, selector_serialized = false;
    uint64_t state_only_prepare_us = 0u, selector_apply_us = 0u;
    const uint64_t previous_topology_revision = live->fill_region_topology_revision();
    auto defer_exact_snapshot = [&](bool failed = false) {
        if (deferred) *deferred = !failed;
        // A terminal optional failure retains the Page display and its key,
        // but cannot perpetuate a render/hover polling loop. New input or an
        // authority change may explicitly enter this preflight again.
        if (!failed) {
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                << " mesh_idx=" << mesh_idx
                << " result=" << (failed ? "failed" : "pending")
                << " source=background_exact_selector terminal=" << int(failed)
                << " reason=" << reason
                << " state_only_prepare_us=" << state_only_prepare_us
                << " selector_serialized=" << PaintProfiling::bool_flag(selector_serialized)
                << " total_us=" << PaintProfiling::timestamp_us() - preflight_started
                << " model_mutated=0 authority_retained=1 gui_materialization=0";
        });
        return false;
    };
    // Entry-only source geometry can leave its lazy representation
    // only through the existing bounded detached proof worker.
    // Failure must retain this exact live value and Authority.
    const bool require_bounded_snapshot = live->source_geometry_deferred();
    const bool optional_lazy_display = require_bounded_snapshot && !demote_after_sync && reason != nullptr &&
        (std::strcmp(reason, "legacy_tool_display") == 0 ||
         std::strcmp(reason, "unsupported_fill_preview") == 0 ||
         std::strcmp(reason, "unsupported_fill_wheel_preview") == 0);
    // A queued caller owns immutable input and can wait for the worker. Direct
    // legacy GUI callers own this one click only: use the existing conservative
    // finite admission before privately preparing their exact CPU representation.
    const bool bounded_sync_operation = require_bounded_snapshot && deferred == nullptr && !optional_lazy_display;
    bool selector_prepared = false;
    try {
        if (bounded_sync_operation) {
            // Cancellation keeps a running worker owned until it finishes.
            // Charge all retained optional storage/reservations conservatively
            // so a synchronous candidate cannot overlap an unaccounted worker.
            live->discard_gpu_fill_exact_snapshot();
            auto ledger = surface_paint_host_memory().stats();
            const uint64_t optional_bytes = live->gpu_fill_retained_host_bytes();
            ledger.used_bytes = gpu_paint_memory_add(ledger.used_bytes, optional_bytes);
            const auto device = gpu_paint_query_memory_budget(0u);
            const uint64_t gpu_headroom = device.telemetry.compute_supported ? device.gpu_limit_bytes : UINT64_MAX;
            const auto plan = gpu_paint_plan_entry_fallback(surface_paint_query_host_memory(), ledger,
                volume->mesh().facets_count(), volume->mesh().its.vertices.size(),
                exact_data->bitstream.size() / 4u, gpu_headroom);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
                    << " mesh_idx=" << mesh_idx
                    << " result=" << (plan.admitted ? "admitted" : "rejected")
                    << " source=bounded_sync_selector"
                    << " failure=" << (plan.admitted ? "none" : "host_or_gpu_budget")
                    << " reason=" << (reason != nullptr ? reason : "unspecified")
                    << " host_peak_bound=" << plan.host_bytes << " gpu_bound=" << plan.gpu_bytes
                    << " optional_retained_bytes=" << optional_bytes
                    << " model_mutated=0 authority_retained=1";
            });
            if (!plan.admitted) return false;
            prepared_selector = std::make_unique<TriangleSelector>(volume->mesh());
            prepared_selector->deserialize(*exact_data, false);
            selector_prepared = prepared_selector->serialize() == *exact_data &&
                !prepared_selector->source_geometry_deferred() &&
                !prepared_selector->has_deferred_state() &&
                live->can_replace_mutable_state_from(*prepared_selector);
            if (!selector_prepared) return false;
        }
        if (!selector_prepared &&
            (live->gpu_fill_exact_snapshot_pending() || allow_async_snapshot || require_bounded_snapshot)) {
            // Both optional bucket display routes share one immutable proof job.
            // Clicks/demotion also consume an existing job before any fallback.
            const auto status = live->prepare_gpu_fill_exact_snapshot(*exact_data,
                prepared_selector, state_only_plan);
            if (status == GpuPaintFillStepStatus::Pending) return defer_exact_snapshot();
            if (status == GpuPaintFillStepStatus::Complete) {
                state_only_prepared = state_only_plan.ready() &&
                    live->state_only_sync_plan_current(state_only_plan);
                selector_prepared = state_only_prepared ||
                    (prepared_selector != nullptr &&
                     !prepared_selector->source_geometry_deferred() &&
                     !prepared_selector->has_deferred_state() &&
                     live->can_replace_mutable_state_from(*prepared_selector));
                async_snapshot_used = selector_prepared;
            }
            if (!selector_prepared && (allow_async_snapshot || require_bounded_snapshot))
                return defer_exact_snapshot(true);
            if (!selector_prepared)
                live->discard_gpu_fill_exact_snapshot();
        }
        if (!selector_prepared) {
            selector_serialized = true;
            // An exact deferred payload still has no queryable leaf geometry.
            // Prepare a detached materialized selector before publishing it.
            if (!live->has_deferred_state() && !live->source_geometry_deferred() &&
                live->serialize() == *exact_data) {
                live_already_exact = true;
                selector_prepared = true;
            } else {
                // Exact editing retains its synchronous admission rules. The
                // two optional read-only routes never execute this full scan.
                const uint64_t state_only_started = PaintProfiling::timestamp_us();
                state_only_prepared = live->prepare_state_only_deserialize(*exact_data, state_only_plan);
                state_only_prepare_us = PaintProfiling::timestamp_us() - state_only_started;
                if (state_only_prepared) {
                    selector_prepared = true;
                } else {
                    prepared_selector = std::make_unique<TriangleSelector>(volume->mesh());
                    prepared_selector->deserialize(*exact_data, false);
                    selector_prepared = prepared_selector->serialize() == *exact_data &&
                        live->can_replace_mutable_state_from(*prepared_selector);
                }
            }
        }
    } catch (const std::bad_alloc&) {
        selector_prepared = false;
    } catch (...) {
        selector_prepared = false;
    }

    // A terminal optional failure must not retain its payload into a later
    // successful exact edit or block that edit's derived fill preparation.
    if (selector_prepared && !async_snapshot_used && !allow_async_snapshot)
        live->discard_gpu_fill_exact_snapshot();

    // Preview-only calls are also the first pass of multi-volume Legacy
    // operations. Prove now that a later forget() targets either this exact
    // Store record or no record at all. The GUI owner thread serializes both
    // passes, so the subsequent non-allocating removal cannot discover a
    // half-way materialization failure after earlier volumes were demoted.
    if (selector_prepared && !demote_after_sync) {
        GpuPaintAuthorityProjectObservation observation;
        GpuPaintAuthorityProjectReport report;
        const GpuPaintAuthorityProjectStatus status =
            registry.observe_volume(
                authority_key, annotation_token, false, observation, report);
        const bool registry_preflight =
            (status == GpuPaintAuthorityProjectStatus::NotApplicable &&
             report.core_status ==
                 SurfacePaintAuthorityObligationStatus::NotApplicable) ||
            (status == GpuPaintAuthorityProjectStatus::Ready &&
             observation.authority.store_revision ==
                 exact_store_revision &&
             observation.authority.store_identity == exact_store_identity) ||
            (page_projection_source &&
             status == GpuPaintAuthorityProjectStatus::Ready);
        selector_prepared = registry_preflight;
    }

    bool synchronized = selector_prepared;
    if (synchronized && !live_already_exact) {
        const uint64_t apply_started = PaintProfiling::timestamp_us();
        const bool replaced = state_only_prepared ?
            live->apply_state_only_deserialize(state_only_plan) :
            live->replace_mutable_state_from(*prepared_selector);
        selector_apply_us = PaintProfiling::timestamp_us() - apply_started;
        assert(replaced);
        synchronized = replaced;
    }
    if (synchronized && !live_already_exact) {
        m_seed_fill_last_mesh_id = -1;
        live->request_update_render_data(true);
        live->set_wireframe_needed(true);
    }

    // The exact selector swap is derived-state publication only and cannot
    // fail after the preflight above. Release the durable obligation second;
    // if that release is rejected, the Authority Store remains authoritative
    // and the newly synchronized selector is simply its exact derived view.
    bool demoted = !demote_after_sync;
    if (synchronized && demote_after_sync)
        demoted = demote_gpu_paint_hierarchy_authority(
            mesh_idx, reason, &exact_store_revision,
            &exact_store_identity);
    const bool edit_admitted = synchronized && demoted;
    if (edit_admitted && !demote_after_sync && stroke != nullptr &&
        stroke->sparse_hierarchy_store.initialized) {
        stroke->legacy_display_selector_valid = true;
        stroke->legacy_display_selector_revision = stroke->sparse_hierarchy_store.store.revision();
        stroke->legacy_display_annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
        stroke->legacy_display_selector_address = live;
        stroke->legacy_display_selector_content_revision = live->fill_region_revision();
        stroke->legacy_display_store_identity = exact_store_identity;
        stroke->legacy_display_mesh_hash = mesh_hash;
        stroke->legacy_display_annotation_token = annotation_token;
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_legacy_selector_preflight"
            << " mesh_idx=" << mesh_idx
            << " result=" << (edit_admitted ? "ready" : "rejected")
            << " source=" << source
            << " demote="
            << PaintProfiling::bool_flag(
                   edit_admitted && demote_after_sync)
            << " reason=" << (reason != nullptr ? reason : "unspecified")
            << " live_already_exact=" << PaintProfiling::bool_flag(live_already_exact)
            << " mesh_hash_reused=" << PaintProfiling::bool_flag(cached_mesh_exact)
            << " selector_serialized=" << PaintProfiling::bool_flag(selector_serialized)
            << " selector_sync=" << (live_already_exact ? "already_exact" :
                state_only_prepared ? (async_snapshot_used ? "async_state_only" : "state_only") :
                async_snapshot_used ? "async_full_replace" : "full_replace")
            << " state_only_prepare_us=" << state_only_prepare_us
            << " state_only_verified_nodes=" << state_only_plan.verified_node_count()
            << " state_only_verified_leaves=" << state_only_plan.verified_leaf_count()
            << " state_only_changed_leaves=" << state_only_plan.changed_leaf_count()
            << " selector_apply_us=" << selector_apply_us
            << " topology_preserved=" << PaintProfiling::bool_flag(
                synchronized && previous_topology_revision == live->fill_region_topology_revision())
            << " total_us=" << PaintProfiling::timestamp_us() - preflight_started
            << " model_mutated=0";
    });
    return edit_admitted;
}

bool GLGizmoPainterBase::demote_gpu_paint_hierarchy_authority(
    int mesh_idx, const char* reason,
    const SurfacePaintRevision* expected_revision,
    const SurfacePaintSparseStructuralIdentity* expected_store_identity)
{
    // Direct model/annotation callers must obey the same all-volume admission.
    if (!gpu_paint_legacy_edit_allowed(reason)) return false;
    if ((expected_revision == nullptr) !=
        (expected_store_identity == nullptr))
        return false;
    GpuPaintStrokeMeshResources* stroke = gpu_paint_stroke_mesh(mesh_idx);
    GpuPaintMeshResources* render =
        m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const bool had_local_authority = stroke != nullptr &&
        (stroke->sparse_hierarchy_store.initialized ||
         stroke->hierarchy_compatibility.requires_compatibility_publication() ||
         stroke->hierarchy_compatibility_pending != nullptr);
    GpuPaintAuthorityProjectStatus registry_status =
        GpuPaintAuthorityProjectStatus::NotApplicable;
    GpuPaintAuthorityProjectStatus observation_status =
        GpuPaintAuthorityProjectStatus::NotApplicable;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectReport observation_report;
    const ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    const Model* model = object != nullptr ? object->get_model() : nullptr;
    const ModelVolume* volume = nullptr;
    int part_index = -1;
    if (object != nullptr) {
        for (const ModelVolume* candidate : object->volumes) {
            if (candidate == nullptr || !candidate->is_model_part())
                continue;
            if (++part_index == mesh_idx) {
                volume = candidate;
                break;
            }
        }
    }
    if (model == nullptr || volume == nullptr)
        return false;

    uint64_t mesh_hash = 0u;
    uint64_t annotation_token = 0u;
    if (!gpu_paint_hierarchy_compatibility_mesh_hash(
            volume->mesh(), mesh_hash) ||
        !gpu_paint_authority_annotation_token(
            gpu_paint_target_annotation(*volume).get_data(), annotation_token))
        return false;
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = gpu_paint_annotation_target();
    key.project_identity = model->id().id;
    key.object_id = object->id().id;
    key.volume_id = volume->id().id;
    key.mesh_hash = mesh_hash;
    GpuPaintAuthorityProjectObservation observation;
    GpuPaintAuthorityProjectRegistry& registry =
        gpu_paint_authority_project_registry(gpu_paint_annotation_target());
    observation_status = registry.observe_volume(
        key, annotation_token, false, observation, observation_report);
    const bool has_registered_authority = observation_status ==
        GpuPaintAuthorityProjectStatus::Ready;
    const bool registry_not_applicable = observation_status ==
            GpuPaintAuthorityProjectStatus::NotApplicable &&
        observation_report.core_status ==
            SurfacePaintAuthorityObligationStatus::NotApplicable;
    if (!has_registered_authority && !registry_not_applicable)
        return false;
    const bool had_authority =
        had_local_authority || has_registered_authority;
    if (!had_authority)
        return true;

    SurfacePaintRevision authoritative_revision;
    SurfacePaintSparseStructuralIdentity authoritative_identity;
    bool has_authoritative_tuple = false;
    if (stroke != nullptr && stroke->sparse_hierarchy_store.initialized) {
        authoritative_revision =
            stroke->sparse_hierarchy_store.store.revision();
        authoritative_identity =
            stroke->sparse_hierarchy_store.store.identity();
        has_authoritative_tuple = true;
        if ((expected_revision != nullptr &&
             *expected_revision != authoritative_revision) ||
            (expected_store_identity != nullptr &&
             *expected_store_identity != authoritative_identity))
            return false;
    } else if (expected_revision != nullptr &&
               expected_store_identity != nullptr) {
        // A caller with no transient Store reaches here only after restoring,
        // materializing, and exact-selector validating the durable Store.
        authoritative_revision = *expected_revision;
        authoritative_identity = *expected_store_identity;
        has_authoritative_tuple = true;
    } else if (has_registered_authority) {
        // A Legacy "erase all" can be invoked after Phase-1 was released
        // (for example, immediately after reopening a painter or while the
        // GPU gate is temporarily unavailable).  The project registry is the
        // durable owner in that state, so use its exact tuple for the
        // failure-atomic forget below instead of leaving the old Store
        // obligation behind to be restored on the next render.
        authoritative_revision = observation.authority.store_revision;
        authoritative_identity = observation.authority.store_identity;
        has_authoritative_tuple = true;
    }
    if (has_registered_authority &&
        (!has_authoritative_tuple ||
         observation.authority.store_revision != authoritative_revision ||
         observation.authority.store_identity != authoritative_identity))
        return false;

    // Construct every replacement that may allocate before touching the
    // project registry. After forget_volume() succeeds, this function is a
    // strictly no-throw local transition: movable owners exchange only
    // unique/shared pointers, while the empty hierarchy move transfers its
    // already-constructed map. This preserves registry/runtime atomicity even
    // under allocation failure.
    static_assert(std::is_nothrow_move_assignable_v<
                  GpuPaintSparseHierarchyStoreOwner>);
    static_assert(std::is_nothrow_move_assignable_v<
                  GpuPaintHierarchyCompatibilityOwner>);
    static_assert(std::is_nothrow_move_assignable_v<
                  SurfacePaintSparseHierarchy>);
    std::optional<GpuPaintSparseHierarchyStoreOwner> empty_store_owner;
    std::optional<GpuPaintHierarchyCompatibilityOwner>
        empty_compatibility_owner;
    std::optional<SurfacePaintSparseHierarchy> empty_shadow;
    if (stroke != nullptr) {
        try {
            empty_store_owner.emplace();
            empty_compatibility_owner.emplace();
            empty_shadow.emplace();
        } catch (const std::bad_alloc&) {
            return false;
        } catch (...) {
            return false;
        }
    }

    bool registry_released = registry_not_applicable;
    if (has_registered_authority) {
        registry_status = registry.forget_volume(
            model->id().id, object->id().id, volume->id().id,
            registry_report);
        registry_released = registry_status ==
            GpuPaintAuthorityProjectStatus::Applied;
    }

    // A registry mismatch, wrong-thread result, or an existing obligation that
    // could not be forgotten leaves every runtime owner and renderer qualifier
    // intact. The caller must reject the unsupported edit in that case.
    if (!registry_released) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_authority_demotion"
                << " mesh_idx=" << mesh_idx
                << " result=rejected"
                << " reason="
                << (reason != nullptr ? reason : "unspecified")
                << " project_registry_status="
                << static_cast<uint32_t>(registry_status)
                << " project_registry_core_status="
                << surface_paint_authority_obligation_status_name(
                       registry_report.core_status)
                << " observation_status="
                << static_cast<uint32_t>(observation_status)
                << " observation_core_status="
                << surface_paint_authority_obligation_status_name(
                       observation_report.core_status)
                << " local_authority_retained=1";
        });
        return false;
    }
    // A project-owned worker or terminal negative cache belongs to the
    // authority generation that has just been demoted. Retire it before the
    // next Legacy/GPU edit can reuse the same volume key; a late callback is
    // then unable to publish the superseded annotation or suppress a valid
    // materialization for the replacement generation.
    cancel_gpu_paint_page_preparation("cpu_demotion");
    gpu_paint_invalidate_project_compatibility(key);
    // The selector operation admitted below becomes a new CPU-owned baseline.
    // Re-enter Authority from the completed Legacy annotation, which retains
    // mixed/split facet colors that the Phase-0 mirror cannot represent.
    // Defer until the Legacy edit has released its mouse button; the current
    // generation's runtime and compatibility cleanup follows below.
    const bool pinned_cpu = mesh_idx >= 0 && size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)];
    if (!pinned_cpu && gpu_paint_acceleration_enabled()) m_gpu_paint_phase1_reseed_pending = true;
    if (stroke != nullptr) {
        // Runtime release and renderer invalidation below are owner-thread GL
        // cleanup only. They allocate no host memory; GL cleanup failure may
        // leave deferred physical objects but cannot resurrect the registry
        // obligation or throw across this completed demotion boundary.
        if (stroke->hierarchy_compatibility_pending != nullptr) {
            gpu_paint_cancel_hierarchy_compatibility_candidate(
                stroke->hierarchy_compatibility,
                *stroke->hierarchy_compatibility_pending);
            stroke->hierarchy_compatibility_pending.reset();
            stroke->hierarchy_compatibility_auto_publish_suppressed = false;
        }
        // Detached workers own no live state; dropping this handle is the
        // non-blocking cancellation boundary. Any late result self-retires and
        // cannot be observed after authority demotion.
        stroke->hierarchy_compatibility_prewarm.reset();
        stroke->hierarchy_compatibility_materialization.reset();
        stroke->hierarchy_compatibility_lane_wait.reset();
        stroke->hierarchy_compatibility_exact_autostart_pending = false;
        gpu_paint_persistent_hierarchy_working_release(
            stroke->persistent_hierarchy_working);
        stroke->persistent_hierarchy_commit_handoff_pending = false;
        stroke->persistent_hierarchy_commit_handoff_direct = false;
        stroke->persistent_hierarchy_commit_handoff_revision = 0u;
        stroke->persistent_hierarchy_commit_handoff_logical_hash = 0u;
        stroke->persistent_hierarchy_commit_handoff_structural_identity = {};
        stroke->persistent_hierarchy_commit_handoff_working_revision = 0u;
        stroke->sparse_hierarchy_store = std::move(*empty_store_owner);
        stroke->hierarchy_compatibility =
            std::move(*empty_compatibility_owner);
        stroke->authority_baseline = std::move(*empty_shadow);
        stroke->authority_baseline_initialized = false;
        stroke->authority_baseline_mesh_revision = 0u;
        stroke->authority_baseline_domain_revision = 0u;
        stroke->authority_baseline_commit_revision = 0u;
        stroke->authority_baseline_logical_hash = 0u;
    }
    if (render != nullptr)
        gpu_paint_invalidate_mesh_hierarchy(*render);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_authority_demotion"
            << " mesh_idx=" << mesh_idx
            << " result=" << (had_authority ? "demoted" : "not_owned")
            << " reason=" << (reason != nullptr ? reason : "unspecified")
            << " project_registry_status="
            << static_cast<uint32_t>(registry_status)
            << " project_registry_core_status="
            << surface_paint_authority_obligation_status_name(
                   registry_report.core_status)
            << " legacy_selector_authoritative=1"
            << " structural_history_retained=0";
    });
    return true;
}

GpuPaintHierarchyCompatibilityAdmission GLGizmoPainterBase::acquire_gpu_paint_hierarchy_compatibility_barriers(
    GpuPaintHierarchyCompatibilityConsumer consumer,
    std::vector<SurfacePaintCompatibilityBarrierToken>* out_tokens,
    bool materialize_deferred)
{
    const GpuPaintHierarchyRolloutStage stage = gpu_paint_requested_hierarchy_rollout_stage();
    if (!gpu_paint_hierarchy_authority_enabled(stage))
        return GpuPaintHierarchyCompatibilityAdmission::NotApplicable;

    // A Page value can be newer than the last CPU Store and its Published
    // barrier. In particular, multi-volume close publishes one volume at a
    // time: save/slice must not admit a partly updated Model during that work.
    if (m_gpu_paint_page_legacy_materialization_required) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_admission"
                << " result=deferred reason=page_consumer_handoff_required"
                << " close_running=" << (m_gpu_paint_page_close ? 1 : 0);
        });
        return m_gpu_paint_page_close ? GpuPaintHierarchyCompatibilityAdmission::Deferred :
            GpuPaintHierarchyCompatibilityAdmission::Rejected;
    }

    const bool pending_authority_stroke = m_gpu_paint_stroke_session.active &&
                                          m_gpu_paint_stroke_session.resolved_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
                                          m_gpu_paint_stroke_session.resolved_path.commit == CommitBackend::StructuralStore;
    if (pending_authority_stroke || gpu_paint_finalization_active() ||
        !m_gpu_paint_queue.pending.empty()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_admission"
                << " result=rejected reason=pending_authority_stroke"
                << " consumer=" << (consumer == GpuPaintHierarchyCompatibilityConsumer::Save ? "save" : "slice")
                << " mesh_idx=" << m_gpu_paint_stroke_session.mesh_idx << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " queued_strokes=" << m_gpu_paint_queue.pending.size()
                << " finalization_active=" << PaintProfiling::bool_flag(gpu_paint_finalization_active());
        });
        return GpuPaintHierarchyCompatibilityAdmission::Rejected;
    }

    // A native Page may be the only current value after a packed save. Do
    // not count its previous Store as an alternative source, even on Undo.
    const auto uses_page_final = [&](const GpuPaintStrokeMeshResources& resources) {
        // Save and Slice consume the same published annotation. A slice
        // immediately after saving in the painter must see that same revision.
        if (!m_gpu_paint_resources) return false;
        const auto* render = m_gpu_paint_resources->mesh(resources.mesh_idx);
        const auto owner = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        return owner && gpu_paint_page_final_eligible(owner->current_page_baseline());
    };
    const auto needs_barrier = [&](const GpuPaintStrokeMeshResources& resources) {
        return resources.sparse_hierarchy_store.initialized ||
               resources.hierarchy_compatibility.requires_compatibility_publication() || uses_page_final(resources);
    };
    size_t required_count = 0u;
    for (const GpuPaintStrokeMeshResources& resources : m_gpu_paint_stroke_resources) {
        // An initialized structural Store is itself an Authority owner. This
        // catches lifecycle/reconciliation gaps where the derived W4 owner was
        // lost: admission rejects unpublished rather than silently treating the
        // mesh as legacy. The explicit claim also covers invariant failure after
        // the projection Store crossed its no-replay boundary.
        if (needs_barrier(resources)) ++required_count;
    }
    if (required_count == 0u)
        return GpuPaintHierarchyCompatibilityAdmission::NotApplicable;

    // Selection-independent volume resolution: save/slice may start after the
    // canvas selection changed or cleared. mesh_idx is local to one
    // ModelObject, so it is not a project-wide identity: two painted objects
    // commonly both own mesh_idx=0. Resolve each live Phase-1 resource by the
    // exact ModelVolume id cached when that resource was built. Looking up the
    // first object that owns any authority record would pair the current
    // resource with another object's mesh as soon as two objects had records,
    // causing a false MeshMismatch and blocking slicing.
    Model* model = wxGetApp().plater() != nullptr ?
        &wxGetApp().plater()->model() : nullptr;
    std::vector<ModelVolume*> volumes(
        m_gpu_paint_stroke_resources.size(), nullptr);
    size_t failed_mesh_index = std::numeric_limits<size_t>::max();
    uint64_t failed_volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    const char* resolution_failure = nullptr;
    size_t absent_resource_count = 0u;
    for (size_t mesh_index = 0u;
         mesh_index < m_gpu_paint_stroke_resources.size(); ++mesh_index) {
        const GpuPaintStrokeMeshResources& resources =
            m_gpu_paint_stroke_resources[mesh_index];
        if (!needs_barrier(resources)) continue;

        failed_mesh_index = mesh_index;
        failed_volume_id = resources.authority_mesh_hash_volume_id;
        if (model == nullptr || !resources.authority_mesh_hash_valid ||
            resources.authority_mesh_hash == 0u ||
            resources.authority_mesh_hash_mesh_revision !=
                resources.mesh_revision) {
            resolution_failure = "resource_identity_unavailable";
            break;
        }

        const auto scope = gpu_paint_compatibility_volume_scope(model, failed_volume_id);
        resolution_failure = scope.failure;
        if (resolution_failure != nullptr)
            break;
        volumes[mesh_index] = scope.volume;
        if (volumes[mesh_index] == nullptr) {
            // A valid ID that disappeared is not an obligation of an imported
            // replacement. Keep retained history for Undo; never rebind by
            // mesh index, publish its payload or reset the project registry.
            ++absent_resource_count;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_scope"
                    << " result=excluded reason=volume_absent_from_live_model"
                    << " consumer=" << (consumer == GpuPaintHierarchyCompatibilityConsumer::Save ? "save" : "slice")
                    << " project_id=" << model->id().id
                    << " mesh_idx=" << mesh_index
                    << " cached_volume_id=" << failed_volume_id
                    << " scope_policy=live_model_volume_ids_v1";
            });
        }
    }

    // Unavailable or ambiguous identities still reject; only proven absence
    // excludes a retained resource from the current consumer scope.
    if (resolution_failure != nullptr) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_admission"
                << " result=rejected reason=" << resolution_failure
                << " consumer=" << (consumer == GpuPaintHierarchyCompatibilityConsumer::Save ? "save" : "slice")
                << " mesh_idx=" << failed_mesh_index
                << " expected_volume_id=" << failed_volume_id
                << " required_count=" << required_count
                << " resource_count=" << m_gpu_paint_stroke_resources.size();
        });
        return GpuPaintHierarchyCompatibilityAdmission::Rejected;
    }
    required_count -= absent_resource_count;
    if (required_count == 0u)
        return GpuPaintHierarchyCompatibilityAdmission::NotApplicable;

    // Commit normally uses a latency-oriented budget. An explicit save/slice
    // may request the larger bounded consumer budget, but the work still stays
    // on the single detached producer. This call either moves a Ready result or
    // returns Deferred; it never performs whole-model materialization on the
    // GUI thread and never admits stale annotation while waiting.
    const char* consumer_name =
        consumer == GpuPaintHierarchyCompatibilityConsumer::Save ?
            "save" : "slice";
    const auto reuse_published_registry_barrier = [&](size_t mesh_index,
        SurfacePaintCompatibilityBarrierToken& out_barrier) {
        try {
            if (m_gpu_paint_stroke_session.active) return false;
            const auto& resources = m_gpu_paint_stroke_resources[mesh_index];
            const ModelVolume* volume = volumes[mesh_index];
            const auto* render = resources.render_mesh_resources;
            if (!volume || !m_gpu_paint_resources || !render ||
                m_gpu_paint_resources->mesh(resources.mesh_idx) != render ||
                render->page_authority_residency_pending || !render->paged_store_residency ||
                render->paged_store_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
                resources.authority_mesh_identity.owner_before(volume->mesh_ptr()) ||
                volume->mesh_ptr().owner_before(resources.authority_mesh_identity))
                return false;
            const auto owner = render->paged_store_residency->canonical_store_owner();
            const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
            GpuPaintAuthorityCompatibilityReceipt publication;
            const bool direct = uses_page_final(resources);
            if (!gpu_paint_same_compatibility_page_baseline(baseline, render->paged_store_residency->page_baseline()) ||
                baseline.revision.mesh_revision != render->mesh_revision ||
                baseline.revision.domain_revision != render->domain_revision ||
                baseline.root_count != render->source_facet_count ||
                !gpu_paint_page_publication_current(*volume, resources, owner, baseline, direct ? &publication : nullptr))
                return false;
            if (direct) {
                out_barrier = publication.barrier;
                return true;
            }
            const ModelObject* object = volume->get_object();
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = model->id().id; key.object_id = object->id().id;
            key.volume_id = volume->id().id; key.mesh_hash = resources.authority_mesh_hash;
            return gpu_paint_published_page_consumer_barrier(
                gpu_paint_authority_project_registry(key.annotation_target), key, owner, baseline,
                resources.sparse_hierarchy_store, resources.authority_annotation_token, out_barrier,
                &resources.sparse_hierarchy_page_projection_witness);
        } catch (...) { return false; }
    };
    if (materialize_deferred) {
        for (size_t mesh_index = 0u; mesh_index < volumes.size(); ++mesh_index) {
            GpuPaintStrokeMeshResources& resources =
                m_gpu_paint_stroke_resources[mesh_index];
            ModelVolume* volume = volumes[mesh_index];
            SurfacePaintCompatibilityBarrierToken durable_barrier;
            if (reuse_published_registry_barrier(mesh_index, durable_barrier))
                continue; // This exact value is already durably Published.
            if (volume && uses_page_final(resources))
                return GpuPaintHierarchyCompatibilityAdmission::Rejected;
            if (volume == nullptr ||
                !resources.sparse_hierarchy_store.initialized ||
                !resources.hierarchy_compatibility
                     .requires_compatibility_publication())
                continue;

            const bool cached_mesh_identity_matches =
                resources.authority_mesh_hash_valid &&
                resources.authority_mesh_hash != 0u &&
                resources.authority_mesh_hash_volume_id == volume->id().id &&
                resources.authority_mesh_hash_mesh_revision ==
                    resources.mesh_revision;
            if (!cached_mesh_identity_matches)
                return GpuPaintHierarchyCompatibilityAdmission::Rejected;
            const SurfacePaintSparseStructuralStore& current_store =
                resources.sparse_hierarchy_store.store;
            if (resources.hierarchy_compatibility.published_value_matches(
                    volume->id().id, current_store.revision(),
                    current_store.identity(), resources.authority_mesh_hash,
                    gpu_paint_target_annotation(*volume))) {
                // The immutable PublishedRecord already sealed the exact plan,
                // selector token and barrier. Store identity, cached mesh
                // generation and annotation timestamp are sufficient here;
                // the project-wide consumer gate performs its independent
                // model identity check before save/slice begins.
                continue;
            }
            const CompatibilityProducerGate producer_gate =
                ensure_gpu_paint_compatibility_producer(
                    resources, *volume, gpu_paint_target_annotation(*volume),
                    gpu_paint_annotation_target(), stage,
                    resources.authority_mesh_hash,
                    gpu_paint_hierarchy_compatibility_consumer_budget(),
                    consumer_name, mesh_index);
            if (producer_gate == CompatibilityProducerGate::Deferred) {
                m_parent.set_as_dirty();
                m_parent.request_extra_frame();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_consumer_materialize"
                        << " result=deferred"
                        << " consumer=" << consumer_name
                        << " mesh_idx=" << mesh_index
                        << " volume_id=" << volume->id().id
                        << " gui_materialization=0 single_producer=1";
                });
                return GpuPaintHierarchyCompatibilityAdmission::Deferred;
            }
            if (producer_gate == CompatibilityProducerGate::Rejected)
                return GpuPaintHierarchyCompatibilityAdmission::Rejected;

            const GpuPaintHierarchyCompatibilityCandidate& pending =
                *resources.hierarchy_compatibility_pending;
            const bool candidate_matches = pending.ready() &&
                pending.volume_id() == volume->id().id &&
                pending.source_annotation_timestamp() != 0u &&
                pending.source_annotation_timestamp() ==
                    gpu_paint_target_annotation(*volume).timestamp() &&
                pending.revision() ==
                    resources.sparse_hierarchy_store.store.revision() &&
                pending.store_identity() ==
                    resources.sparse_hierarchy_store.store.identity();
            if (!candidate_matches) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_consumer_publish"
                        << " result=rejected reason=candidate_stale"
                        << " consumer=" << consumer_name
                        << " mesh_idx=" << mesh_index
                        << " volume_id=" << volume->id().id;
                });
                return GpuPaintHierarchyCompatibilityAdmission::Rejected;
            }

            bool had_pending = false;
            bool annotation_changed = false;
            const bool published =
                publish_pending_gpu_paint_hierarchy_compatibility(
                    static_cast<int>(mesh_index), *volume, had_pending,
                    annotation_changed, true);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_consumer_publish"
                    << " result=" << (published ? "published" : "rejected")
                    << " consumer=" << consumer_name
                    << " mesh_idx=" << mesh_index
                    << " volume_id=" << volume->id().id
                    << " had_pending="
                    << PaintProfiling::bool_flag(had_pending)
                    << " annotation_changed="
                    << PaintProfiling::bool_flag(annotation_changed);
            });
            if (!published || !had_pending)
                return GpuPaintHierarchyCompatibilityAdmission::Rejected;
        }
    }

    std::vector<SurfacePaintCompatibilityBarrierToken> tokens;
    tokens.reserve(required_count);
    for (size_t mesh_index = 0u; mesh_index < volumes.size(); ++mesh_index) {
        const GpuPaintStrokeMeshResources&         resources = m_gpu_paint_stroke_resources[mesh_index];
        const GpuPaintHierarchyCompatibilityOwner& owner     = resources.hierarchy_compatibility;
        if (volumes[mesh_index] == nullptr) continue;

        GpuPaintHierarchyCompatibilityReport  report;
        SurfacePaintCompatibilityBarrierToken token;
        GpuPaintHierarchyCompatibilityStatus  status = GpuPaintHierarchyCompatibilityStatus::StoreUnpublished;
        if (uses_page_final(resources)) {
            if (reuse_published_registry_barrier(mesh_index, token)) {
                status = GpuPaintHierarchyCompatibilityStatus::Published;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_consumer_receipt result=reused"
                        << " source=published_page_final consumer=" << consumer_name
                        << " mesh_idx=" << mesh_index << " volume_id=" << token.volume_id
                        << " commit_revision=" << token.commit_revision << " cpu_store_projection_skipped=1";
                });
            }
        } else if (resources.sparse_hierarchy_store.initialized) {
            const SurfacePaintSparseStructuralStore& current_store =
                resources.sparse_hierarchy_store.store;
            const SurfacePaintCompatibilityBarrierToken*
                published_token = owner.published_barrier_token();
            const bool cached_publication_current =
                !m_gpu_paint_stroke_session.active &&
                resources.authority_mesh_hash_valid &&
                resources.authority_mesh_hash != 0u &&
                resources.authority_mesh_hash_volume_id ==
                    volumes[mesh_index]->id().id &&
                resources.authority_mesh_hash_mesh_revision ==
                    resources.mesh_revision &&
                published_token != nullptr &&
                owner.published_value_matches(
                    volumes[mesh_index]->id().id,
                    current_store.revision(), current_store.identity(),
                    resources.authority_mesh_hash,
                    gpu_paint_target_annotation(*volumes[mesh_index]));
            if (cached_publication_current) {
                token = *published_token;
                status = GpuPaintHierarchyCompatibilityStatus::Published;
                report.status = status;
                report.publication_count = owner.publication_count();
            } else if (reuse_published_registry_barrier(mesh_index, token)) {
                status = GpuPaintHierarchyCompatibilityStatus::Published;
                report.status = status;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_consumer_receipt result=reused"
                        << " source=published_registry consumer=" << consumer_name
                        << " mesh_idx=" << mesh_index << " volume_id=" << volumes[mesh_index]->id().id
                        << " commit_revision=" << token.commit_revision
                        << " local_publication=" << owner.has_published_compatibility()
                        << " model_mutated=0 history_mutated=0 gui_materialization=0";
                });
            } else {
                // Exceptional mismatch diagnostics retain the original full
                // verifier. The normal published path above is O(1), so a
                // completed background materialization is never followed by a
                // second whole-mesh topology/plan validation on the GUI thread.
                status = gpu_paint_acquire_hierarchy_compatibility_barrier(
                    owner, stage, consumer, current_store,
                    volumes[mesh_index]->mesh(),
                    gpu_paint_target_annotation(*volumes[mesh_index]),
                    m_gpu_paint_stroke_session.active, token, report);
            }
        }

        const bool volume_matches = status == GpuPaintHierarchyCompatibilityStatus::Published &&
                                    token.volume_id == volumes[mesh_index]->id().id;
        if (!volume_matches) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_admission"
                    << " result=rejected"
                    << " consumer=" << (consumer == GpuPaintHierarchyCompatibilityConsumer::Save ? "save" : "slice")
                    << " mesh_idx=" << mesh_index << " volume_id=" << volumes[mesh_index]->id().id << " token_volume_id=" << token.volume_id
                    << " status=" << gpu_paint_hierarchy_compatibility_status_name(status)
                    << " store_initialized=" << (resources.sparse_hierarchy_store.initialized ? 1 : 0)
                    << " pending=" << (m_gpu_paint_stroke_session.active ? 1 : 0);
            });
            return GpuPaintHierarchyCompatibilityAdmission::Rejected;
        }
        tokens.emplace_back(token);
    }

    if (tokens.size() != required_count)
        return GpuPaintHierarchyCompatibilityAdmission::Rejected;

    // Failure atomicity extends to the caller's token vector: it is replaced
    // only after every relevant volume passed the complete admission loop.
    if (out_tokens != nullptr)
        *out_tokens = std::move(tokens);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_admission"
            << " result=ready"
            << " consumer=" << (consumer == GpuPaintHierarchyCompatibilityConsumer::Save ? "save" : "slice")
            << " token_count=" << required_count;
    });
    return GpuPaintHierarchyCompatibilityAdmission::Ready;
}

} // namespace Slic3r::GUI
