#include "CompatibilityProjectCoordinator.hpp"
#include "CompatibilityPublication.hpp"
#include "../Integration/DeferredProjectPageAction.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <wx/app.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Slic3r::GUI {
namespace {

using CoordinatorKey = std::tuple<uint64_t, uint64_t, uint64_t, uint8_t>;

CoordinatorKey coordinator_key(const GpuPaintAuthorityModelVolumeKey& key)
{
    return {key.project_identity, key.object_id, key.volume_id,
            static_cast<uint8_t>(key.annotation_target)};
}

struct ProjectCompatibilityEntry
{
    GpuPaintAuthorityModelVolumeKey key;
    GpuPaintAnnotationTarget annotation_target = GpuPaintAnnotationTarget::MmuSegmentation;
    // Keep the optional producer slot until its completed payload is retired.
    // Members are destroyed in reverse declaration order.
    std::shared_ptr<const void> preparation_lifetime;
    std::weak_ptr<const void> retiring_preparation;
    std::weak_ptr<const void> retiring_cold_history;
    bool preparation_retirement_logged = false;
    GpuPaintSparseHierarchyStoreOwner store;
    GpuPaintPageStoreProjectionWitness projection_witness;
    GpuPaintHierarchyCompatibilityOwner compatibility;
    // Page-native close retains authority while final encoded roots are assembled.
    // Only inherited compatibility composition uses the legacy Store fallback.
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner;
    GpuPaintCanonicalPageBaseline page_baseline;
    std::shared_ptr<const TriangleMesh> page_mesh;
    std::shared_ptr<const SurfacePaintFacetTopology> page_topology;
    GpuPaintHierarchyCompatibilityPrewarmTask topology_prewarm;
    bool page_projection_logged = false;
    bool page_materialization_started = false;
    bool legacy_page_projection_fallback = false;
    GpuPaintProjectPageState page_state = GpuPaintProjectPageState::Pending;
    const char* publication_stage = "accepted";
    size_t source_snapshot_time = 0u;
    uint64_t accepted_us = 0u, projection_ready_us = 0u, candidate_ready_us = 0u;
    bool active_painter_logged = false;
    bool superseded_preparation_logged = false;
    std::mutex materialization_mutex;
    GpuPaintHierarchyCompatibilityMaterializationTask materialization;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
    uint64_t source_annotation_timestamp = 0u;
    SurfacePaintCompatibilityBudget materialization_budget;
    SurfacePaintCompatibilityBudget materialization_retry_ceiling;
    bool materialization_retry_ceiling_limited_by_availability = false;
    uint32_t materialization_retry_count = 0u;
    std::atomic<bool> abandoned{false};
    std::atomic<bool> publication_retry_queued{false};
    // A Page handoff may observe the shared producer lane while another
    // materialization is still running. Keep that wait edge event-driven with
    // one bounded retry timer instead of leaving the entry permanently idle
    // (or spinning the GUI poll loop).
    std::atomic<bool> page_start_retry_queued{false};
    uint32_t publication_retry_count = 0u;
};

struct ProjectCompatibilityFailureMemo
{
    GpuPaintAuthorityModelVolumeKey key;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t source_annotation_timestamp = 0u;
    SurfacePaintCompatibilityBudget retry_ceiling;
    GpuPaintHierarchyCompatibilityStatus status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    uint64_t background_total_us = 0u;
};

struct ProjectCompatibilityCoordinator
{
    ProjectCompatibilityCoordinator() : owner_thread(std::this_thread::get_id()) {}

    bool on_owner_thread() const
    {
        return std::this_thread::get_id() == owner_thread;
    }

    std::thread::id owner_thread;
    std::map<CoordinatorKey, std::shared_ptr<ProjectCompatibilityEntry>> entries;
    // Legacy Store failure memos retain only scalars. Page failures remain
    // explicit entries retaining authority, but release local derived payloads.
    std::map<CoordinatorKey, ProjectCompatibilityFailureMemo> failures;
    std::map<uint64_t, std::vector<GpuPaintDeferredProjectPageAction>> page_actions;
    uint64_t action_epoch = 0u;
};

ProjectCompatibilityCoordinator& project_coordinator()
{
    // First access is an owner-thread project/gizmo transition. Intentionally
    // do not statically destroy this tiny control object: detached worker
    // watchers or a queued wx callback may still observe it while application
    // shutdown is dismantling Plater and the GL canvases. The OS reclaims it
    // at process exit, matching the scene-overlay GL state lifetime policy.
    static ProjectCompatibilityCoordinator* coordinator =
        new ProjectCompatibilityCoordinator();
    return *coordinator;
}

void cancel_page_action_batch(
    std::vector<GpuPaintDeferredProjectPageAction>& actions) noexcept
{
    for (const auto& action : actions)
        action.run_cancel();
}

void cancel_project_page_actions(
    ProjectCompatibilityCoordinator& coordinator, uint64_t project_identity) noexcept
{
    const auto found = coordinator.page_actions.find(project_identity);
    ++coordinator.action_epoch;
    if (found == coordinator.page_actions.end())
        return;
    auto actions = std::move(found->second);
    coordinator.page_actions.erase(found);
    cancel_page_action_batch(actions);
}

std::atomic<bool>& project_poll_queued()
{
    // Shares the coordinator's process lifetime so a late detached watcher
    // never touches an atomic whose static destructor has already run.
    static std::atomic<bool>* queued = new std::atomic<bool>(false);
    return *queued;
}

const char* task_status_name(GpuPaintHierarchyCompatibilityPrewarmStatus status)
{
    switch (status) {
    case GpuPaintHierarchyCompatibilityPrewarmStatus::Idle: return "idle";
    case GpuPaintHierarchyCompatibilityPrewarmStatus::Running: return "running";
    case GpuPaintHierarchyCompatibilityPrewarmStatus::Ready: return "ready";
    case GpuPaintHierarchyCompatibilityPrewarmStatus::Failed: return "failed";
    }
    return "unknown";
}

bool same_page_baseline(const GpuPaintCanonicalPageBaseline& left,
    const GpuPaintCanonicalPageBaseline& right) noexcept
{
    return gpu_paint_same_compatibility_page_baseline(left, right);
}

bool prepared_page_matches(
    const GpuPaintPreparedPageCompatibility& prepared,
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    uint64_t source_annotation_timestamp)
{
    if (!same_page_baseline(prepared.baseline, baseline))
        return false;
    if (!prepared.store && !prepared.candidate) {
        // owner_before also recognizes an expired, nonempty weak handle: its
        // producer may have completed between capture and coordinator admission.
        const std::weak_ptr<const void> empty;
        return !prepared.preparation_lifetime &&
            (prepared.retiring_preparation.owner_before(empty) ||
             empty.owner_before(prepared.retiring_preparation) ||
             prepared.retiring_cold_history.owner_before(empty) ||
             empty.owner_before(prepared.retiring_cold_history));
    }
    if (!prepared.preparation_lifetime || !prepared.candidate)
        return false;
    if (prepared.candidate->page_native()) {
        const auto& candidate = *prepared.candidate;
        return !prepared.store && candidate.page_baseline_matches(baseline) &&
            candidate.volume_id() == key.volume_id && candidate.mesh_hash() == key.mesh_hash &&
            candidate.source_annotation_timestamp() == source_annotation_timestamp &&
            candidate.topology().facet_count == baseline.root_count;
    }
    if (!prepared.store) return false;
    const auto& store = *prepared.store;
    const auto& candidate = *prepared.candidate;
    return store.bridge_version == kGpuPaintSparseHierarchyStoreBridgeVersion &&
        store.initialized && store.facet_count == baseline.root_count &&
        store.store.revision() == baseline.revision &&
        store.store.hierarchy().default_state() == baseline.default_state &&
        (!baseline.compatibility_identity_available ||
         store.store.identity() == baseline.compatibility_identity) &&
        candidate.ready() && !candidate.requires_full_plan_rebuild() &&
        candidate.volume_id() == key.volume_id &&
        candidate.mesh_hash() == key.mesh_hash &&
        candidate.revision() == baseline.revision &&
        candidate.store_identity() == store.store.identity() &&
        candidate.source_annotation_timestamp() == source_annotation_timestamp &&
        candidate.topology().facet_count == baseline.root_count;
}

void adopt_prepared_page(ProjectCompatibilityEntry& entry,
    GpuPaintPreparedPageCompatibility& prepared) noexcept
{
    static_assert(std::is_nothrow_move_assignable_v<GpuPaintSparseHierarchyStoreOwner>);
    if (!prepared.candidate) {
        // A strong owner here would keep the retirement condition false forever.
        entry.retiring_preparation = std::move(prepared.retiring_preparation);
        entry.retiring_cold_history = std::move(prepared.retiring_cold_history);
        entry.preparation_retirement_logged = false;
        prepared.baseline = {};
        return;
    }
    // Stop an earlier producer before replacing its GUI-owned output. Detached
    // workers retain their own immutable inputs and cancellation is nonblocking.
    std::lock_guard<std::mutex> lock(entry.materialization_mutex);
    entry.materialization.request_cancel();
    entry.materialization.reset();
    entry.candidate.reset();
    if (prepared.store) {
        entry.store = std::move(*prepared.store);
        entry.projection_witness = std::move(prepared.projection_witness);
        prepared.store.reset();
    }
    entry.candidate = std::move(prepared.candidate);
    entry.preparation_lifetime = std::move(prepared.preparation_lifetime);
    entry.retiring_preparation.reset();
    entry.retiring_cold_history.reset();
    entry.preparation_retirement_logged = false;
    prepared.baseline = {};
    entry.projection_ready_us = PaintProfiling::timestamp_us();
    entry.candidate_ready_us = entry.projection_ready_us;
    entry.page_projection_logged = true;
    entry.page_materialization_started = true;
    entry.page_state = GpuPaintProjectPageState::Ready;
    entry.publication_stage = "prepared_handoff";
}

bool compatibility_budget_strictly_expands(
    const SurfacePaintCompatibilityBudget& candidate,
    const SurfacePaintCompatibilityBudget& previous) noexcept
{
    const bool never_smaller =
        candidate.max_materialized_facets >=
            previous.max_materialized_facets &&
        candidate.max_nodes >= previous.max_nodes &&
        candidate.max_leaves >= previous.max_leaves &&
        candidate.max_leaf_edges >= previous.max_leaf_edges &&
        candidate.max_stitch_pairs >= previous.max_stitch_pairs &&
        candidate.max_selector_nibbles >= previous.max_selector_nibbles &&
        candidate.max_accounted_bytes >= previous.max_accounted_bytes;
    const bool any_larger =
        candidate.max_materialized_facets >
            previous.max_materialized_facets ||
        candidate.max_nodes > previous.max_nodes ||
        candidate.max_leaves > previous.max_leaves ||
        candidate.max_leaf_edges > previous.max_leaf_edges ||
        candidate.max_stitch_pairs > previous.max_stitch_pairs ||
        candidate.max_selector_nibbles > previous.max_selector_nibbles ||
        candidate.max_accounted_bytes > previous.max_accounted_bytes;
    return never_smaller && any_larger;
}

uint64_t compatibility_budget_signature(
    const SurfacePaintCompatibilityBudget& budget) noexcept
{
    // Stable field-wise FNV-1a. Equality is always checked field by field; the
    // digest exists only to make retry suppression diagnosable in profiles.
    uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](uint64_t value) {
        for (unsigned byte = 0u; byte < sizeof(value); ++byte) {
            hash ^= value & 0xffu;
            hash *= 1099511628211ull;
            value >>= 8u;
        }
    };
    mix(budget.max_materialized_facets);
    mix(budget.max_nodes);
    mix(budget.max_leaves);
    mix(budget.max_leaf_edges);
    mix(budget.max_stitch_pairs);
    mix(budget.max_selector_nibbles);
    mix(budget.max_accounted_bytes);
    return hash;
}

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

bool compatibility_non_byte_usage_exceeds_budget(
    const SurfacePaintCompatibilityMemoryUsage& required,
    const SurfacePaintCompatibilityBudget& budget) noexcept
{
    return required.materialized_facets > budget.max_materialized_facets ||
        required.nodes > budget.max_nodes ||
        required.leaves > budget.max_leaves ||
        required.leaf_edges > budget.max_leaf_edges ||
        required.stitch_pairs > budget.max_stitch_pairs ||
        required.selector_nibbles > budget.max_selector_nibbles;
}


bool deterministic_materialization_failure(
    GpuPaintHierarchyCompatibilityStatus status,
    const GpuPaintHierarchyCompatibilityReport& report,
    const SurfacePaintCompatibilityBudget& retry_ceiling,
    bool retry_ceiling_limited_by_availability) noexcept
{
    switch (status) {
    case GpuPaintHierarchyCompatibilityStatus::BudgetExceeded:
        // The bridge also maps quota rejection and std::bad_alloc to
        // BudgetExceeded. Cache only the proof that deterministic, fully
        // accounted demand exceeds the complete promotion ceiling captured
        // for this generation. A miss against only the smaller single-pass
        // estimate remains retryable after its exact usage teaches the lane's
        // high-water mark. A byte ceiling reduced by current memory telemetry
        // is transient as well; only stable policy dimensions are memoized.
        return report.materialization_result ==
                   SurfacePaintCompatibilityResult::BudgetExceeded &&
            (compatibility_non_byte_usage_exceeds_budget(
                 report.materialization_report.required, retry_ceiling) ||
             (!retry_ceiling_limited_by_availability &&
              report.materialization_report.required.total_accounted_bytes >
                  retry_ceiling.max_accounted_bytes));
    case GpuPaintHierarchyCompatibilityStatus::InvalidInput:
    case GpuPaintHierarchyCompatibilityStatus::WrongThread:
    case GpuPaintHierarchyCompatibilityStatus::RolloutStageRejected:
    case GpuPaintHierarchyCompatibilityStatus::StoreUnpublished:
    case GpuPaintHierarchyCompatibilityStatus::RevisionMismatch:
    case GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch:
    case GpuPaintHierarchyCompatibilityStatus::MeshInvalid:
    case GpuPaintHierarchyCompatibilityStatus::MeshMismatch:
    case GpuPaintHierarchyCompatibilityStatus::SelectorRoundTripMismatch:
    case GpuPaintHierarchyCompatibilityStatus::BarrierUnavailable:
        return true;
    case GpuPaintHierarchyCompatibilityStatus::Prepared:
    case GpuPaintHierarchyCompatibilityStatus::Published:
    case GpuPaintHierarchyCompatibilityStatus::Cancelled:
    case GpuPaintHierarchyCompatibilityStatus::PendingWork:
    case GpuPaintHierarchyCompatibilityStatus::CandidateNotReady:
    case GpuPaintHierarchyCompatibilityStatus::CandidateStale:
    case GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch:
        return false;
    case GpuPaintHierarchyCompatibilityStatus::MaterializationRejected:
        // map_materialization_failure() deliberately folds the detailed core
        // result into this public status. Preserve negative caching for the
        // explicit immutable-input failures, but never memoize the default
        // InvalidInput/Success values left behind by an unclassified exception.
        switch (report.materialization_result) {
        case SurfacePaintCompatibilityResult::InvalidSnapshot:
        case SurfacePaintCompatibilityResult::FacetOutOfRange:
        case SurfacePaintCompatibilityResult::LegacyIndexOverflow:
        case SurfacePaintCompatibilityResult::NonConformingLeafPartition:
        case SurfacePaintCompatibilityResult::InvalidTopology:
        case SurfacePaintCompatibilityResult::NonConformingFacetSeam:
        case SurfacePaintCompatibilityResult::UnsupportedFacetSeamRatio:
        case SurfacePaintCompatibilityResult::PlanMismatch:
        case SurfacePaintCompatibilityResult::HierarchyHashMismatch:
            return true;
        case SurfacePaintCompatibilityResult::Success:
        case SurfacePaintCompatibilityResult::InvalidInput:
        case SurfacePaintCompatibilityResult::BudgetExceeded:
        case SurfacePaintCompatibilityResult::PendingWork:
        case SurfacePaintCompatibilityResult::UnpublishedSnapshot:
            return false;
        }
        return false;
    }
    return false;
}

bool remember_terminal_failure(
    ProjectCompatibilityCoordinator& coordinator,
    const ProjectCompatibilityEntry& entry,
    GpuPaintHierarchyCompatibilityStatus status,
    const SurfacePaintCompatibilityBudget& retry_ceiling,
    uint64_t background_total_us) noexcept
{
    if (entry.source_annotation_timestamp == 0u)
        return false;

    ProjectCompatibilityFailureMemo memo;
    memo.key = entry.key;
    memo.revision = entry.store.store.revision();
    memo.store_identity = entry.store.store.identity();
    memo.source_annotation_timestamp = entry.source_annotation_timestamp;
    memo.retry_ceiling = retry_ceiling;
    memo.status = status;
    memo.background_total_us = background_total_us;
    try {
        const CoordinatorKey map_key = coordinator_key(entry.key);
        const auto found = coordinator.failures.find(map_key);
        if (found == coordinator.failures.end()) {
            coordinator.failures.emplace(map_key, std::move(memo));
            return true;
        }
        if (found->second.key.mesh_hash != memo.key.mesh_hash ||
            !(memo.revision <
              found->second.revision)) {
            found->second = std::move(memo);
            return true;
        }
    } catch (...) {
        // Negative caching is an optimization. Project authority remains
        // fail-closed even when this tiny scalar record cannot be allocated.
    }
    return false;
}

void request_project_poll_from_any_thread() noexcept;

void abandon_entry(const std::shared_ptr<ProjectCompatibilityEntry>& entry)
    noexcept
{
    if (entry == nullptr)
        return;
    entry->abandoned.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(entry->materialization_mutex);
    entry->materialization.request_cancel();
    entry->topology_prewarm.request_cancel();
}

bool schedule_project_publication_retry(
    const std::shared_ptr<ProjectCompatibilityEntry>& entry) noexcept
{
    constexpr uint32_t kMaximumAutomaticRetries = 6u;
    if (entry == nullptr || entry->publication_retry_count == 0u ||
        entry->publication_retry_count > kMaximumAutomaticRetries)
        return false;
    bool expected = false;
    if (!entry->publication_retry_queued.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel,
            std::memory_order_acquire))
        return true;

    const uint32_t shift = std::min<uint32_t>(
        entry->publication_retry_count - 1u, 4u);
    const auto delay = std::chrono::milliseconds(50u << shift);
    try {
        std::thread([entry, delay]() {
            std::this_thread::sleep_for(delay);
            if (entry->abandoned.load(std::memory_order_acquire))
                return;
            entry->publication_retry_queued.store(
                false, std::memory_order_release);
            request_project_poll_from_any_thread();
        }).detach();
        return true;
    } catch (...) {
        entry->publication_retry_queued.store(false,
                                               std::memory_order_release);
        // Report failure so the GUI owner releases the ready candidate and
        // its quota lease instead of retaining an entry that cannot wake.
        return false;
    }
}

bool schedule_page_materialization_retry(
    const std::shared_ptr<ProjectCompatibilityEntry>& entry) noexcept
{
    if (entry == nullptr || entry->abandoned.load(std::memory_order_acquire))
        return false;
    bool expected = false;
    if (!entry->page_start_retry_queued.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel,
            std::memory_order_acquire))
        return true;
    try {
        std::thread([entry]() {
            // The lane's worker is detached as well. A short bounded delay
            // gives it a chance to release the keyed producer without
            // repeatedly scheduling owner-thread polls while it is busy.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (entry->abandoned.load(std::memory_order_acquire))
                return;
            entry->page_start_retry_queued.store(
                false, std::memory_order_release);
            request_project_poll_from_any_thread();
        }).detach();
        return true;
    } catch (...) {
        entry->page_start_retry_queued.store(false, std::memory_order_release);
        return false;
    }
}

void watch_materialization_terminal(
    const std::shared_ptr<ProjectCompatibilityEntry>& entry) noexcept
{
    // The materialization task deliberately exposes a non-blocking atomic
    // poll. A tiny watcher is used only after gizmo close; it does no model
    // work, reserves no compatibility quota, and wakes at 20 ms intervals.
    // This avoids rendering an 8M-facet scene continuously just to discover a
    // worker that usually finishes seconds later.
    for (;;) {
        GpuPaintHierarchyCompatibilityMaterializationSnapshot snapshot;
        GpuPaintHierarchyCompatibilityPrewarmStatus status;
        {
            std::lock_guard<std::mutex> lock(entry->materialization_mutex);
            if (entry->abandoned.load(std::memory_order_acquire))
                return;
            status = gpu_paint_poll_hierarchy_compatibility_materialization(
                entry->materialization, snapshot);
        }
        if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
            status == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
            request_project_poll_from_any_thread();
            return;
        }
        if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Idle)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

ModelObject* find_object(Model& model, uint64_t object_id)
{
    const auto found = std::find_if(
        model.objects.begin(), model.objects.end(),
        [object_id](const ModelObject* object) {
            return object != nullptr && object->id().id == object_id;
        });
    return found != model.objects.end() ? *found : nullptr;
}

ModelVolume* find_volume(ModelObject& object, uint64_t volume_id)
{
    const auto found = std::find_if(
        object.volumes.begin(), object.volumes.end(),
        [volume_id](const ModelVolume* volume) {
            return volume != nullptr && volume->id().id == volume_id;
        });
    return found != object.volumes.end() ? *found : nullptr;
}

bool project_publication_barrier_pending(uint64_t project_identity) noexcept
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr) return false;
    GLCanvas3D* canvas = plater->get_view3D_canvas3D();
    if (canvas == nullptr) canvas = plater->get_current_canvas3D();
    if (canvas == nullptr) return false;
    const GLGizmosManager::EType painter_types[] = {
        GLGizmosManager::EType::FdmSupports,
        GLGizmosManager::EType::Seam,
        GLGizmosManager::EType::FuzzySkin,
        GLGizmosManager::EType::MmuSegmentation,
        GLGizmosManager::EType::SimplePaint};
    for (GLGizmosManager::EType type : painter_types) {
        const auto* painter = dynamic_cast<const GLGizmoPainterBase*>(
            canvas->get_gizmos_manager().get_gizmo(type));
        if (painter != nullptr &&
            painter->gpu_paint_project_publication_barrier_pending(
                project_identity))
            return true;
    }
    return false;
}

Slic3r::FacetsAnnotation& annotation_for_handoff(
    ModelVolume& volume, GpuPaintAnnotationTarget target)
{
    switch (target) {
    case GpuPaintAnnotationTarget::FdmSupports: return volume.supported_facets;
    case GpuPaintAnnotationTarget::Seam: return volume.seam_facets;
    case GpuPaintAnnotationTarget::FuzzySkin: return volume.fuzzy_skin_facets;
    case GpuPaintAnnotationTarget::MmuSegmentation:
    default: return volume.mmu_segmentation_facets;
    }
}

bool restart_project_materialization_after_learned_budget_miss(
    const std::shared_ptr<ProjectCompatibilityEntry>& entry, Plater& plater,
    const GpuPaintHierarchyCompatibilityMaterializationSnapshot& failed_task,
    const GpuPaintHierarchyCompatibilityReport& failed_report) noexcept
{
    if (entry == nullptr || entry->materialization_retry_count != 0u ||
        failed_task.volume_id != entry->key.volume_id ||
        failed_task.mesh_hash != entry->key.mesh_hash ||
        failed_task.revision != entry->store.store.revision() ||
        failed_task.store_identity != entry->store.store.identity() ||
        failed_task.source_annotation_timestamp !=
            entry->source_annotation_timestamp ||
        failed_report.status !=
            GpuPaintHierarchyCompatibilityStatus::BudgetExceeded ||
        failed_report.materialization_result !=
            SurfacePaintCompatibilityResult::BudgetExceeded ||
        !compatibility_usage_exceeds_budget(
            failed_report.materialization_report.required,
            failed_task.budget) ||
        compatibility_usage_exceeds_budget(
            failed_report.materialization_report.required,
            failed_task.retry_ceiling))
        return false;

    Model& model = plater.model();
    if (model.id().id != entry->key.project_identity)
        return false;
    ModelObject* object = find_object(model, entry->key.object_id);
    ModelVolume* volume = object != nullptr ?
        find_volume(*object, entry->key.volume_id) : nullptr;
    if (volume == nullptr || !volume->is_model_part() ||
        volume->mesh().facets_count() != entry->store.facet_count)
        return false;
    const Slic3r::FacetsAnnotation& annotation = annotation_for_handoff(
        *volume, entry->annotation_target);
    if (annotation.timestamp() != entry->source_annotation_timestamp)
        return false;

    // Reuse only the exact project-owned current value. This O(1) lease also
    // validates the cached mesh hash without rescanning an 8M-facet mesh on the
    // GUI thread.
    GpuPaintSparseHierarchyStoreOwner leased_store;
    GpuPaintAuthorityProjectReport lease_report;
    const SurfacePaintRevision revision = entry->store.store.revision();
    const GpuPaintAuthorityProjectStatus lease_status =
        gpu_paint_authority_project_registry(entry->annotation_target)
            .restore_canonical_store_for_pending_publication(
                entry->key, entry->store.facet_count,
                revision.mesh_revision, revision.domain_revision,
                leased_store, lease_report);
    if (lease_status != GpuPaintAuthorityProjectStatus::Ready ||
        leased_store.store.revision() != revision ||
        leased_store.store.identity() != entry->store.store.identity())
        return false;

    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage =
        GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.volume_id = entry->key.volume_id;
    request.revision = entry->store.store.revision();
    request.store_identity = entry->store.store.identity();
    request.mesh_hash = entry->key.mesh_hash;
    request.source_annotation_timestamp = entry->source_annotation_timestamp;
    request.structural_store_published = true;
    request.has_pending_work = false;
    request.require_live_selector_repair = false;
    request.budget = failed_task.budget;
    if (entry->store.store.hierarchy().default_state() ==
        SurfacePaintState::Inherited) {
        if (volume->gpu_paint_legacy_baseline(entry->annotation_target).mesh_hash !=
                entry->key.mesh_hash ||
            volume->gpu_paint_legacy_baseline(entry->annotation_target).data == nullptr)
            return false;
        request.inherited_legacy_baseline =
            volume->gpu_paint_legacy_baseline(entry->annotation_target).data;
    }

    GpuPaintHierarchyCompatibilityMaterializationSnapshot retry_snapshot;
    GpuPaintHierarchyCompatibilityPrewarmStatus retry_status;
    {
        std::lock_guard<std::mutex> lock(entry->materialization_mutex);
        if (entry->abandoned.load(std::memory_order_acquire) ||
            !gpu_paint_start_hierarchy_compatibility_materialization(
                entry->materialization, entry->compatibility,
                entry->store.store, std::nullopt, request))
            return false;

        retry_status = gpu_paint_poll_hierarchy_compatibility_materialization(
            entry->materialization, retry_snapshot);
        if (retry_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Idle ||
            !compatibility_budget_strictly_expands(
                retry_snapshot.budget, failed_task.budget) ||
            retry_snapshot.volume_id != entry->key.volume_id ||
            retry_snapshot.mesh_hash != entry->key.mesh_hash ||
            retry_snapshot.revision != entry->store.store.revision() ||
            retry_snapshot.store_identity != entry->store.store.identity() ||
            retry_snapshot.source_annotation_timestamp !=
                entry->source_annotation_timestamp) {
            entry->materialization.request_cancel();
            return false;
        }
    }

    entry->materialization_budget = retry_snapshot.budget;
    entry->materialization_retry_ceiling = retry_snapshot.retry_ceiling;
    entry->materialization_retry_ceiling_limited_by_availability =
        retry_snapshot.budget_limited_by_availability;
    ++entry->materialization_retry_count;
    try {
        std::thread(watch_materialization_terminal, entry).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lock(entry->materialization_mutex);
        entry->materialization.request_cancel();
        return false;
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_project_coordinator"
            << " result=learned_retry_started"
            << " project_id=" << entry->key.project_identity
            << " object_id=" << entry->key.object_id
            << " volume_id=" << entry->key.volume_id
            << " commit_revision="
            << entry->store.store.revision().commit_revision
            << " source_annotation_timestamp="
            << entry->source_annotation_timestamp
            << " previous_budget_signature="
            << compatibility_budget_signature(failed_task.budget)
            << " retry_budget_signature="
            << compatibility_budget_signature(retry_snapshot.budget)
            << " retry_ceiling_signature="
            << compatibility_budget_signature(retry_snapshot.retry_ceiling)
            << " budget_limited_by_availability="
            << PaintProfiling::bool_flag(
                   retry_snapshot.budget_limited_by_availability)
            << " retry_attempt=" << entry->materialization_retry_count
            << " gui_materialization=0 authority_retained=1 model_mutated=0";
    });
    return true;
}

void refresh_after_annotation_publication(
    Plater& plater, Model& model, ModelObject& object) noexcept
{
    try {
        const auto object_it = std::find(
            model.objects.begin(), model.objects.end(), &object);
        if (object_it != model.objects.end()) {
            const size_t object_index = static_cast<size_t>(
                std::distance(model.objects.begin(), object_it));
            if (wxGetApp().obj_list() != nullptr)
                wxGetApp().obj_list()->update_info_items(object_index);
            plater.get_partplate_list().notify_instance_update(
                object_index, 0);
        }

        auto refresh_canvas = [](GLCanvas3D* canvas) {
            if (canvas == nullptr || !canvas->is_initialized())
                return;
            canvas->update_volumes_colors_by_extruder();
            canvas->set_as_dirty();
            canvas->request_extra_frame();
        };
        GLCanvas3D* view_canvas = plater.get_view3D_canvas3D();
        refresh_canvas(view_canvas);
        refresh_canvas(plater.get_assmeble_canvas3D());
        if (view_canvas != nullptr)
            view_canvas->post_event(
                SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    } catch (...) {
        // Registry and annotation publication are already complete and
        // failure-atomic. A non-essential GUI cache notification must never
        // unwind through wx's CallAfter dispatcher; the next natural frame
        // will still consume the now-complete legacy annotation.
    }
}

enum class PublishEntryResult : uint8_t {
    Published = 0,
    AlreadyPublished,
    Stale,
    RetryableFailure,
    TerminalFailure
};

bool compatibility_publication_failure_is_retryable(
    const GpuPaintHierarchyCompatibilityReport& report) noexcept
{
    return report.status ==
               GpuPaintHierarchyCompatibilityStatus::BudgetExceeded ||
        report.status ==
               GpuPaintHierarchyCompatibilityStatus::PendingWork ||
        (report.status ==
             GpuPaintHierarchyCompatibilityStatus::CandidateStale &&
         report.stale_reason ==
             GpuPaintHierarchyCompatibilityStaleReason::UnexpectedException);
}

PublishEntryResult publish_entry_on_gui_thread(
    ProjectCompatibilityEntry& entry, Plater& plater,
    GpuPaintHierarchyCompatibilityReport& compatibility_report,
    GpuPaintAuthorityProjectReport& registry_report,
    bool& annotation_changed)
{
    annotation_changed = false;
    entry.publication_stage = "project_identity";
    Model& model = plater.model();
    if (model.id().id != entry.key.project_identity)
        return PublishEntryResult::Stale;
    if (entry.page_owner) {
        entry.publication_stage = "snapshot_epoch";
        if (plater.get_active_snapshot_time() != entry.source_snapshot_time)
            return PublishEntryResult::Stale;
    }
    const bool page_final = entry.page_owner && entry.candidate && entry.candidate->page_native();
    const uint32_t facet_count = page_final ? entry.page_baseline.root_count : entry.store.facet_count;
    entry.publication_stage = "live_volume_or_candidate";
    ModelObject* object = find_object(model, entry.key.object_id);
    ModelVolume* volume = object != nullptr ?
        find_volume(*object, entry.key.volume_id) : nullptr;
    if (object == nullptr || volume == nullptr || !volume->is_model_part() ||
        volume->mesh().facets_count() != facet_count ||
        entry.candidate == nullptr || !entry.candidate->ready())
        return PublishEntryResult::Stale;
    if (entry.page_owner != nullptr) {
        entry.publication_stage = "page_mesh_identity";
        if (volume->mesh_ptr() != entry.page_mesh) return PublishEntryResult::Stale;
        entry.publication_stage = "page_value_superseded";
        if (!entry.page_owner->page_authority_active() || entry.page_owner->page_authority_circuit_broken() ||
            !same_page_baseline(entry.page_owner->current_page_baseline(), entry.page_baseline))
            return PublishEntryResult::Stale;
    }
    entry.publication_stage = "annotation_timestamp";
    Slic3r::FacetsAnnotation& annotation = annotation_for_handoff(
        *volume, entry.annotation_target);
    if (annotation.timestamp() != entry.source_annotation_timestamp)
        return PublishEntryResult::Stale;

    const SurfacePaintRevision revision = page_final ? entry.page_baseline.revision : entry.store.store.revision();
    const SurfacePaintSparseStructuralIdentity identity = page_final ?
        entry.candidate->store_identity() : entry.store.store.identity();
    if (page_final && !entry.candidate->page_baseline_matches(entry.page_baseline))
        return PublishEntryResult::Stale;
    entry.publication_stage = "candidate_identity";
    if (entry.candidate->volume_id() != entry.key.volume_id ||
        entry.candidate->mesh_hash() != entry.key.mesh_hash ||
        entry.candidate->revision() != revision ||
        entry.candidate->store_identity() != identity ||
        entry.candidate->source_annotation_timestamp() == 0u ||
        entry.candidate->source_annotation_timestamp() !=
            entry.source_annotation_timestamp ||
        entry.candidate->source_annotation_timestamp() !=
            annotation.timestamp())
        return PublishEntryResult::Stale;

    GpuPaintAuthorityProjectRegistry& registry =
        gpu_paint_authority_project_registry(entry.annotation_target);
    entry.publication_stage = "registry_project";
    if (registry.project_identity() != entry.key.project_identity)
        return PublishEntryResult::Stale;

    // Freeze the application observation at this synchronous call seam. The
    // shared CPU transaction never yields or re-enters the GUI.
    const size_t observed_snapshot_time = entry.page_owner ?
        plater.get_active_snapshot_time() : 0u;
    const GpuPaintCompatibilityPublicationSource source = [&]() ->
        GpuPaintCompatibilityPublicationSource {
        if (page_final)
            return GpuPaintCompatibilityProjectPageFinalSource {
                entry.page_owner, entry.page_baseline,
                entry.source_snapshot_time, observed_snapshot_time};
        GpuPaintCompatibilityProjectStoreSource store_source {entry.store, std::nullopt};
        if (entry.page_owner)
            store_source.page.emplace(GpuPaintCompatibilityProjectPageProjection {
                {entry.page_owner, entry.page_baseline, entry.projection_witness},
                entry.source_snapshot_time, observed_snapshot_time});
        return store_source;
    }();
    // Keep the attempt through the original function scope: after a successful
    // swap it owns the old Registry and the project receipt leases while the
    // dormant Painter, Scene and GUI notifications below finish.
    const auto publication_attempt = gpu_paint_publish_compatibility(
        {registry, entry.compatibility, entry.key, volume->mesh(), annotation},
        source, *entry.candidate);
    using Stage = GpuPaintCompatibilityPublicationStage;
    using Status = GpuPaintCompatibilityPublicationStatus;
    entry.publication_stage = publication_attempt.stage == Stage::Complete ?
        "annotation_publication" :
        gpu_paint_compatibility_publication_stage_name(publication_attempt.stage);
    compatibility_report = publication_attempt.compatibility_report;
    registry_report = publication_attempt.registry_report;
    if (publication_attempt.status == Status::AlreadyPublished)
        return PublishEntryResult::AlreadyPublished;
    if (publication_attempt.status != Status::Published) {
        switch (publication_attempt.stage) {
        case Stage::RegistryCopy:
            return PublishEntryResult::RetryableFailure;
        case Stage::PageProjectionClaim:
            if (!publication_attempt.claim_attempted)
                return PublishEntryResult::Stale;
            // Owner-epoch movement during a bounded branch proof remains
            // transient, just like metadata pressure.
            return registry_report.core_status == SurfacePaintAuthorityObligationStatus::AllocationFailure ||
                   registry_report.core_status == SurfacePaintAuthorityObligationStatus::PendingWork ?
                PublishEntryResult::RetryableFailure : PublishEntryResult::TerminalFailure;
        case Stage::RegistryPublication:
            return registry_report.core_status ==
                       SurfacePaintAuthorityObligationStatus::AllocationFailure ?
                PublishEntryResult::RetryableFailure : PublishEntryResult::TerminalFailure;
        case Stage::AnnotationPublication:
            break; // Preserve the project's complete Bridge failure policy below.
        default:
            // Lease/missing/mismatch/receipt rejections never reached a live
            // publication, including a failed Page source observation.
            return PublishEntryResult::Stale;
        }
        if (compatibility_publication_failure_is_retryable(compatibility_report))
            return PublishEntryResult::RetryableFailure;
        if (compatibility_report.status ==
                GpuPaintHierarchyCompatibilityStatus::CandidateStale ||
            compatibility_report.status ==
                GpuPaintHierarchyCompatibilityStatus::CandidateNotReady ||
            compatibility_report.status ==
                GpuPaintHierarchyCompatibilityStatus::AnnotationMismatch)
            return PublishEntryResult::Stale;
        // A public rejection may also be the bridge's catch-all adapter
        // result. Only discard it when its detailed report proves an immutable
        // terminal condition; otherwise keep the ready candidate and retry.
        return deterministic_materialization_failure(
                   compatibility_report.status, compatibility_report,
                   entry.materialization_retry_ceiling,
                   entry.materialization_retry_ceiling_limited_by_availability) ?
            PublishEntryResult::TerminalFailure : PublishEntryResult::RetryableFailure;
    }

    annotation_changed = compatibility_report.annotation_changed;
    // The dormant painter retained the old local compatibility owner when it
    // handed this task off. Refresh it before Model notifications/save can
    // incorrectly start another producer against the preceding annotation.
    if (GLCanvas3D* canvas = plater.get_current_canvas3D()) {
        GLGizmosManager& gizmos = canvas->get_gizmos_manager();
        const GLGizmosManager::EType painter_types[] = {
            GLGizmosManager::EType::FdmSupports,
            GLGizmosManager::EType::Seam,
            GLGizmosManager::EType::FuzzySkin,
            GLGizmosManager::EType::MmuSegmentation};
        for (GLGizmosManager::EType type : painter_types) {
            auto* painter = dynamic_cast<GLGizmoPainterBase*>(
                gizmos.get_gizmo(type));
            if (painter != nullptr &&
                painter->gpu_paint_annotation_target() == entry.annotation_target)
                painter->adopt_gpu_paint_project_compatibility(
                    *volume, entry.key.mesh_hash, entry.compatibility);
        }
    }
    if (entry.page_owner != nullptr &&
        entry.annotation_target == GpuPaintAnnotationTarget::MmuSegmentation) {
        if (GLCanvas3D* scene_canvas = plater.get_current_canvas3D()) {
            const auto page_value = entry.page_owner->current_page_baseline();
            if (same_page_baseline(page_value, entry.page_baseline)) {
                gpu_paint_record_compact_scene_publication(
                    *scene_canvas, model, *object, *volume, entry.key.mesh_hash,
                    page_value, identity,
                    entry.candidate->annotation_token());
            }
        }
    }
    refresh_after_annotation_publication(plater, model, *object);
    entry.publication_stage = "complete";
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_project_coordinator result=model_published"
            << " project_id=" << entry.key.project_identity << " volume_id=" << entry.key.volume_id
            << " target=" << unsigned(entry.annotation_target) << " commit_revision=" << revision.commit_revision
            << " annotation_timestamp=" << annotation.timestamp()
            << " source_snapshot_time=" << entry.source_snapshot_time
            << " current_snapshot_time=" << plater.get_active_snapshot_time()
            << " handoff_total_us=" << (entry.accepted_us ? PaintProfiling::timestamp_us() - entry.accepted_us : 0u)
            << " projection_to_publication_us=" << (entry.projection_ready_us ? PaintProfiling::timestamp_us() - entry.projection_ready_us : 0u)
            << " candidate_wait_us=" << (entry.candidate_ready_us ? PaintProfiling::timestamp_us() - entry.candidate_ready_us : 0u)
            << " legacy_annotation_published=1 page_authority_unchanged=1";
    });
    return PublishEntryResult::Published;
}

void poll_project_compatibility_on_gui_thread(
    const ProjectCompatibilityEntry* prepare_only_target = nullptr)
{
    // A handoff may start its immutable private producer before the first
    // expensive Scene frame. This invocation cannot publish, retire another
    // entry, or dispatch a deferred project action, even if a tiny task is Ready.
    const bool prepare_only = prepare_only_target != nullptr;
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return;
    if (wxTheApp == nullptr)
        return;
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return;

    bool active_painter = false;
    if (GLCanvas3D* canvas = plater->get_current_canvas3D()) {
        auto* gizmo = canvas->get_gizmos_manager().get_current();
        active_painter = dynamic_cast<GLGizmoPainterBase*>(gizmo) != nullptr && gizmo->get_state() == GLGizmoBase::On;
    }
    bool scene_handoff_pending = false;
    if (auto* canvas = plater->get_view3D_canvas3D()) {
        auto* painter = dynamic_cast<GLGizmoPainterBase*>(
            canvas->get_gizmos_manager().get_gizmo(GLGizmosManager::EType::MmuSegmentation));
        scene_handoff_pending = painter && painter->gpu_paint_scene_handoff_pending();
    }
    // Retire failed workers, not their unfulfilled Page obligation.
    const auto retire_failed = [&](auto failed) {
        // Failure notification and action cancellation belong to the ordinary
        // queued poll. Do not reenter the accepting handoff through callbacks.
        if (prepare_only) {
            request_project_poll_from_any_thread();
            return std::next(failed);
        }
        const auto& value = failed->second;
        if (value && value->page_owner) {
            const uint64_t source_revision = value->page_baseline.revision.commit_revision;
            value->page_state = same_page_baseline(value->page_baseline, value->page_owner->current_page_baseline()) ?
                GpuPaintProjectPageState::Failed : GpuPaintProjectPageState::Superseded;
            {
                std::lock_guard<std::mutex> lock(value->materialization_mutex);
                value->materialization.request_cancel();
                value->materialization.reset();
                value->topology_prewarm.request_cancel();
                value->topology_prewarm.reset();
                value->candidate.reset();
            }
            cancel_project_page_actions(coordinator, value->key.project_identity);
            value->page_topology.reset();
            value->store = GpuPaintSparseHierarchyStoreOwner {};
            value->preparation_lifetime.reset();
            value->retiring_preparation.reset();
            value->compatibility = GpuPaintHierarchyCompatibilityOwner {};
            // Retain the immutable source tuple even when superseded. A new
            // active Page producer may satisfy this obligation, but neither an
            // empty baseline nor a newer scalar revision proves fulfilment.
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_project_coordinator result=terminal_retained"
                    << " volume_id=" << value->key.volume_id << " stage=" << value->publication_stage
                    << " source_commit_revision=" << source_revision
                    << " state=" << unsigned(value->page_state)
                    << " authority_retained=1 consumer_blocked=1 auto_retry=0";
            });
            return std::next(failed);
        }
        abandon_entry(value);
        return coordinator.entries.erase(failed);
    };

    const uint64_t current_project = plater->model().id().id;
    for (auto it = coordinator.entries.begin();
         it != coordinator.entries.end();) {
        const std::shared_ptr<ProjectCompatibilityEntry> entry = it->second;
        // The filter precedes every abandon/retirement side effect. A private
        // advance for one accepted volume must not touch any other obligation.
        if (prepare_only && entry.get() != prepare_only_target) { ++it; continue; }
        if (entry == nullptr ||
            entry->key.project_identity != current_project) {
            if (prepare_only) return;
            abandon_entry(entry);
            it = coordinator.entries.erase(it);
            continue;
        }

        if (prepare_only) {
            // Early work is limited to the existing packed Page producer, with
            // the same immutable application tuple and retirement barriers.
            // An Inherited/legacy fallback waits for its original normal poll.
            const GpuPaintPageCompatibilityApplicationScope scope {
                entry->key, entry->page_owner, entry->page_baseline, entry->page_mesh,
                entry->source_annotation_timestamp, entry->source_snapshot_time};
            if (!entry->page_owner || entry->legacy_page_projection_fallback ||
                !entry->page_baseline.receipt ||
                entry->page_baseline.default_state == SurfacePaintState::Inherited ||
                !gpu_paint_page_compatibility_scope_is_current(scope, plater->model(),
                    plater->get_active_snapshot_time())) return;
        }
        if (entry->page_owner != nullptr) {
            ModelObject* live_object = find_object(plater->model(), entry->key.object_id);
            ModelVolume* live_volume = live_object ? find_volume(*live_object, entry->key.volume_id) : nullptr;
            if (!live_volume || !live_volume->is_model_part() || live_volume->mesh_ptr() != entry->page_mesh) {
                if (prepare_only) return;
                cancel_project_page_actions(coordinator, current_project);
                abandon_entry(entry);
                it = coordinator.entries.erase(it);
                continue;
            }
            if (entry->page_state == GpuPaintProjectPageState::Failed || entry->page_state == GpuPaintProjectPageState::Superseded) {
                ++it;
                continue;
            }
            entry->publication_stage = "page_value";
            const auto live_page = entry->page_owner->current_page_baseline();
            if (!same_page_baseline(live_page, entry->page_baseline) ||
                entry->source_annotation_timestamp == 0u) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_project_coordinator"
                        << " result=stale_discarded project_id="
                        << entry->key.project_identity << " volume_id="
                        << entry->key.volume_id << " authority_retained=1";
                });
                it = retire_failed(it);
                continue;
            }
            if (!entry->retiring_preparation.expired() || !entry->retiring_cold_history.expired()) {
                entry->publication_stage = "preparation_retirement";
                if (!entry->preparation_retirement_logged) {
                    entry->preparation_retirement_logged = true;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_project_coordinator"
                            << " result=preparation_retirement_pending"
                            << " project_id=" << entry->key.project_identity
                            << " volume_id=" << entry->key.volume_id
                            << " projection_started=0 compatibility_started=0"
                            << " cold_history_retiring=" << !entry->retiring_cold_history.expired()
                            << " weak_retirement_barrier=1 authority_retained=1";
                    });
                }
                if (!schedule_page_materialization_retry(entry)) {
                    it = retire_failed(it);
                    continue;
                }
                ++it;
                continue;
            }
            entry->retiring_preparation.reset();
            entry->retiring_cold_history.reset();
            const bool page_final = !entry->legacy_page_projection_fallback &&
                gpu_paint_page_final_eligible(entry->page_baseline);
            if (!page_final && !entry->store.initialized) {
                entry->publication_stage = "cpu_projection";
                GpuPaintCanonicalStoreShadowReport projection_report;
                const auto projected = entry->page_owner->require_cpu_store_projection(
                    0u, projection_report);
                if (projected == nullptr) {
                    const auto projection_status =
                        projection_report.projection_status;
                    const bool projection_terminal =
                        projection_status ==
                            GpuPaintCanonicalStoreProjectionStatus::Empty ||
                        projection_status ==
                            GpuPaintCanonicalStoreProjectionStatus::Cancelled ||
                        projection_status ==
                            GpuPaintCanonicalStoreProjectionStatus::Rejected ||
                        projection_status ==
                            GpuPaintCanonicalStoreProjectionStatus::Stale;
                    if (projection_terminal) {
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_project_coordinator"
                                << " result=projection_failed"
                                << " project_id="
                                << entry->key.project_identity
                                << " volume_id=" << entry->key.volume_id
                                << " projection_status="
                                << static_cast<uint32_t>(projection_status)
                                << " authority_retained=1 model_mutated=0";
                        });
                        it = retire_failed(it);
                        continue;
                    }
                    if (!entry->page_projection_logged) {
                        entry->page_projection_logged = true;
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_project_coordinator"
                                << " result=projection_pending project_id="
                                << entry->key.project_identity << " volume_id="
                                << entry->key.volume_id << " commit_revision="
                                << entry->page_baseline.revision.commit_revision
                                << " gui_materialization=0 authority_retained=1";
                        });
                    }
                    if (!schedule_page_materialization_retry(entry)) {
                        it = retire_failed(it);
                        continue;
                    }
                    ++it;
                    continue;
                }
                if (projected->revision() != entry->page_baseline.revision ||
                    (entry->page_baseline.compatibility_identity_available &&
                     projected->identity() != entry->page_baseline.compatibility_identity) ||
                    projected->hierarchy().default_state() != entry->page_baseline.default_state) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_project_coordinator"
                            << " result=projection_rejected reason=identity_mismatch"
                            << " project_id=" << entry->key.project_identity
                            << " volume_id=" << entry->key.volume_id
                            << " authority_retained=1";
                    });
                    it = retire_failed(it);
                    continue;
                }
                entry->projection_ready_us = PaintProfiling::timestamp_us();
                entry->store.store.assign_shared(projected);
                entry->store.bridge_version =
                    kGpuPaintSparseHierarchyStoreBridgeVersion;
                entry->store.initialized = true;
                entry->store.reseed_count = 1u;
                entry->store.facet_count = entry->page_baseline.root_count;
                entry->store.last_stroke_id = projected->revision().stroke_id;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_project_coordinator"
                        << " result=projection_ready project_id="
                        << entry->key.project_identity << " volume_id="
                        << entry->key.volume_id << " commit_revision="
                        << projected->revision().commit_revision
                        << " canonical_store_reused=1 gui_materialization=0";
                });
            }
            if (!entry->page_materialization_started &&
                entry->candidate == nullptr) {
                entry->publication_stage = "topology_prewarm";
                if (entry->topology_prewarm.valid()) {
                    GpuPaintHierarchyCompatibilityPrewarmSnapshot prewarm;
                    const auto status =
                        gpu_paint_poll_hierarchy_compatibility_prewarm(
                            entry->topology_prewarm, prewarm);
                    if (status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                        ++it;
                        continue;
                    }
                    if (status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) {
                        if (gpu_paint_install_hierarchy_compatibility_prewarm(
                                entry->compatibility, prewarm) !=
                            GpuPaintHierarchyCompatibilityStatus::Prepared) {
                            it = retire_failed(it);
                            continue;
                        }
                    } else if (status ==
                               GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
                        it = retire_failed(it);
                        continue;
                    }
                    entry->topology_prewarm.reset();
                }
                if (!gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
                        entry->compatibility, entry->key.mesh_hash)) {
                    if (entry->page_topology == nullptr ||
                        !gpu_paint_start_hierarchy_compatibility_prewarm(
                            entry->topology_prewarm, entry->key.volume_id,
                            entry->page_topology, entry->page_baseline.root_count,
                            entry->key.mesh_hash,
                            entry->page_baseline.revision.mesh_revision)) {
                        it = retire_failed(it);
                        continue;
                    }
                    entry->topology_prewarm.set_completion_callback([] { request_project_poll_from_any_thread(); });
                    ++it;
                    continue;
                }
                entry->publication_stage = "materialization_start";
                GpuPaintHierarchyCompatibilityPrepareRequest request;
                request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
                request.volume_id = entry->key.volume_id;
                request.revision = entry->page_baseline.revision;
                request.store_identity = page_final ? SurfacePaintSparseStructuralIdentity{} : entry->store.store.identity();
                request.mesh_hash = entry->key.mesh_hash;
                request.source_annotation_timestamp = entry->source_annotation_timestamp;
                request.structural_store_published = true;
                request.has_pending_work = false;
                request.require_live_selector_repair = false;
                request.prefer_streamed_plan = true;
                request.budget = gpu_paint_hierarchy_compatibility_consumer_budget();
                if (!page_final && entry->store.store.hierarchy().default_state() ==
                    SurfacePaintState::Inherited && entry->page_mesh != nullptr) {
                    Model& page_model = plater->model();
                    ModelObject* page_object = find_object(
                        page_model, entry->key.object_id);
                    ModelVolume* page_volume = page_object != nullptr ?
                        find_volume(*page_object, entry->key.volume_id) : nullptr;
                    if (page_volume == nullptr ||
                        page_volume->gpu_paint_legacy_baseline(
                            entry->annotation_target).mesh_hash != entry->key.mesh_hash ||
                        page_volume->gpu_paint_legacy_baseline(
                            entry->annotation_target).data == nullptr) {
                        it = retire_failed(it);
                        continue;
                    }
                    request.inherited_legacy_baseline =
                        page_volume->gpu_paint_legacy_baseline(
                            entry->annotation_target).data;
                }
                const bool started_page = page_final ?
                    gpu_paint_start_page_final_compatibility_materialization(
                        entry->materialization, entry->compatibility, entry->page_baseline, request) :
                    gpu_paint_start_hierarchy_compatibility_materialization(
                        entry->materialization, entry->compatibility, entry->store.store, std::nullopt, request);
                if (!started_page) {
                    if (!schedule_page_materialization_retry(entry)) {
                        it = retire_failed(it);
                        continue;
                    }
                    ++it;
                    continue;
                }
                entry->page_materialization_started = true;
                GpuPaintHierarchyCompatibilityMaterializationSnapshot started;
                const auto started_status =
                    gpu_paint_poll_hierarchy_compatibility_materialization(
                        entry->materialization, started);
                if (started_status !=
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Idle) {
                    entry->materialization_budget = started.budget;
                    entry->materialization_retry_ceiling = started.retry_ceiling;
                    entry->materialization_retry_ceiling_limited_by_availability =
                        started.budget_limited_by_availability;
                }
                if (prepare_only) {
                    // Reuse the task's existing atomic completion callback.
                    // It only queues the ordinary GUI poll; no worker accesses
                    // Model/entry publication state or needs another watcher.
                    entry->materialization.set_completion_callback(
                        [] { request_project_poll_from_any_thread(); });
                } else {
                    try {
                        std::thread(watch_materialization_terminal, entry).detach();
                    } catch (...) {
                        it = retire_failed(it);
                        continue;
                    }
                }
                ++it;
                continue;
            }
        }

        // An accepting handoff only advances prewarm/start. Leave terminal
        // worker status, its exact failure report and any existing candidate
        // untouched for the original queued GUI poll to consume and publish.
        if (prepare_only) { ++it; continue; }
        entry->publication_stage = "materialization_result";
        GpuPaintHierarchyCompatibilityReport worker_report;
        uint64_t background_total_us = 0u;
        bool materialization_valid = false;
        {
            std::lock_guard<std::mutex> lock(entry->materialization_mutex);
            materialization_valid = entry->materialization.valid();
        }
        if (entry->candidate == nullptr && materialization_valid) {
            GpuPaintHierarchyCompatibilityMaterializationSnapshot
                task_snapshot;
            GpuPaintHierarchyCompatibilityPrewarmStatus observed_status;
            {
                std::lock_guard<std::mutex> lock(
                    entry->materialization_mutex);
                observed_status =
                    gpu_paint_poll_hierarchy_compatibility_materialization(
                        entry->materialization, task_snapshot);
            }
            if (observed_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                ++it;
                continue;
            }
            std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
            GpuPaintHierarchyCompatibilityPrewarmStatus status;
            {
                std::lock_guard<std::mutex> lock(
                    entry->materialization_mutex);
                status = gpu_paint_take_hierarchy_compatibility_materialization(
                    entry->materialization, candidate, worker_report,
                    background_total_us);
            }
            if (status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                ++it;
                continue;
            }
            if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
                candidate == nullptr || !candidate->ready()) {
                const auto page_failure = static_cast<GpuPaintPageMaterializationFailure>(worker_report.page_materialization_failure);
                if (entry->page_owner && worker_report.page_final_producer &&
                    !entry->legacy_page_projection_fallback &&
                    gpu_paint_page_final_projection_fallback(page_failure)) {
                    entry->materialization.reset();
                    entry->page_materialization_started = false;
                    entry->legacy_page_projection_fallback = true;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_final_materialization result=consumer_fallback"
                            << " volume_id=" << entry->key.volume_id
                            << " page_failure=" << worker_report.page_materialization_failure
                            << " gui_materialization=0 completed_artifacts_retained=1";
                    });
                    request_project_poll_from_any_thread();
                    ++it;
                    continue;
                }
                if (status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Failed &&
                    entry->store.initialized && restart_project_materialization_after_learned_budget_miss(
                        entry, *plater, task_snapshot, worker_report)) {
                    ++it;
                    continue;
                }
                const bool deterministic_failure =
                    status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Failed &&
                    deterministic_materialization_failure(
                        worker_report.status, worker_report,
                        task_snapshot.retry_ceiling,
                        task_snapshot.budget_limited_by_availability);
                bool failure_memoized = false;
                if (deterministic_failure)
                    failure_memoized = remember_terminal_failure(
                        coordinator, *entry, worker_report.status,
                        task_snapshot.retry_ceiling, background_total_us);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_project_coordinator"
                        << " result=worker_failed"
                        << " project_id=" << entry->key.project_identity
                        << " object_id=" << entry->key.object_id
                        << " volume_id=" << entry->key.volume_id
                        << " commit_revision="
                        << (entry->page_owner ? entry->page_baseline.revision : entry->store.store.revision()).commit_revision
                        << " source_annotation_timestamp="
                        << task_snapshot.source_annotation_timestamp
                        << " prepare_status="
                        << gpu_paint_hierarchy_compatibility_status_name(
                               worker_report.status)
                        << " background_total_us=" << background_total_us
                        << " deterministic_failure="
                        << PaintProfiling::bool_flag(deterministic_failure)
                        << " terminal_failure_memoized="
                        << PaintProfiling::bool_flag(failure_memoized)
                        << " budget_signature="
                        << compatibility_budget_signature(task_snapshot.budget)
                        << " retry_ceiling_signature="
                        << compatibility_budget_signature(
                               task_snapshot.retry_ceiling)
                        << " declared_budget_exceeded="
                        << PaintProfiling::bool_flag(
                               compatibility_usage_exceeds_budget(
                                   worker_report.materialization_report
                                       .required,
                                   task_snapshot.budget))
                        << " retry_ceiling_exceeded="
                        << PaintProfiling::bool_flag(
                               compatibility_usage_exceeds_budget(
                                   worker_report.materialization_report
                                       .required,
                                   task_snapshot.retry_ceiling))
                        << " budget_limited_by_availability="
                        << PaintProfiling::bool_flag(
                               task_snapshot
                                   .budget_limited_by_availability)
                        << " authority_retained=1 model_mutated=0";
                });
                it = retire_failed(it);
                continue;
            }
            entry->candidate = std::move(candidate);
            entry->candidate_ready_us = PaintProfiling::timestamp_us();
        }

        if (entry->page_owner) entry->page_state = GpuPaintProjectPageState::Ready;
        if (prepare_only || active_painter || scene_handoff_pending) {
            if (!entry->active_painter_logged) PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_project_coordinator"
                    << " result=deferred reason=" << (prepare_only ? "prepare_only_handoff" :
                        (active_painter ? "active_paint_gizmo" : "scene_full_frame"))
                    << " volume_id=" << entry->key.volume_id
                    << " candidate_ready=1 preparation_allowed=1 model_mutated=0";
            });
            entry->active_painter_logged = true;
            ++it;
            continue;
        }
        GpuPaintHierarchyCompatibilityReport compatibility_report;
        GpuPaintAuthorityProjectReport registry_report;
        bool annotation_changed = false;
        const PublishEntryResult result = publish_entry_on_gui_thread(
            *entry, *plater, compatibility_report, registry_report,
            annotation_changed);
        const bool deterministic_publication_failure =
            result == PublishEntryResult::TerminalFailure &&
            deterministic_materialization_failure(
                compatibility_report.status, compatibility_report,
                entry->materialization_retry_ceiling,
                entry->
                    materialization_retry_ceiling_limited_by_availability);
        const bool publication_failure_memoized =
            deterministic_publication_failure && remember_terminal_failure(
                coordinator, *entry, compatibility_report.status,
                entry->materialization_retry_ceiling, 0u);
        if (result == PublishEntryResult::RetryableFailure &&
            entry->publication_retry_count !=
                std::numeric_limits<uint32_t>::max())
            ++entry->publication_retry_count;
        const bool publication_retry_scheduled =
            result == PublishEntryResult::RetryableFailure &&
            schedule_project_publication_retry(entry);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_compatibility_project_coordinator"
                << " result="
                << (result == PublishEntryResult::Published ? "published" :
                    result == PublishEntryResult::AlreadyPublished ?
                        "already_published" :
                    result == PublishEntryResult::Stale ?
                        "stale_discarded" :
                    result == PublishEntryResult::RetryableFailure ?
                        (publication_retry_scheduled ?
                             "publish_retry_deferred" :
                             "retry_exhausted") :
                        "publish_terminal_failure")
                << " project_id=" << entry->key.project_identity
                << " object_id=" << entry->key.object_id
                << " volume_id=" << entry->key.volume_id
                << " commit_revision="
                << (entry->page_owner ? entry->page_baseline.revision : entry->store.store.revision()).commit_revision
                << " page_final_producer=" << (entry->candidate && entry->candidate->page_native())
                << " full_store_retained=" << entry->store.initialized
                << " compatibility_status="
                << gpu_paint_hierarchy_compatibility_status_name(
                       compatibility_report.status)
                << " stale_reason="
                << gpu_paint_hierarchy_compatibility_stale_reason_name(compatibility_report.stale_reason)
                << " live_prepared_annotation_exact_match="
                << PaintProfiling::bool_flag(compatibility_report.live_prepared_annotation_exact_match)
                << " publication_baseline_rebased="
                << PaintProfiling::bool_flag(compatibility_report.publication_baseline_rebased)
                << " live_annotation_timestamp=" << compatibility_report.live_annotation_timestamp
                << " publication_stage=" << entry->publication_stage
                << " source_snapshot_time=" << entry->source_snapshot_time
                << " current_snapshot_time=" << plater->get_active_snapshot_time()
                << " page_obligation=" << PaintProfiling::bool_flag(entry->page_owner != nullptr)
                << " registry_status="
                << static_cast<uint32_t>(registry_report.status)
                << " registry_core_status="
                << surface_paint_authority_obligation_status_name(
                       registry_report.core_status)
                << " annotation_changed="
                << PaintProfiling::bool_flag(annotation_changed)
                << " gui_thread=1 legacy_annotation_published="
                << PaintProfiling::bool_flag(
                       result == PublishEntryResult::Published ||
                       result == PublishEntryResult::AlreadyPublished)
                << " ready_candidate_retained="
                << PaintProfiling::bool_flag(
                       publication_retry_scheduled)
                << " publication_retry_attempt="
                << (result == PublishEntryResult::RetryableFailure ?
                        entry->publication_retry_count : 0u)
                << " deterministic_failure="
                << PaintProfiling::bool_flag(
                       deterministic_publication_failure)
                << " terminal_failure_memoized="
                << PaintProfiling::bool_flag(
                       publication_failure_memoized)
                << " budget_signature="
                << compatibility_budget_signature(
                       entry->materialization_budget)
                << " retry_ceiling_signature="
                << compatibility_budget_signature(
                       entry->materialization_retry_ceiling)
                << " publication_retry_scheduled="
                << PaintProfiling::bool_flag(publication_retry_scheduled)
                << " retry_exhausted="
                << PaintProfiling::bool_flag(
                       result == PublishEntryResult::RetryableFailure &&
                       !publication_retry_scheduled)
                << " entry_released="
                << PaintProfiling::bool_flag(!publication_retry_scheduled &&
                    (!entry->page_owner || result == PublishEntryResult::Published || result == PublishEntryResult::AlreadyPublished))
                << " authority_demoted=0 cpu_full_materialization=0";
        });
        if (result == PublishEntryResult::RetryableFailure) {
            if (!publication_retry_scheduled) {
                it = retire_failed(it);
                continue;
            }
            ++it;
            continue;
        }
        if (result != PublishEntryResult::Published && result != PublishEntryResult::AlreadyPublished) {
            it = retire_failed(it);
            continue;
        }
        coordinator.failures.erase(it->first);
        abandon_entry(entry);
        it = coordinator.entries.erase(it);
    }
    // A prepare-only tick never executes or queues project success actions.
    if (prepare_only) return;
    if (!gpu_paint_project_page_compatibility_pending(current_project)) {
        const auto actions = coordinator.page_actions.find(current_project);
        if (actions != coordinator.page_actions.end()) {
            auto ready = std::move(actions->second);
            coordinator.page_actions.erase(actions);
            const uint64_t epoch = coordinator.action_epoch;
            const size_t snapshot_time = plater->get_active_snapshot_time();
            try { wxTheApp->CallAfter([ready, current_project, epoch, snapshot_time]() mutable {
                auto* current = wxGetApp().plater();

                if (!current || current->model().id().id != current_project ||
                    current->get_active_snapshot_time() != snapshot_time ||
                    project_coordinator().action_epoch != epoch ||
                    gpu_paint_project_page_compatibility_pending(current_project)) {
                    cancel_page_action_batch(ready);
                    return;
                }
                for (auto& action : ready) {
                    if (project_coordinator().action_epoch != epoch || current->model().id().id != current_project ||
                        gpu_paint_project_page_compatibility_pending(current_project)) {
                        cancel_page_action_batch(ready);
                        break;
                    }
                    action.run_success();
                }
            }); } catch (...) {
                cancel_page_action_batch(ready);
                PaintProfiling::log_info([](auto& log) { log << "phase=gpu_paint_page_project_action result=dispatch_failed"; });
            }
        }
    }
}

void advance_page_entry_preparation_only(
    const std::shared_ptr<ProjectCompatibilityEntry>& entry) noexcept
{
    if (!entry || !entry->page_owner) return;
    try {
        poll_project_compatibility_on_gui_thread(entry.get());
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_project_coordinator result=prepare_only_advanced"
                << " project_id=" << entry->key.project_identity
                << " object_id=" << entry->key.object_id << " volume_id=" << entry->key.volume_id
                << " commit_revision=" << entry->page_baseline.revision.commit_revision
                << " source_snapshot_time=" << entry->source_snapshot_time
                << " source_annotation_timestamp=" << entry->source_annotation_timestamp
                << " private_worker_started=" << (entry->page_materialization_started && entry->materialization.valid())
                << " candidate_ready=" << bool(entry->candidate && entry->candidate->ready())
                << " model_mutated=0 page_actions_dispatched=0";
        });
    } catch (...) {
        // Optional scheduling advancement cannot reject an already accepted
        // obligation. Its original queued poll still owns failure handling.
        request_project_poll_from_any_thread();
    }
}

void request_project_poll_from_any_thread() noexcept
{
    bool expected = false;
    if (!project_poll_queued().compare_exchange_strong(
            expected, true, std::memory_order_acq_rel,
            std::memory_order_acquire))
        return;
    if (wxTheApp == nullptr) {
        project_poll_queued().store(false, std::memory_order_release);
        return;
    }
    try {
        wxTheApp->CallAfter([]() {
            project_poll_queued().store(false, std::memory_order_release);
            poll_project_compatibility_on_gui_thread();
        });
    } catch (...) {
        project_poll_queued().store(false, std::memory_order_release);
    }
}

} // namespace

bool gpu_paint_handoff_page_compatibility_to_project(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    GpuPaintHierarchyCompatibilityPrewarmTask& topology_prewarm,
    const std::shared_ptr<const SurfacePaintFacetTopology>& topology,
    const std::shared_ptr<const TriangleMesh>& mesh,
    const GpuPaintHierarchyCompatibilityOwner& compatibility,
    uint64_t source_annotation_timestamp, size_t snapshot_time, bool* newly_accepted,
    GpuPaintPreparedPageCompatibility* prepared)
{
    if (newly_accepted) *newly_accepted = false;
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread() || owner == nullptr || mesh == nullptr ||
        key.project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        key.object_id == kGpuPaintAuthorityInvalidObjectId ||
        key.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        key.mesh_hash == 0u || source_annotation_timestamp == 0u ||
        !surface_paint_annotation_target_valid(key.annotation_target) ||
        !baseline.valid() || !owner->page_authority_active() || owner->page_authority_circuit_broken() ||
        !same_page_baseline(baseline, owner->current_page_baseline()) ||
        baseline.root_count != mesh->facets_count() ||
        !compatibility.on_owner_thread())
        return false;
    if (prepared != nullptr && !prepared_page_matches(
            *prepared, key, baseline, source_annotation_timestamp))
        return false;
    const bool prepared_reused = prepared != nullptr && prepared->candidate != nullptr;
    const bool preparation_retiring = prepared != nullptr && !prepared_reused;
    const CoordinatorKey map_key = coordinator_key(key);
    const auto existing = coordinator.entries.find(map_key);
    GpuPaintPageCompatibilityApplicationScope requested {
        key, owner, baseline, mesh, source_annotation_timestamp, snapshot_time};
    std::optional<GpuPaintPageCompatibilityApplicationScope> previous;
    const ProjectCompatibilityEntry* prior = existing != coordinator.entries.end() ? existing->second.get() : nullptr;
    if (prior && prior->page_owner) previous.emplace(GpuPaintPageCompatibilityApplicationScope {
        prior->key, prior->page_owner, prior->page_baseline, prior->page_mesh,
        prior->source_annotation_timestamp, prior->source_snapshot_time});
    Plater* current_plater = wxTheApp ? wxGetApp().plater() : nullptr;
    const size_t current_snapshot_time = current_plater ? current_plater->get_active_snapshot_time() : 0u;
    const auto decision = current_plater ? gpu_paint_page_compatibility_handoff_decision(
        requested, previous ? &*previous : nullptr,
        prior ? prior->page_state : GpuPaintProjectPageState::NotRequired,
        current_plater->model(), current_snapshot_time) : GpuPaintPageCompatibilityHandoffDecision {};
    if (decision.kind == GpuPaintPageCompatibilityHandoffKind::Rejected) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_project_coordinator result=handoff_rejected"
                << " reason=current_application_scope volume_id=" << key.volume_id
                << " source_snapshot_time=" << snapshot_time
                << " current_snapshot_time=" << current_snapshot_time
                << " prior_page_state=" << unsigned(prior ? prior->page_state : GpuPaintProjectPageState::NotRequired)
                << " authority_retained=1 model_mutated=0";
        });
        return false;
    }
    if (decision.kind == GpuPaintPageCompatibilityHandoffKind::KeepExisting) {
        auto& retained = *existing->second;
        if (prepared != nullptr && retained.candidate == nullptr)
            adopt_prepared_page(retained, *prepared);
        if (decision.invalidate_actions) {
            cancel_project_page_actions(coordinator, key.project_identity);
        }
        retained.source_snapshot_time = snapshot_time;
        request_project_poll_from_any_thread();
        advance_page_entry_preparation_only(existing->second);
        return true;
    }
    const bool explicit_same_value_retry = decision.kind == GpuPaintPageCompatibilityHandoffKind::RearmFailed;
    try {
        auto entry = std::make_shared<ProjectCompatibilityEntry>();
        entry->key = key;
        entry->annotation_target = key.annotation_target;
        entry->compatibility = compatibility;
        entry->page_owner = owner;
        entry->page_baseline = baseline;
        entry->page_mesh = mesh;
        entry->page_topology = topology;
        entry->source_annotation_timestamp = source_annotation_timestamp;
        entry->materialization_budget =
            gpu_paint_hierarchy_compatibility_consumer_budget();
        entry->materialization_retry_ceiling = entry->materialization_budget;
        entry->source_snapshot_time = snapshot_time;
        entry->accepted_us = PaintProfiling::timestamp_us();
        // Allocate the replacement before cancelling the previous obligation.
        if (existing == coordinator.entries.end()) {
            coordinator.entries.emplace(map_key, entry);
        } else {
            abandon_entry(existing->second);
            existing->second = entry;
        }
        if (decision.invalidate_actions) {
            cancel_project_page_actions(coordinator, key.project_identity);
        }
        entry->topology_prewarm = std::move(topology_prewarm);
        if (entry->topology_prewarm.valid())
            entry->topology_prewarm.set_completion_callback(
                [] { request_project_poll_from_any_thread(); });
        coordinator.failures.erase(map_key);
        if (prepared != nullptr)
            adopt_prepared_page(*entry, *prepared);
    } catch (...) {
        return false;
    }
    if (newly_accepted) *newly_accepted = true;
    request_project_poll_from_any_thread();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_project_coordinator"
            << " result=accepted project_id=" << key.project_identity
            << " object_id=" << key.object_id << " volume_id=" << key.volume_id
            << " commit_revision=" << baseline.revision.commit_revision
            << " projection_started=0 compatibility_started=0"
            << " prepared_reused=" << (prepared_reused ? 1 : 0)
            << " preparation_retiring=" << (preparation_retiring ? 1 : 0)
            << " explicit_same_value_retry=" << (explicit_same_value_retry ? 1 : 0)
            << " source_snapshot_time=" << snapshot_time
            << " current_snapshot_time=" << current_snapshot_time
            << " authority_retained=1 model_mutated=0";
    });
    // Start only this exact accepted entry before the GUI's first Scene draw
    // can spend seconds streaming pages. Publication remains in the later poll
    // behind its original active-painter/full-frame and application guards.
    const auto accepted = coordinator.entries.find(map_key);
    if (accepted != coordinator.entries.end())
        advance_page_entry_preparation_only(accepted->second);
    return true;
}

void gpu_paint_cancel_page_compatibility_handoff(
    const GpuPaintAuthorityModelVolumeKey& key) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return;
    cancel_project_page_actions(coordinator, key.project_identity);
    const CoordinatorKey map_key = coordinator_key(key);
    const auto found = coordinator.entries.find(map_key);
    if (found != coordinator.entries.end() && found->second != nullptr) {
        const auto& entry = found->second;
        if (entry->page_owner != nullptr) {
            abandon_entry(entry);
            coordinator.entries.erase(found);
        }
    }
    // A cancelled Page continuation must not leave a negative memo that
    // blocks the legacy close path from admitting a later exact generation.
    coordinator.failures.erase(map_key);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_project_coordinator"
            << " result=cancelled"
            << " project_id=" << key.project_identity
            << " object_id=" << key.object_id
            << " volume_id=" << key.volume_id
            << " authority_retained=1 model_mutated=0";
    });
}

bool gpu_paint_take_over_failed_page_compatibility_for_local_close(
    const GLGizmoPainterBase& requesting_painter,
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintCanonicalPageBaseline& baseline,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::shared_ptr<const TriangleMesh>& mesh,
    uint64_t source_annotation_timestamp, size_t snapshot_time) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread() || !wxTheApp) return false;
    Plater* plater = wxGetApp().plater();
    GLCanvas3D* canvas = plater ? plater->get_current_canvas3D() : nullptr;
    auto* current_gizmo = canvas ? canvas->get_gizmos_manager().get_current() : nullptr;
    auto* current_painter = dynamic_cast<GLGizmoPainterBase*>(current_gizmo);
    const bool painter_on = current_painter == &requesting_painter &&
        current_painter && current_painter->get_state() == GLGizmoBase::On &&
        current_painter->gpu_paint_annotation_target() == key.annotation_target;
    const int selected_index = canvas ? canvas->get_selection().get_object_idx() : -1;
    const uint64_t selected_object = plater && selected_index >= 0 &&
        static_cast<size_t>(selected_index) < plater->model().objects.size() &&
        plater->model().objects[static_cast<size_t>(selected_index)] ?
            plater->model().objects[static_cast<size_t>(selected_index)]->id().id :
            kGpuPaintAuthorityInvalidObjectId;
    const size_t current_snapshot = plater ? plater->get_active_snapshot_time() : 0u;
    const CoordinatorKey map_key = coordinator_key(key);
    const auto found = coordinator.entries.find(map_key);
    const auto retained = found != coordinator.entries.end() ? found->second : nullptr;
    std::optional<GpuPaintPageCompatibilityApplicationScope> previous;
    if (retained && retained->page_owner) previous.emplace(GpuPaintPageCompatibilityApplicationScope {
        retained->key, retained->page_owner, retained->page_baseline, retained->page_mesh,
        retained->source_annotation_timestamp, retained->source_snapshot_time});
    const GpuPaintPageCompatibilityApplicationScope requested {
        key, owner, baseline, mesh, source_annotation_timestamp, snapshot_time};
    const bool allowed = plater && (!retained || previous) &&
        gpu_paint_page_compatibility_local_close_takeover_allowed(requested,
            previous ? &*previous : nullptr,
            retained ? retained->page_state : GpuPaintProjectPageState::NotRequired,
            plater->model(), current_snapshot, painter_on, selected_object);
    if (!allowed) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_project_coordinator result=local_close_takeover_rejected"
                << " volume_id=" << key.volume_id << " prior_page_state="
                << unsigned(retained ? retained->page_state : GpuPaintProjectPageState::NotRequired)
                << " painter_on=" << painter_on << " source_snapshot_time=" << snapshot_time
                << " current_snapshot_time=" << current_snapshot
                << " authority_retained=1 model_mutated=0";
        });
        return false;
    }
    if (retained) {
        abandon_entry(retained);
        coordinator.entries.erase(found);
        coordinator.failures.erase(map_key);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_project_coordinator result=local_close_takeover"
                << " project_id=" << key.project_identity << " object_id=" << key.object_id
                << " volume_id=" << key.volume_id << " commit_revision=" << baseline.revision.commit_revision
                << " source_snapshot_time=" << snapshot_time << " current_snapshot_time=" << current_snapshot
                << " authority_retained=1 painter_close_barrier=1 project_actions_preserved=1 model_mutated=0";
        });
    }
    return true;
}

GpuPaintProjectPageState gpu_paint_project_page_state(uint64_t project_identity) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    // Queries and all consumers belong to the GUI thread. Fail closed otherwise.
    if (!coordinator.on_owner_thread()) return GpuPaintProjectPageState::Failed;
    auto state = GpuPaintProjectPageState::NotRequired;
    for (const auto& item : coordinator.entries) {
        const auto& entry = item.second;
        if (!entry || !entry->page_owner || entry->key.project_identity != project_identity ||
            entry->abandoned.load(std::memory_order_acquire)) continue;
        if (entry->page_state == GpuPaintProjectPageState::Failed ||
            entry->page_state == GpuPaintProjectPageState::Superseded) return entry->page_state;
        if (state == GpuPaintProjectPageState::NotRequired ||
            entry->page_state == GpuPaintProjectPageState::Pending) state = entry->page_state;
    }
    return state;
}

bool gpu_paint_project_page_compatibility_pending(uint64_t project_identity) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (gpu_paint_project_page_state(project_identity) !=
            GpuPaintProjectPageState::NotRequired)
        return true;
    // Publication may have completed while the close dialog still owns
    // the input barrier. Keep project consumers blocked until that GUI
    // barrier is explicitly released by the painter.
    return coordinator.on_owner_thread() &&
        project_publication_barrier_pending(project_identity);
}

bool gpu_paint_defer_project_page_action(uint64_t project_identity,
    std::function<void()> action, std::function<void()> on_cancel)
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!action) return false;
    const auto state = gpu_paint_project_page_state(project_identity);
    const bool close_barrier = state == GpuPaintProjectPageState::NotRequired &&
        coordinator.on_owner_thread() &&
        project_publication_barrier_pending(project_identity);
    if (state == GpuPaintProjectPageState::NotRequired && !close_barrier)
        return false;
    if (coordinator.on_owner_thread() &&
        (state == GpuPaintProjectPageState::Pending ||
         state == GpuPaintProjectPageState::Ready || close_barrier)) {
        try {
            // Keep the original cancellation callback intact on allocation failure.
            GpuPaintDeferredProjectPageAction deferred(action, on_cancel);
            coordinator.page_actions[project_identity].emplace_back(std::move(deferred));
            request_project_poll_from_any_thread();
            return true;
        } catch (...) {
            PaintProfiling::log_info([](auto& log) {
                log << "phase=gpu_paint_page_project_action result=enqueue_failed consumer_blocked=1";
            });
        }
    }
    if (coordinator.on_owner_thread()) {
        try { if (on_cancel) on_cancel(); } catch (...) {
            PaintProfiling::log_info([](auto& log) {
                log << "phase=gpu_paint_page_project_action result=cancel_callback_failed";
            });
        }
    }
    // True consumes rejected/OOM requests without using preceding annotation.
    return true;
}

void gpu_paint_cancel_project_page_actions(uint64_t project_identity) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread()) return;
    cancel_project_page_actions(coordinator, project_identity);
}

bool gpu_paint_handoff_compatibility_to_project(
    const GpuPaintAuthorityModelVolumeKey& key,
    const GpuPaintSparseHierarchyStoreOwner& canonical_store,
    const GpuPaintHierarchyCompatibilityOwner& compatibility_owner,
    GpuPaintHierarchyCompatibilityMaterializationTask& materialization,
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate>& pending_candidate)
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread() ||
        key.project_identity == kGpuPaintAuthorityInvalidProjectIdentity ||
        key.object_id == kGpuPaintAuthorityInvalidObjectId ||
        key.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        key.mesh_hash == 0u ||
        !surface_paint_annotation_target_valid(key.annotation_target) ||
        !canonical_store.initialized ||
        canonical_store.bridge_version !=
            kGpuPaintSparseHierarchyStoreBridgeVersion ||
        canonical_store.facet_count == 0u ||
        !compatibility_owner.on_owner_thread() ||
        (!materialization.valid() && pending_candidate == nullptr))
        return false;

    const SurfacePaintRevision revision = canonical_store.store.revision();
    const SurfacePaintSparseStructuralIdentity identity =
        canonical_store.store.identity();
    GpuPaintHierarchyCompatibilityMaterializationSnapshot task_snapshot;
    const GpuPaintHierarchyCompatibilityPrewarmStatus task_status =
        materialization.valid() ?
            gpu_paint_poll_hierarchy_compatibility_materialization(
                materialization, task_snapshot) :
            GpuPaintHierarchyCompatibilityPrewarmStatus::Idle;
    const bool task_matches = !materialization.valid() ||
        (task_snapshot.volume_id == key.volume_id &&
         task_snapshot.mesh_hash == key.mesh_hash &&
         task_snapshot.revision == revision &&
         task_snapshot.store_identity == identity &&
         task_snapshot.source_annotation_timestamp != 0u);
    const bool candidate_matches = pending_candidate == nullptr ||
        (pending_candidate->ready() &&
         pending_candidate->volume_id() == key.volume_id &&
         pending_candidate->mesh_hash() == key.mesh_hash &&
         pending_candidate->revision() == revision &&
         pending_candidate->store_identity() == identity &&
         pending_candidate->source_annotation_timestamp() != 0u);
    const uint64_t source_annotation_timestamp = materialization.valid() ?
        task_snapshot.source_annotation_timestamp :
        pending_candidate->source_annotation_timestamp();
    const bool source_timestamps_match =
        !materialization.valid() || pending_candidate == nullptr ||
        task_snapshot.source_annotation_timestamp ==
            pending_candidate->source_annotation_timestamp();
    if (!task_matches || !candidate_matches || !source_timestamps_match ||
        source_annotation_timestamp == 0u)
        return false;

    const CoordinatorKey map_key = coordinator_key(key);
    const auto page_entry = coordinator.entries.find(map_key);
    if (page_entry != coordinator.entries.end() && page_entry->second && page_entry->second->page_owner)
        return false;
    const auto failure_found = coordinator.failures.find(map_key);
    if (failure_found != coordinator.failures.end()) {
        const ProjectCompatibilityFailureMemo& memo = failure_found->second;
        const bool exact_failed_target = memo.key.mesh_hash == key.mesh_hash &&
            memo.revision == revision && memo.store_identity == identity &&
            memo.source_annotation_timestamp == source_annotation_timestamp;
        const bool same_revision_identity_conflict =
            memo.key.mesh_hash == key.mesh_hash &&
            memo.revision == revision && memo.store_identity != identity;
        const bool budget_expanded = materialization.valid() &&
            compatibility_budget_strictly_expands(
                task_snapshot.retry_ceiling, memo.retry_ceiling);
        if ((memo.key.mesh_hash == key.mesh_hash &&
             revision < memo.revision) ||
            same_revision_identity_conflict ||
            (exact_failed_target && !budget_expanded &&
             pending_candidate == nullptr)) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_project_handoff"
                    << " result=rejected"
                    << " reason="
                    << (same_revision_identity_conflict ?
                            "same_revision_identity_conflict" :
                        revision <
                                memo.revision ?
                            "newer_terminal_revision_owned" :
                            "memoized_terminal_failure")
                    << " project_id=" << key.project_identity
                    << " object_id=" << key.object_id
                    << " volume_id=" << key.volume_id
                    << " commit_revision=" << revision.commit_revision
                    << " source_annotation_timestamp="
                    << source_annotation_timestamp
                    << " prepare_status="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           memo.status)
                    << " retry_ceiling_signature="
                    << compatibility_budget_signature(memo.retry_ceiling)
                    << " duplicate_rebuild_suppressed=1";
            });
            return false;
        }
    }

    std::shared_ptr<ProjectCompatibilityEntry> entry;
    try {
        entry = std::make_shared<ProjectCompatibilityEntry>();
        entry->key = key;
        entry->annotation_target = key.annotation_target;
        entry->store.bridge_version = canonical_store.bridge_version;
        entry->store.initialized = canonical_store.initialized;
        entry->store.reseed_count = canonical_store.reseed_count;
        entry->store.facet_count = canonical_store.facet_count;
        entry->store.last_stroke_id = canonical_store.last_stroke_id;
        entry->store.store =
            canonical_store.store.current_value_without_history();
        entry->compatibility = compatibility_owner;
        entry->source_annotation_timestamp = source_annotation_timestamp;
        entry->materialization_budget = materialization.valid() ?
            task_snapshot.budget :
            gpu_paint_hierarchy_compatibility_consumer_budget();

        entry->materialization_retry_ceiling = materialization.valid() ?
            task_snapshot.retry_ceiling :
            gpu_paint_hierarchy_compatibility_consumer_budget();
        entry->materialization_retry_ceiling_limited_by_availability =
            materialization.valid() &&
            task_snapshot.budget_limited_by_availability;
        const auto found = coordinator.entries.find(map_key);
        if (found == coordinator.entries.end()) {
            coordinator.entries.emplace(map_key, entry);
        } else {
            const SurfacePaintRevision existing_revision =
                found->second->store.store.revision();
            const SurfacePaintSparseStructuralIdentity existing_identity =
                found->second->store.store.identity();
            if ((found->second->key.mesh_hash == key.mesh_hash &&
                 revision <
                     existing_revision) ||
                (found->second->key.mesh_hash == key.mesh_hash &&
                 existing_revision == revision &&
                 existing_identity != identity) ||
                (found->second->key.mesh_hash == key.mesh_hash &&
                 existing_revision == revision &&
                 existing_identity == identity &&
                 found->second->source_annotation_timestamp ==
                     source_annotation_timestamp))
                return false;
            abandon_entry(found->second);
            found->second = entry;
        }
    } catch (...) {
        return false;
    }

    // All allocation and map insertion succeeded. Only now transfer the
    // move-only result path away from the closing painter.
    bool materialization_valid = false;
    {
        std::lock_guard<std::mutex> lock(entry->materialization_mutex);
        entry->materialization = std::move(materialization);
        materialization_valid = entry->materialization.valid();
    }
    entry->candidate = std::move(pending_candidate);
    bool watcher_started = false;
    if (materialization_valid && entry->candidate == nullptr) {
        try {
            std::thread(watch_materialization_terminal, entry).detach();
            watcher_started = true;
        } catch (...) {
            const auto found = coordinator.entries.find(coordinator_key(key));
            if (found != coordinator.entries.end() &&
                found->second.get() == entry.get())
                coordinator.entries.erase(found);
            {
                std::lock_guard<std::mutex> lock(
                    entry->materialization_mutex);
                materialization = std::move(entry->materialization);
            }
            pending_candidate = std::move(entry->candidate);
            return false;
        }
    } else {
        request_project_poll_from_any_thread();
    }

    // The accepted generation has either a new Store tuple, a changed hard
    // budget, or an already-prepared successful candidate. Any older negative
    // cache for this volume no longer governs admission.
    coordinator.failures.erase(map_key);

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_compatibility_project_handoff"
            << " result=accepted"
            << " project_id=" << key.project_identity
            << " object_id=" << key.object_id
            << " volume_id=" << key.volume_id
            << " commit_revision=" << revision.commit_revision
            << " source_annotation_timestamp="
            << source_annotation_timestamp
            << " task_status=" << task_status_name(task_status)
            << " candidate_ready="
            << PaintProfiling::bool_flag(entry->candidate != nullptr)
            << " watcher_started="
            << PaintProfiling::bool_flag(watcher_started)
            << " shared_store_view=1 history_copied=0"
            << " authority_mutated=0 model_mutated=0";
    });
    return true;
}

bool gpu_paint_project_compatibility_owns(
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint64_t source_annotation_timestamp)
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return false;
    const CoordinatorKey map_key = coordinator_key(key);
    const auto found = coordinator.entries.find(map_key);
    if (found != coordinator.entries.end() && found->second != nullptr &&
        !found->second->abandoned.load(std::memory_order_acquire) &&
        found->second->key.mesh_hash == key.mesh_hash &&
        found->second->store.store.revision() == revision &&
        found->second->store.store.identity() == identity &&
        found->second->source_annotation_timestamp ==
            source_annotation_timestamp)
        return true;

    // Backward-compatible boolean callers cannot distinguish a running owner
    // from a deterministic failure. Treat an exact failure under the current
    // production hard ceiling as owned so they still suppress a duplicate.
    // New admission code should use the tri-state query below and reject the
    // terminal case immediately instead of remaining Deferred.
    const auto failed = coordinator.failures.find(map_key);
    if (failed == coordinator.failures.end())
        return false;
    const ProjectCompatibilityFailureMemo& memo = failed->second;
    return memo.key.mesh_hash == key.mesh_hash && memo.revision == revision &&
        memo.store_identity == identity &&
        memo.source_annotation_timestamp == source_annotation_timestamp &&
        !compatibility_budget_strictly_expands(
            gpu_paint_hierarchy_compatibility_consumer_budget(),
            memo.retry_ceiling);
}

GpuPaintProjectCompatibilityState gpu_paint_query_project_compatibility(
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity,
    uint64_t source_annotation_timestamp,
    const SurfacePaintCompatibilityBudget& budget,
    GpuPaintHierarchyCompatibilityStatus* terminal_failure_status,
    const GpuPaintPageCompatibilityApplicationScope* current_page_scope,
    const GpuPaintSparseHierarchyStoreOwner* current_page_projection,
    const GpuPaintPageStoreProjectionWitness* current_projection_witness)
{
    if (terminal_failure_status != nullptr)
        *terminal_failure_status =
            GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return GpuPaintProjectCompatibilityState::NotOwned;

    const CoordinatorKey map_key = coordinator_key(key);
    auto active = coordinator.entries.find(map_key);
    if (active != coordinator.entries.end() && active->second && active->second->page_owner &&
        !active->second->abandoned.load(std::memory_order_acquire) &&
        (active->second->page_state == GpuPaintProjectPageState::Failed ||
         active->second->page_state == GpuPaintProjectPageState::Superseded) &&
        current_page_scope && current_page_projection && wxTheApp) {
        const auto& retained = active->second;
        const auto& scope = *current_page_scope;
        const auto& projection = *current_page_projection;
        const auto value = scope.owner ? scope.owner->current() : nullptr;
        const auto hierarchy = projection.store.hierarchy_shared();
        const auto page_hierarchy = value ? value->cpu_hierarchy_owner() : nullptr;
        const bool source_tuple = scope.key.bridge_version == key.bridge_version &&
            scope.key.project_identity == key.project_identity && scope.key.object_id == key.object_id &&
            scope.key.volume_id == key.volume_id && scope.key.annotation_target == key.annotation_target &&
            scope.key.mesh_hash == key.mesh_hash && scope.baseline.revision == revision &&
            scope.annotation_timestamp == source_annotation_timestamp;
        const bool projection_proven = source_tuple && projection.initialized &&
            projection.facet_count == scope.baseline.root_count && projection.store.revision() == revision &&
            projection.store.identity() == identity &&
            (!scope.baseline.compatibility_identity_available || scope.baseline.compatibility_identity == identity) &&
            projection.store.hierarchy().default_state() == scope.baseline.default_state &&
            value && value->valid() && value->page_backed() &&
            value->matches(scope.baseline.revision, scope.baseline.semantic_identity) &&
            ((page_hierarchy && page_hierarchy == hierarchy &&
              !page_hierarchy.owner_before(hierarchy) && !hierarchy.owner_before(page_hierarchy)) ||
             (current_projection_witness && current_projection_witness->matches(
                 scope.baseline.receipt, revision, projection.store)));
        Plater* plater = wxGetApp().plater();
        GLCanvas3D* canvas = plater ? plater->get_current_canvas3D() : nullptr;
        auto* gizmo = canvas ? canvas->get_gizmos_manager().get_current() : nullptr;
        auto* painter = dynamic_cast<GLGizmoPainterBase*>(gizmo);
        const int selected_index = canvas ? canvas->get_selection().get_object_idx() : -1;
        const bool active_scope = painter && painter->get_state() == GLGizmoBase::On &&
            painter->gpu_paint_annotation_target() == key.annotation_target && selected_index >= 0 &&
            static_cast<size_t>(selected_index) < plater->model().objects.size() &&
            plater->model().objects[static_cast<size_t>(selected_index)] &&
            plater->model().objects[static_cast<size_t>(selected_index)]->id().id == key.object_id;
        const GpuPaintPageCompatibilityApplicationScope previous {retained->key, retained->page_owner,
            retained->page_baseline, retained->page_mesh, retained->source_annotation_timestamp,
            retained->source_snapshot_time};
        if (active_scope && gpu_paint_page_compatibility_superseded_preparation_allowed(scope, previous,
                retained->page_state, plater->model(), plater->get_active_snapshot_time(), projection_proven)) {
            if (!retained->superseded_preparation_logged) {
                retained->superseded_preparation_logged = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_project_coordinator result=superseded_preparation_admitted"
                        << " volume_id=" << key.volume_id
                        << " previous_commit_revision=" << retained->page_baseline.revision.commit_revision
                        << " commit_revision=" << revision.commit_revision
                        << " obligation_retained=1 consumer_blocked=1 project_worker_restarted=0";
                });
            }
            // Only the proved current active Page may start its local producer.
            // Keep the terminal entry and consumer barrier until actual publication.
            return GpuPaintProjectCompatibilityState::NotOwned;
        }
    }
    if (active != coordinator.entries.end() && active->second != nullptr &&
        !active->second->abandoned.load(std::memory_order_acquire) &&
        active->second->key.mesh_hash == key.mesh_hash &&
        active->second->store.store.revision() == revision &&
        active->second->store.store.identity() == identity &&
        active->second->source_annotation_timestamp ==
            source_annotation_timestamp) {
        if (active->second->page_owner &&
            (active->second->page_state == GpuPaintProjectPageState::Failed ||
             active->second->page_state == GpuPaintProjectPageState::Superseded))
            return GpuPaintProjectCompatibilityState::DeterministicFailure;
        return GpuPaintProjectCompatibilityState::InFlight;
    }

    if (active != coordinator.entries.end() && active->second && active->second->page_owner) {
        if (terminal_failure_status) *terminal_failure_status = GpuPaintHierarchyCompatibilityStatus::RevisionMismatch;
        return GpuPaintProjectCompatibilityState::DeterministicFailure;
    }

    if (active != coordinator.entries.end() && active->second != nullptr) {
        const SurfacePaintRevision active_revision =
            active->second->store.store.revision();
        const SurfacePaintSparseStructuralIdentity active_identity =
            active->second->store.store.identity();
        const bool source_epoch_changed =
            active->second->key.mesh_hash == key.mesh_hash &&
            active_revision == revision && active_identity == identity &&
            active->second->source_annotation_timestamp !=
                source_annotation_timestamp;
        const bool target_supersedes =
            active->second->key.mesh_hash != key.mesh_hash ||
            active_revision < revision ||
            source_epoch_changed;
        if (target_supersedes) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_project_coordinator"
                    << " result=superseded"
                    << " reason=newer_producer_query"
                    << " project_id=" << key.project_identity
                    << " object_id=" << key.object_id
                    << " volume_id=" << key.volume_id
                    << " previous_commit_revision="
                    << active_revision.commit_revision
                    << " target_commit_revision="
                    << revision.commit_revision
                    << " mesh_replaced="
                    << PaintProfiling::bool_flag(
                           active->second->key.mesh_hash != key.mesh_hash)
                    << " source_annotation_changed="
                    << PaintProfiling::bool_flag(source_epoch_changed)
                    << " latest_revision_wins=1";
            });
            abandon_entry(active->second);
            coordinator.entries.erase(active);
        } else {
            // A same/newer project-owned producer with a conflicting tuple is
            // not permission to overlap another whole-model build. Surface it
            // as a terminal admission conflict; explicit reconciliation or
            // invalidation must establish a new source tuple first.
            if (terminal_failure_status != nullptr)
                *terminal_failure_status =
                    revision <
                            active_revision ||
                        active_revision != revision ?
                    GpuPaintHierarchyCompatibilityStatus::RevisionMismatch :
                    GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
            return GpuPaintProjectCompatibilityState::DeterministicFailure;
        }
    }

    auto failed = coordinator.failures.find(map_key);
    if (failed == coordinator.failures.end())
        return GpuPaintProjectCompatibilityState::NotOwned;
    const ProjectCompatibilityFailureMemo& memo = failed->second;
    // Revision ordering dominates tuple mismatch. In particular, a stale
    // older caller must not use a mesh/source mismatch to erase a terminal
    // result for a newer commit and immediately restart obsolete work.
    if (memo.key.mesh_hash != key.mesh_hash) {
        coordinator.failures.erase(failed);
        return GpuPaintProjectCompatibilityState::NotOwned;
    }

    if (revision < memo.revision) {
        if (terminal_failure_status != nullptr)
            *terminal_failure_status =
                GpuPaintHierarchyCompatibilityStatus::RevisionMismatch;
        return GpuPaintProjectCompatibilityState::DeterministicFailure;
    }
    if (memo.revision < revision) {
        coordinator.failures.erase(failed);
        return GpuPaintProjectCompatibilityState::NotOwned;
    }
    if (memo.revision != revision || memo.store_identity != identity) {
        if (terminal_failure_status != nullptr)
            *terminal_failure_status =
                memo.revision != revision ?
                    GpuPaintHierarchyCompatibilityStatus::RevisionMismatch :
                    GpuPaintHierarchyCompatibilityStatus::StoreIdentityMismatch;
        return GpuPaintProjectCompatibilityState::DeterministicFailure;
    }
    if (memo.source_annotation_timestamp != source_annotation_timestamp ||
        compatibility_budget_strictly_expands(budget, memo.retry_ceiling)) {
        coordinator.failures.erase(failed);
        return GpuPaintProjectCompatibilityState::NotOwned;
    }

    if (terminal_failure_status != nullptr)
        *terminal_failure_status = memo.status;
    return GpuPaintProjectCompatibilityState::DeterministicFailure;
}

bool gpu_paint_retire_fulfilled_page_compatibility(
    const GpuPaintPageCompatibilityApplicationScope& scope, uint64_t verified_annotation_token) noexcept
{
    try {
        ProjectCompatibilityCoordinator& coordinator = project_coordinator();
        if (!coordinator.on_owner_thread() || !wxTheApp) return false;
        const auto map_key = coordinator_key(scope.key);
        const auto active = coordinator.entries.find(map_key);
        if (active == coordinator.entries.end() || !active->second || !active->second->page_owner ||
            active->second->abandoned.load(std::memory_order_acquire) ||
            (active->second->page_state != GpuPaintProjectPageState::Failed &&
             active->second->page_state != GpuPaintProjectPageState::Superseded)) return false;
        const auto retained = active->second;
        Plater* plater = wxGetApp().plater();
        if (!plater) return false;
        const GpuPaintPageCompatibilityApplicationScope previous {retained->key, retained->page_owner,
            retained->page_baseline, retained->page_mesh, retained->source_annotation_timestamp,
            retained->source_snapshot_time};
        if (!gpu_paint_page_compatibility_terminal_retirement_allowed(scope, previous, retained->page_state,
                plater->model(), plater->get_active_snapshot_time(), true)) return false;
        ModelObject* object = find_object(plater->model(), scope.key.object_id);
        ModelVolume* volume = object ? find_volume(*object, scope.key.volume_id) : nullptr;
        if (!volume) return false;
        const auto& annotation = volume->surface_paint_annotation(scope.key.annotation_target);
        uint64_t token = verified_annotation_token;
        if ((token == 0u && !gpu_paint_authority_annotation_token(annotation.get_data(), token)) ||
            token == 0u || annotation.timestamp() != scope.annotation_timestamp) return false;
        std::shared_ptr<GpuPaintCanonicalStoreOwner> published_owner;
        GpuPaintCanonicalPageBaseline published_baseline;
        GpuPaintAuthorityCompatibilityReceipt published_receipt;
        GpuPaintAuthorityProjectReport report;
        const auto& registry = gpu_paint_authority_project_registry(scope.key.annotation_target);
        const bool published = registry.lease_canonical_page_for_painter(scope.key, scope.baseline.root_count,
            scope.baseline.revision.mesh_revision, scope.baseline.revision.domain_revision, token,
            published_owner, published_baseline, published_receipt, report) == GpuPaintAuthorityProjectStatus::Ready &&
            published_owner == scope.owner && !published_owner.owner_before(scope.owner) &&
            !scope.owner.owner_before(published_owner) &&
            gpu_paint_same_compatibility_page_baseline(published_baseline, scope.baseline) &&
            published_receipt.source_revision == scope.baseline.revision &&
            published_receipt.annotation_token == token && annotation.timestamp() == scope.annotation_timestamp;
        if (!gpu_paint_page_compatibility_terminal_retirement_allowed(scope, previous, retained->page_state,
                plater->model(), plater->get_active_snapshot_time(), published)) return false;
        const auto checked_entry = coordinator.entries.find(map_key);
        if (checked_entry == coordinator.entries.end() || checked_entry->second != retained) return false;
        const auto previous_revision = retained->page_baseline.revision.commit_revision;
        abandon_entry(retained);
        coordinator.entries.erase(checked_entry);
        coordinator.failures.erase(map_key);
        // No callback captured against the failed application's scope may run
        // merely because a newer owner now has a complete publication.
        cancel_project_page_actions(coordinator, scope.key.project_identity);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_project_coordinator result=fulfilled_terminal_retired"
                << " project_id=" << scope.key.project_identity << " object_id=" << scope.key.object_id
                << " volume_id=" << scope.key.volume_id << " previous_commit_revision=" << previous_revision
                << " commit_revision=" << scope.baseline.revision.commit_revision
                << " annotation_token=" << token << " published_registry_proof=1"
                << " authority_retained=1 model_mutated=0";
        });
        return true;
    } catch (...) { return false; }
}

void gpu_paint_resume_project_compatibility_publication() noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread()) return;
    // A final publication can leave only deferred actions behind. The
    // close dialog calls this function after releasing its barrier, so
    // poll once more even when no Page entry remains.
    if (coordinator.entries.empty() && coordinator.page_actions.empty())
        return;
    request_project_poll_from_any_thread();
}

void gpu_paint_clear_project_compatibility(uint64_t project_identity) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return;
    cancel_project_page_actions(coordinator, project_identity);
    for (auto it = coordinator.entries.begin();
         it != coordinator.entries.end();) {
        if (std::get<0>(it->first) == project_identity) {
            abandon_entry(it->second);
            it = coordinator.entries.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = coordinator.failures.begin();
         it != coordinator.failures.end();) {
        if (std::get<0>(it->first) == project_identity)
            it = coordinator.failures.erase(it);
        else
            ++it;
    }
}

void gpu_paint_invalidate_project_compatibility(
    const GpuPaintAuthorityModelVolumeKey& key) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return;
    cancel_project_page_actions(coordinator, key.project_identity);
    const CoordinatorKey map_key = coordinator_key(key);
    const auto active = coordinator.entries.find(map_key);
    if (active != coordinator.entries.end()) {
        abandon_entry(active->second);
        coordinator.entries.erase(active);
    }
    coordinator.failures.erase(map_key);
}

void gpu_paint_retain_project_compatibility_only(
    uint64_t project_identity) noexcept
{
    ProjectCompatibilityCoordinator& coordinator = project_coordinator();
    if (!coordinator.on_owner_thread())
        return;
    for (auto it = coordinator.page_actions.begin(); it != coordinator.page_actions.end();) {
        if (it->first != project_identity) {
            const uint64_t cancelled_project = it->first;
            cancel_project_page_actions(coordinator, cancelled_project);
            it = coordinator.page_actions.upper_bound(cancelled_project);
        } else ++it;
    }
    for (auto it = coordinator.entries.begin();
         it != coordinator.entries.end();) {
        if (std::get<0>(it->first) != project_identity) {
            abandon_entry(it->second);
            it = coordinator.entries.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = coordinator.failures.begin();
         it != coordinator.failures.end();) {
        if (std::get<0>(it->first) != project_identity)
            it = coordinator.failures.erase(it);
        else
            ++it;
    }
}

} // namespace Slic3r::GUI
