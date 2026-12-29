#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/Hooks.hpp"
#endif
// Host bridge between Gizmo interaction and the GPU surface-paint runtime.
// This file owns UI-driven resource/session sequencing, runtime restoration,
// and whole-volume fallback routing. At HierarchyAuthority the project-owned
// structural Store is committed truth; TriangleSelector and annotation remain
// failure-atomic compatibility derivatives published at explicit boundaries.
#include "../Compute/ComputeBackend.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "MultipartHeight.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Geometry/Domain.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "../Rendering/PageRecoveryPolicy.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "ProgressSchedule.hpp"
#include "EntryPreparationPolicy.hpp"
#include "LegacyConversionSelector.hpp"
#include "ApplicationHistoryBoundary.hpp"
#include "PageRecoveryPolicy.hpp"
#include "HeightFrozenDisplayPolicy.hpp"
#include "../Policy/MemoryBudget.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/HierarchyRollout.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/3DBed.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "../Working/AcceptedHeightPredecessor.hpp"
#include "../Working/AcceptedHeightTerminal.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/Utils/TestHelper.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"

#include "libslic3r/Geometry.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintGeometry.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r::GUI {

namespace {

// The persistent hierarchy is shared by every painter gizmo, while the
// serialized compatibility value lives in a tool-specific FacetsAnnotation.
// Keep this mapping in the runtime admission layer so authority validation and
// publication always hash the same annotation that the active gizmo edits.
// Bound eager working residency to one mesh: small parts initialize quickly
// already, while prewarming every part of a multi-volume object could multiply
// the roughly 500 MiB transient working reserve.
inline constexpr size_t kGpuPaintWorkingPrewarmFacetThreshold = 250'000u;

bool page_height_frame_cache_enabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_DRAIN_FRAME_CACHE");
        return !value || value[0] != '0' || value[1] != '\0';
    }();
    return enabled;
}

// Keep the scope timer outside the callback's local class scope: MSVC may
// reject its aggregate/default-member initialization inside a lambda (C2326).
// This object only lives on the callback's stack; log_timing runs synchronously.
struct GpuPaintProgressCallbackTiming {
    GpuPaintProgressSchedule& schedule;
    const uint64_t& active_stroke;
    uint64_t stroke, tick, start, notified, queue_us;
    uint64_t context_us = 0u, preview_us = 0u, advance_us = 0u;
    const bool native_delivery;
    const PaintProfiling::ThreadLogCost before;
    const GpuPaintProgressDelivery delivery;

    GpuPaintProgressCallbackTiming(GpuPaintProgressSchedule& schedule_ref,
        const uint64_t& active_stroke_ref, uint64_t stroke_id, uint64_t tick_id,
        uint64_t started_us, uint64_t notified_us, uint64_t queued_us,
        const GpuPaintProgressDelivery& receipt)
        : schedule(schedule_ref), active_stroke(active_stroke_ref),
          stroke(stroke_id), tick(tick_id), start(started_us),
          notified(notified_us), queue_us(queued_us),
          native_delivery(schedule_ref.native_owner_delivery),
          before(PaintProfiling::thread_log_cost()), delivery(receipt)
    {}

    GpuPaintProgressCallbackTiming(const GpuPaintProgressCallbackTiming&) = delete;
    GpuPaintProgressCallbackTiming& operator=(const GpuPaintProgressCallbackTiming&) = delete;

    ~GpuPaintProgressCallbackTiming()
    {
        const uint64_t finished = PaintProfiling::timestamp_us();
        const auto after = PaintProfiling::thread_log_cost();
        if (active_stroke == stroke) {
            schedule.callback_work_us += finished - start;
            schedule.context_work_us += context_us;
            schedule.telemetry_work_us += after.wall_us - before.wall_us;
        }
        PaintProfiling::log_timing([this, finished, after](auto& log) {
            log << "phase=gpu_paint_progress_callback stroke_id=" << stroke
                << " tick=" << tick << " notified_us=" << notified
                << " entered_us=" << start << " exited_us=" << finished
                << " gui_queue_us=" << queue_us
                << " callback_wall_us=" << finished - start
                << " context_us=" << context_us << " preview_us=" << preview_us
                << " advance_us=" << advance_us
                << " telemetry_us=" << after.wall_us - before.wall_us
                << " telemetry_file_us=" << after.file_us - before.file_us
                << " telemetry_sink_us=" << after.sink_us - before.sink_us
                << " telemetry_calls=" << after.calls - before.calls
                << " gui_delivery=" << delivery.delivery_backend
                << " native_selected=" << native_delivery
                << " timing_buckets_overlap=1";
        });
        if (PaintProfiling::wait_trace_enabled()) {
            PaintProfiling::log_timing([this, finished](auto& log) {
                log << "phase=gpu_paint_message_delivery stroke_id=" << stroke << " tick=" << tick
                    << " notification_id=" << delivery.notification_id
                    << " actual_backend=" << delivery.delivery_backend
                    << " wake_backend=" << delivery.wake_backend
                    << " due_us=" << delivery.due_us << " notified_us=" << delivery.notified_us
                    << " post_begin_us=" << delivery.post_begin_us << " post_end_us=" << delivery.post_end_us
                    << " native_post_begin_us=" << delivery.native_post_begin_us
                    << " native_post_end_us=" << delivery.native_post_end_us
                    << " first_window_us=" << delivery.first_window_us
                    << " window_entered_us=" << delivery.window_entered_us
                    << " callback_entered_us=" << start << " callback_exited_us=" << finished
                    << " notifier_tid=" << delivery.notifier_tid << " poster_tid=" << delivery.poster_tid
                    << " window_tid=" << delivery.window_tid << " callback_tid=" << PaintProfiling::native_thread_id()
                    << " nested_deferrals=" << delivery.nested_deferrals << " reposts=" << delivery.reposts
                    << " coalesced=" << delivery.coalesced << " post_error=" << delivery.post_error
                    << " debugger_attached=" << PaintProfiling::debugger_attached()
                    << " gui_spans_dropped=" << PaintProfiling::gui_wait_trace_state().dropped
                    << " missing_timestamp_is_unknown=1";
            });
        }
    }
};

struct GpuPaintPendingDelivery {
    GpuPaintProgressDelivery receipt;
    std::atomic<uint64_t> post_end {0u};
};

// Record existing zero-timeout fence observations, without another GL query.
void record_progress_poll(GpuPaintProgressSchedule& schedule,
    const GpuPaintProgressFenceEvidence& before_fences, const GpuPaintProgressFenceEvidence& fences,
    GpuPaintProgressWait wait_before, uint64_t stroke_id, uint64_t tick,
    uint64_t receipt_serial, unsigned steps, bool made_progress, uint64_t elapsed_us,
    const char* coordinator_stage)
{
    // Runtime replacement on a failure may reset its evidence.
    const auto delta = [](uint64_t after, uint64_t before) { return after >= before ? after - before : 0u; };
    const uint64_t checks = delta(fences.checks, before_fences.checks);
    const uint64_t pending = delta(fences.pending, before_fences.pending);
    const uint64_t ready = delta(fences.ready, before_fences.ready);
    const uint64_t failed = delta(fences.failed, before_fences.failed);
    schedule.fence_checks += checks;
    schedule.fence_pending += pending;
    schedule.fence_ready += ready;
    schedule.fence_failed += failed;
    if (tick <= 8u ||
        tick % 64u == 0u || wait_before != schedule.wait || failed) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_progress_poll stroke_id=" << stroke_id
                << " policy=deadline_ready_continuation_v4"
                << " tick=" << tick << " coordinator_stage=" << coordinator_stage
                << " wait_before=" << gpu_paint_progress_wait_name(wait_before)
                << " wait_after=" << gpu_paint_progress_wait_name(schedule.wait)
                << " steps=" << steps << " made_progress=" << made_progress
                << " fence_checks=" << checks << " fence_pending=" << pending
                << " fence_ready=" << ready << " fence_failed=" << failed
                << " last_fence_result=" << (checks ? gpu_paint_progress_fence_name(fences.result) : "not_checked")
                << " last_fence_stage=" << (checks ? fences.stage : "none")
                << " last_fence_checked_us=" << (checks ? fences.checked_us : 0u)
                << " last_fence_receipt_serial=" << (checks ? fences.receipt_serial : 0u)
                << " last_fence_update_serial=" << (checks ? fences.update_serial : 0u)
                << " current_receipt_serial=" << receipt_serial
                << " callback_work_us=" << elapsed_us;
        });
    }
}

template <class T>
void sort_unique_local(std::vector<T>& values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

template <class T>
void append_unique_local(std::vector<T>& dst, const std::vector<T>& src)
{
    if (src.empty())
        return;

    dst.insert(dst.end(), src.begin(), src.end());
    sort_unique_local(dst);
}

template <class T>
void remove_value_local(std::vector<T>& values, const T& value)
{
    values.erase(std::remove(values.begin(), values.end(), value), values.end());
}

std::vector<const ModelVolume*> collect_model_part_volumes(const ModelObject* mo)
{
    std::vector<const ModelVolume*> volumes;
    if (mo == nullptr)
        return volumes;

    volumes.reserve(mo->volumes.size());
    for (const ModelVolume* mv : mo->volumes)
        if (mv->is_model_part())
            volumes.emplace_back(mv);

    return volumes;
}

const char* render_path_state_name(GpuPaintRenderPathState state)
{
    switch (state) {
    case GpuPaintRenderPathState::GPU:                      return "gpu";
    case GpuPaintRenderPathState::DisabledByConfig:         return "disabled_by_config";
    case GpuPaintRenderPathState::UnsupportedGL:            return "unsupported_gl";
    case GpuPaintRenderPathState::WrongTool:                return "wrong_tool";
    case GpuPaintRenderPathState::PointerCursor:            return "pointer_cursor";
    case GpuPaintRenderPathState::WrongShader:              return "wrong_shader";
    case GpuPaintRenderPathState::MissingMeshResources:     return "missing_mesh_resources";
    case GpuPaintRenderPathState::MixedSourceFacetFallback: return "mixed_source_facet_fallback";
    case GpuPaintRenderPathState::RendererNotReady:         return "renderer_not_ready";
    case GpuPaintRenderPathState::SparsePreviewNotReady:    return "sparse_preview_not_ready";
    case GpuPaintRenderPathState::Unknown:
    default:
        return "unknown";
    }
}

// Display selection does not modify the frozen stroke or transfer Store authority.
GpuPaintResolvedPath resolve_gpu_paint_display_path(
    const GpuPaintPathConfig& configured_path,
    bool                      gpu_first_enabled,
    bool                      gpu_stroke_enabled)
{
    return resolve_gpu_paint_path(configured_path, gpu_first_enabled, gpu_stroke_enabled);
}

double max_linear_scale(const Transform3d& trafo_matrix)
{
    const Matrix3d linear = trafo_matrix.matrix().block<3, 3>(0, 0);
    return std::max({ linear.col(0).norm(), linear.col(1).norm(), linear.col(2).norm(), 1e-9 });
}

bool is_source_facet_implicit_domain(const GpuPaintMeshResources* mesh)
{
    return mesh != nullptr &&
           gpu_paint_domain_mode_uses_implicit_source_facets(mesh->domain_mode) &&
           mesh->domain_cell_count == mesh->source_facet_count &&
           mesh->domain_cell_count > 0;
}

bool has_domain_cell_mapping(const GpuPaintMeshResources* mesh)
{
    if (is_source_facet_implicit_domain(mesh))
        return true;

    return mesh != nullptr &&
           mesh->domain_cell_count > 0 &&
           mesh->domain_cell_descs.size() >= mesh->domain_cell_count &&
           mesh->domain_facet_descs.size() >= mesh->source_facet_count;
}

bool gpu_paint_seed_cell_meta(
    const GpuPaintMeshResources& render_mesh,
    int                          cell_idx,
    uint32_t&                    out_facet_idx,
    uint16_t&                    out_local_u,
    uint16_t&                    out_local_v,
    bool&                        out_flipped)
{
    if (cell_idx < 0 || static_cast<size_t>(cell_idx) >= render_mesh.domain_cell_descs.size())
        return false;

    const GpuPaintDomainCellDesc& cell_desc = render_mesh.domain_cell_descs[static_cast<size_t>(cell_idx)];
    const std::array<uint16_t, 2> local_coord = gpu_paint_unpack_local_coord(cell_desc.local_coord_packed);
    out_facet_idx = cell_desc.facet_id;
    out_local_u = local_coord[0];
    out_local_v = local_coord[1];
    out_flipped = gpu_paint_domain_cell_is_flipped(cell_desc);
    return true;
}

void log_gpu_paint_seed_lookup_mismatch(
    const GpuPaintMeshResources& render_mesh,
    int                          mesh_idx,
    uint64_t                     stroke_id,
    int                          facet_idx,
    const Vec3f&                 barycentric,
    int                          cpu_seed_cell_idx,
    int                          shader_seed_cell_idx)
{
    static thread_local uint64_t last_logged_stroke_id = 0;
    static thread_local int      last_logged_mesh_idx = -1;

    if (last_logged_stroke_id == stroke_id && last_logged_mesh_idx == mesh_idx)
        return;

    last_logged_stroke_id = stroke_id;
    last_logged_mesh_idx = mesh_idx;

    uint32_t cpu_cell_facet_idx = std::numeric_limits<uint32_t>::max();
    uint16_t cpu_local_u = 0;
    uint16_t cpu_local_v = 0;
    bool     cpu_flipped = false;
    const bool has_cpu_cell = gpu_paint_seed_cell_meta(
        render_mesh, cpu_seed_cell_idx, cpu_cell_facet_idx, cpu_local_u, cpu_local_v, cpu_flipped);

    uint32_t shader_cell_facet_idx = std::numeric_limits<uint32_t>::max();
    uint16_t shader_local_u = 0;
    uint16_t shader_local_v = 0;
    bool     shader_flipped = false;
    const bool has_shader_cell = gpu_paint_seed_cell_meta(
        render_mesh, shader_seed_cell_idx, shader_cell_facet_idx, shader_local_u, shader_local_v, shader_flipped);

    uint32_t subdivision = 0u;
    uint32_t first_cell = 0u;
    uint32_t cell_count = 0u;
    if (facet_idx >= 0 && static_cast<size_t>(facet_idx) < render_mesh.domain_facet_descs.size()) {
        const GpuPaintDomainFacetDesc& facet_desc = render_mesh.domain_facet_descs[static_cast<size_t>(facet_idx)];
        subdivision = gpu_paint_domain_subdivision_level(facet_desc);
        first_cell = facet_desc.first_cell;
        cell_count = facet_desc.cell_count;
    }

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_seed_lookup_mismatch"
            << " mesh_idx=" << mesh_idx
            << " stroke_id=" << stroke_id
            << " facet_idx=" << facet_idx
            << " bary_u=" << barycentric.x()
            << " bary_v=" << barycentric.y()
            << " bary_w=" << barycentric.z()
            << " subdivision=" << subdivision
            << " first_cell=" << first_cell
            << " cell_count=" << cell_count
            << " cpu_seed_cell=" << cpu_seed_cell_idx
            << " shader_seed_cell=" << shader_seed_cell_idx
            << " cpu_cell_valid=" << PaintProfiling::bool_flag(has_cpu_cell)
            << " cpu_cell_facet=" << cpu_cell_facet_idx
            << " cpu_local_u=" << cpu_local_u
            << " cpu_local_v=" << cpu_local_v
            << " cpu_flipped=" << PaintProfiling::bool_flag(cpu_flipped)
            << " shader_cell_valid=" << PaintProfiling::bool_flag(has_shader_cell)
            << " shader_cell_facet=" << shader_cell_facet_idx
            << " shader_local_u=" << shader_local_u
            << " shader_local_v=" << shader_local_v
            << " shader_flipped=" << PaintProfiling::bool_flag(shader_flipped);
    });
}

bool has_authoritative_domain_cell_states(const GpuPaintMeshResources* mesh, const CpuFacetStateMirror::MeshState& mesh_state)
{
    return has_domain_cell_mapping(mesh) &&
           mesh_state.domain_cell_states_authoritative &&
           mesh_state.domain_cell_states.size() == mesh->domain_cell_count &&
           (!is_source_facet_implicit_domain(mesh) || !mesh_state.has_mixed_state);
}

bool legacy_display_selector_matches_authority(const GpuPaintStrokeMeshResources* stroke)
{
    return stroke != nullptr && stroke->sparse_hierarchy_store.initialized &&
        stroke->legacy_display_selector_valid &&
        stroke->legacy_display_selector_revision == stroke->sparse_hierarchy_store.store.revision() &&
        stroke->legacy_display_annotation_timestamp == stroke->model_annotation_timestamp;
}

// Exact sparse Authority is a second legal source for a mixed source facet.
// Unlike domain_cell_states, the structural Store preserves the complete
// adaptive tree. Once that Store exists it is the sole canonical CPU value:
// the mutable W1 Shadow is only an optional diagnostic oracle and must not be
// required for admission. In particular, the private-next commit path publishes
// an immutable Store value without constructing a second million-node Shadow;
bool page_baseline_exact_match(
    const GpuPaintCanonicalPageBaseline& lhs,
    const GpuPaintCanonicalPageBaseline& rhs)
{
    return lhs.valid() && rhs.valid() &&
        lhs.revision == rhs.revision &&
        lhs.semantic_identity == rhs.semantic_identity &&
        lhs.root_count == rhs.root_count &&
        lhs.default_state == rhs.default_state &&
        lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
        lhs.canonical_source == rhs.canonical_source;
}

// Retained origins remain Page-backed while Undo exposes their initial value.
// Their authority eligibility stays unchanged; history alone must not be lost
// merely because that origin predates the first Page-native commit.
bool retained_page_owner(const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner)
{
    const auto value = owner ? owner->current() : nullptr;
    return owner && !owner->page_authority_circuit_broken() && value && value->page_backed();
}

bool exact_installed_page_source(
    const GpuPaintMeshResources* render_mesh,
    const GpuPaintStrokeMeshResources* stroke_mesh,
    uint64_t expected_commit_revision,
    GpuPaintCanonicalPageBaseline* out_baseline = nullptr)
{
    if (render_mesh == nullptr || stroke_mesh == nullptr ||
        render_mesh->paged_store_residency == nullptr ||
        render_mesh->page_authority_residency_pending != nullptr ||
        render_mesh->paged_store_residency->status() !=
            GpuPaintPagedStoreResidencyStatus::Ready)
        return false;
    const auto& residency = render_mesh->paged_store_residency;
    const auto owner = residency->canonical_store_owner();
    const GpuPaintCanonicalPageBaseline installed =
        residency->page_baseline();
    const GpuPaintCanonicalPageBaseline current =
        owner != nullptr ? owner->current_page_baseline() :
                           GpuPaintCanonicalPageBaseline {};
    const bool page_authority_source = installed.page_authority &&
        current.page_authority && owner != nullptr &&
        owner->page_authority_active();
    // Undo can reinstall the trusted first-stroke Page archive without a
    // receipt. valid() proves its empty archive and canonical default source;
    // the shared tuple/revision checks below still bind it to the live owner.
    const bool implicit_default_source =
        installed.receipt == nullptr && current.receipt == nullptr;
    const auto owner_value = owner != nullptr ? owner->current() : nullptr;
    const bool store_projection_source =
        !installed.page_authority &&
        installed.cpu_store_fallback_available &&
        installed.compatibility_identity_available &&
        ((owner_value != nullptr && owner_value->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection) ||
         (stroke_mesh->sparse_hierarchy_store.initialized &&
          stroke_mesh->sparse_hierarchy_store.facet_count == stroke_mesh->source_facet_count &&
          stroke_mesh->sparse_hierarchy_store.store.revision() == installed.revision &&
          stroke_mesh->sparse_hierarchy_store.store.identity() == installed.compatibility_identity));
    const bool exact = installed.valid() && current.valid() &&
        page_baseline_exact_match(installed, current) &&
        owner != nullptr &&
        !owner->page_authority_circuit_broken() &&
        (page_authority_source || store_projection_source || implicit_default_source) &&
        installed.root_count == render_mesh->source_facet_count &&
        stroke_mesh->source_facet_count ==
            render_mesh->source_facet_count &&
        installed.revision.mesh_revision == render_mesh->mesh_revision &&
        installed.revision.domain_revision == render_mesh->domain_revision &&
        installed.revision.mesh_revision == stroke_mesh->mesh_revision &&
        installed.revision.domain_revision == stroke_mesh->domain_revision &&
        installed.revision.commit_revision == expected_commit_revision;
    if (exact && out_baseline != nullptr)
        *out_baseline = installed;
    return exact;
}

bool exact_installed_page_authority(
    const GpuPaintMeshResources* render_mesh,
    const GpuPaintStrokeMeshResources* stroke_mesh,
    uint64_t expected_commit_revision,
    GpuPaintCanonicalPageBaseline* out_baseline = nullptr)
{
    GpuPaintCanonicalPageBaseline installed;
    if (!exact_installed_page_source(
            render_mesh, stroke_mesh, expected_commit_revision,
            &installed) ||
        !installed.page_authority)
        return false;
    if (out_baseline != nullptr)
        *out_baseline = installed;
    return true;
}

// coupling admission to that duplicate would turn a successful O(1) ownership
// transfer into a false mixed-source rejection on the following stroke.
//
// Compatibility annotation and renderer residency remain independent gates.
// The former is validated by authority_volume_requires_exact_runtime(), while
// the latter is validated by the display path or by the exact active-working
// view gate in render_selector_mesh().
bool has_exact_hierarchy_authority(
    const GpuPaintMeshResources* render_mesh,
    const GpuPaintStrokeMeshResources* stroke_mesh,
    const CpuFacetStateMirror::MeshState& mesh_state)
{
    if (!gpu_paint_hierarchy_authority_enabled(
            gpu_paint_requested_hierarchy_rollout_stage()) ||
        render_mesh == nullptr || stroke_mesh == nullptr)
        return false;
    if (exact_installed_page_source(
            render_mesh, stroke_mesh, mesh_state.commit_revision))
        return true;
    if (!stroke_mesh->sparse_hierarchy_store.initialized)
        return false;
    const SurfacePaintRevision& revision =
        stroke_mesh->sparse_hierarchy_store.store.revision();
    return stroke_mesh->source_facet_count == render_mesh->source_facet_count &&
           stroke_mesh->sparse_hierarchy_store.facet_count ==
               render_mesh->source_facet_count &&
           revision.mesh_revision == render_mesh->mesh_revision &&
           revision.domain_revision == render_mesh->domain_revision &&
           revision.commit_revision == mesh_state.commit_revision;
}

// Distinguishes a genuinely unclaimed Legacy volume (which may start its first
// Authority stroke from an exact uniform seed) from a project volume whose
// canonical Store must already be restored. Any registered state, including a
// PublicationRequired or stale-token failure, requires the exact runtime tuple;
// those states must never fall through to a coarse W1 Shadow merely because the
// source-facet summary happens to be uniform.
bool authority_volume_requires_exact_runtime(
    PainterGizmoType painter_type, const ModelObject* object, int mesh_idx,
    const GpuPaintStrokeMeshResources* stroke_mesh,
    uint64_t commit_revision,
    bool& out_required)
{
    out_required = false;
    if (object == nullptr || object->get_model() == nullptr || mesh_idx < 0)
        return false;
    const std::vector<const ModelVolume*> volumes =
        collect_model_part_volumes(object);
    if (static_cast<size_t>(mesh_idx) >= volumes.size() ||
        volumes[static_cast<size_t>(mesh_idx)] == nullptr)
        return false;

    const ModelVolume& volume = *volumes[static_cast<size_t>(mesh_idx)];
    if (stroke_mesh == nullptr ||
        !stroke_mesh->authority_mesh_hash_valid ||
        stroke_mesh->authority_mesh_hash == 0u ||
        stroke_mesh->authority_mesh_hash_volume_id != volume.id().id ||
        stroke_mesh->authority_mesh_hash_mesh_revision !=
            stroke_mesh->mesh_revision)
        return false;

    const uint64_t mesh_hash = stroke_mesh->authority_mesh_hash;
    uint64_t annotation_token = 0u;
    if (stroke_mesh->authority_annotation_token_valid &&
        stroke_mesh->authority_annotation_token_volume_id == volume.id().id &&
        stroke_mesh->authority_annotation_token_commit_revision ==
            commit_revision &&
        stroke_mesh->model_annotation_timestamp != 0u &&
        stroke_mesh->model_annotation_timestamp ==
            volume.surface_paint_annotation(gpu_paint_annotation_target_for_tool(painter_type)).timestamp()) {
        // Commit revision alone is not an annotation epoch: compatibility,
        // CPU fallback or another model mutation can replace the legacy value
        // without advancing the structural Store. Reuse the cached token only
        // while the exact FacetsAnnotation timestamp observed at publication
        // is still live, otherwise hash the current annotation below and let
        // registry admission fail closed against the changed value.
        annotation_token = stroke_mesh->authority_annotation_token;
    } else {
        if (!gpu_paint_authority_annotation_token(
                volume.surface_paint_annotation(gpu_paint_annotation_target_for_tool(painter_type)).get_data(), annotation_token) ||
            annotation_token == 0u)
            return false;
        stroke_mesh->authority_annotation_token = annotation_token;
        stroke_mesh->authority_annotation_token_volume_id = volume.id().id;
        stroke_mesh->authority_annotation_token_commit_revision =
            commit_revision;
        stroke_mesh->authority_annotation_token_valid = true;
    }

    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = gpu_paint_annotation_target_for_tool(painter_type);
    key.project_identity = object->get_model()->id().id;
    key.object_id = object->id().id;
    key.volume_id = volume.id().id;
    key.mesh_hash = mesh_hash;
    GpuPaintAuthorityProjectObservation observation;
    GpuPaintAuthorityProjectReport report;
    const GpuPaintAuthorityProjectStatus status =
        gpu_paint_authority_project_registry(gpu_paint_annotation_target_for_tool(painter_type)).observe_volume(
            key, annotation_token, false, observation, report);
    if (status == GpuPaintAuthorityProjectStatus::NotApplicable &&
        report.core_status ==
            SurfacePaintAuthorityObligationStatus::NotApplicable) {
        out_required = false;
        return true;
    }
    // observe_volume() exposes the registered Store tuple even while
    // publication is incomplete. Per-volume admission below additionally
    // validates Published route, exact annotation/barrier, no pending work,
    // and the durable canonical Store without coupling this volume to other
    // independently selected authority volumes in the project.
    out_required = true;
    if (status != GpuPaintAuthorityProjectStatus::Ready ||
        stroke_mesh == nullptr ||
        !stroke_mesh->sparse_hierarchy_store.initialized ||
        observation.authority.store_revision !=
            stroke_mesh->sparse_hierarchy_store.store.revision() ||
        observation.authority.store_identity !=
            stroke_mesh->sparse_hierarchy_store.store.identity())
        return false;
    SurfacePaintAuthorityAdmissionToken token;
    GpuPaintAuthorityProjectReport admission_report;
    const GpuPaintAuthorityProjectStatus admission =
        gpu_paint_authority_project_registry(gpu_paint_annotation_target_for_tool(painter_type)).admit_volume(
            observation, token, admission_report);
    if (admission == GpuPaintAuthorityProjectStatus::Ready)
        return token.volume_id == key.volume_id &&
               token.store_revision == observation.authority.store_revision &&
               token.store_identity == observation.authority.store_identity &&
               token.annotation_token == annotation_token;

    // PublicationRequired means only that the legacy compatibility annotation
    // is still being materialized. The exact local Store identity was
    // proved above and the render gate independently requires its matching GPU
    // residency, so interactive painting may continue. Save/slice still calls
    // the strict registry admission and therefore remains fail-closed.
    return admission == GpuPaintAuthorityProjectStatus::CoreRejected &&
           admission_report.core_status ==
               SurfacePaintAuthorityObligationStatus::PublicationRequired;
}

void rebuild_domain_cell_states_from_facet_states(const GpuPaintMeshResources* mesh, CpuFacetStateMirror::MeshState& mesh_state)
{
    mesh_state.domain_cell_states_authoritative = false;
    if (!has_domain_cell_mapping(mesh)) {
        mesh_state.domain_cell_states.clear();
        return;
    }

    mesh_state.domain_cell_states.assign(mesh->domain_cell_count, 0u);
    constexpr size_t kParallelDomainScanThreshold = 16u * 1024u;
    if (is_source_facet_implicit_domain(mesh)) {
        const size_t cell_count = std::min(mesh_state.domain_cell_states.size(), mesh_state.source_facet_states.size());
        if (cell_count >= kParallelDomainScanThreshold) {
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0u, cell_count,
                                           kParallelDomainScanThreshold),
                [&](const tbb::blocked_range<size_t>& range) {
                    std::copy(mesh_state.source_facet_states.begin() + range.begin(),
                              mesh_state.source_facet_states.begin() + range.end(),
                              mesh_state.domain_cell_states.begin() + range.begin());
                });
        } else {
            std::copy_n(mesh_state.source_facet_states.begin(),
                        static_cast<ptrdiff_t>(cell_count),
                        mesh_state.domain_cell_states.begin());
        }
        mesh_state.domain_cell_states_authoritative = !mesh_state.has_mixed_state;
        return;
    }

    const size_t cell_count = std::min(mesh_state.domain_cell_states.size(), mesh->domain_cell_descs.size());
    const auto fill_range = [&](size_t begin, size_t end) {
        for (size_t cell_idx = begin; cell_idx < end; ++cell_idx) {
            const uint32_t facet_idx = mesh->domain_cell_descs[cell_idx].facet_id;
            if (static_cast<size_t>(facet_idx) < mesh_state.source_facet_states.size())
                mesh_state.domain_cell_states[cell_idx] =
                    mesh_state.source_facet_states[static_cast<size_t>(facet_idx)];
        }
    };
    if (cell_count >= kParallelDomainScanThreshold) {
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0u, cell_count,
                                       kParallelDomainScanThreshold),
            [&](const tbb::blocked_range<size_t>& range) {
                fill_range(range.begin(), range.end());
            });
    } else {
        fill_range(0u, cell_count);
    }
}

bool query_selector_domain_cell_state(
    const GpuPaintMeshResources& mesh,
    const TriangleSelectorGUI&   selector,
    size_t                       cell_idx,
    uint32_t&                    out_state)
{
    out_state = 0u;
    if (is_source_facet_implicit_domain(&mesh)) {
        if (cell_idx >= mesh.source_facet_count)
            return false;

        TriangleSelector::SourceFacetStateSummary summary;
        if (!selector.query_source_facet_state_summary(static_cast<int>(cell_idx), summary))
            return false;

        out_state = summary.state;
        return !summary.mixed;
    }

    if (cell_idx >= mesh.domain_cell_descs.size())
        return false;

    const GpuPaintDomainCellDesc& cell_desc = mesh.domain_cell_descs[cell_idx];
    const size_t facet_idx = static_cast<size_t>(cell_desc.facet_id);
    if (facet_idx >= mesh.domain_facet_descs.size())
        return false;

    const GpuPaintDomainFacetDesc& facet_desc = mesh.domain_facet_descs[facet_idx];
    const GpuPaintDomainCellTriangle triangle = gpu_paint_domain_cell_triangle(facet_desc, cell_desc);
    const Vec3f barycentric_center = (triangle.barycentric[0] + triangle.barycentric[1] + triangle.barycentric[2]) / 3.0f;

    EnforcerBlockerType selector_state = EnforcerBlockerType::NONE;
    if (!selector.query_source_facet_state_at_barycentric(static_cast<int>(facet_idx), barycentric_center, selector_state))
        return false;

    out_state = static_cast<uint32_t>(selector_state);
    return true;
}

bool rebuild_domain_cell_states_from_selector(
    const GpuPaintMeshResources*    mesh,
    const TriangleSelectorGUI&      selector,
    CpuFacetStateMirror::MeshState& mesh_state)
{
    mesh_state.domain_cell_states_authoritative = false;
    if (!has_domain_cell_mapping(mesh)) {
        mesh_state.domain_cell_states.clear();
        return false;
    }

    mesh_state.domain_cell_states.assign(mesh->domain_cell_count, 0u);
    if (is_source_facet_implicit_domain(mesh)) {
        const size_t cell_count = std::min(mesh_state.domain_cell_states.size(), mesh_state.source_facet_states.size());
        std::copy_n(mesh_state.source_facet_states.begin(), static_cast<ptrdiff_t>(cell_count), mesh_state.domain_cell_states.begin());
        mesh_state.domain_cell_states_authoritative = !mesh_state.has_mixed_state;
        return mesh_state.domain_cell_states_authoritative;
    }

    constexpr size_t kParallelDomainQueryThreshold = 16u * 1024u;
    std::atomic<bool> all_valid{true};
    const auto query_range = [&](size_t begin, size_t end) {
        for (size_t cell_idx = begin; cell_idx < end; ++cell_idx) {
            if (!all_valid.load(std::memory_order_relaxed))
                return;
            uint32_t cell_state = 0u;
            if (!query_selector_domain_cell_state(
                    *mesh, selector, cell_idx, cell_state)) {
                all_valid.store(false, std::memory_order_relaxed);
                return;
            }
            mesh_state.domain_cell_states[cell_idx] = cell_state;
        }
    };
    if (mesh->domain_cell_count >= kParallelDomainQueryThreshold) {
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0u, mesh->domain_cell_count,
                                       kParallelDomainQueryThreshold),
            [&](const tbb::blocked_range<size_t>& range) {
                query_range(range.begin(), range.end());
            });
    } else {
        query_range(0u, mesh->domain_cell_count);
    }
    if (!all_valid.load(std::memory_order_relaxed))
        return false;

    mesh_state.domain_cell_states_authoritative = true;
    return true;
}

bool rebuild_domain_cell_states_for_dirty_facets_from_selector(
    const GpuPaintMeshResources*    mesh,
    const TriangleSelectorGUI&      selector,
    const std::vector<int>&         dirty_source_facets,
    CpuFacetStateMirror::MeshState& mesh_state)
{
    if (!has_domain_cell_mapping(mesh) ||
        mesh_state.domain_cell_states.size() != mesh->domain_cell_count)
        return false;

    std::vector<int> unique_dirty_facets = dirty_source_facets;
    sort_unique_local(unique_dirty_facets);
    if (is_source_facet_implicit_domain(mesh)) {
        for (const int facet_idx_int : unique_dirty_facets) {
            if (facet_idx_int < 0 || static_cast<size_t>(facet_idx_int) >= mesh_state.domain_cell_states.size())
                return false;
            if (static_cast<size_t>(facet_idx_int) < mesh_state.source_facet_states.size())
                mesh_state.domain_cell_states[static_cast<size_t>(facet_idx_int)] = mesh_state.source_facet_states[static_cast<size_t>(facet_idx_int)];
        }
        mesh_state.domain_cell_states_authoritative = !mesh_state.has_mixed_state;
        return mesh_state.domain_cell_states_authoritative;
    }

    for (const int facet_idx_int : unique_dirty_facets) {
        if (facet_idx_int < 0 || static_cast<size_t>(facet_idx_int) >= mesh->domain_facet_descs.size())
            return false;

        const GpuPaintDomainFacetDesc& facet_desc = mesh->domain_facet_descs[static_cast<size_t>(facet_idx_int)];
        const size_t first_cell = facet_desc.first_cell;
        if (first_cell >= mesh_state.domain_cell_states.size())
            return false;

        const size_t cell_count = std::min<size_t>(facet_desc.cell_count, mesh_state.domain_cell_states.size() - first_cell);
        if (cell_count != facet_desc.cell_count)
            return false;

        for (size_t offset = 0; offset < cell_count; ++offset) {
            const size_t cell_idx = first_cell + offset;
            uint32_t cell_state = 0u;
            if (!query_selector_domain_cell_state(*mesh, selector, cell_idx, cell_state)) {
                mesh_state.domain_cell_states_authoritative = false;
                return false;
            }

            mesh_state.domain_cell_states[cell_idx] = cell_state;
        }
    }

    mesh_state.domain_cell_states_authoritative = true;
    return true;
}

bool recompute_facet_summary_from_domain_cells(
    const GpuPaintMeshResources*           mesh,
    const CpuFacetStateMirror::MeshState&  mesh_state,
    int                                    facet_idx,
    uint32_t&                              out_state,
    bool&                                  out_mixed)
{
    out_state = 0u;
    out_mixed = false;
    if (!has_domain_cell_mapping(mesh) ||
        !mesh_state.domain_cell_states_authoritative ||
        mesh_state.domain_cell_states.size() != mesh->domain_cell_count ||
        facet_idx < 0 ||
        static_cast<size_t>(facet_idx) >= mesh->domain_facet_descs.size())
        return false;

    if (is_source_facet_implicit_domain(mesh)) {
        const size_t cell_idx = static_cast<size_t>(facet_idx);
        if (cell_idx >= mesh_state.domain_cell_states.size())
            return false;
        out_state = mesh_state.domain_cell_states[cell_idx];
        out_mixed = false;
        return true;
    }

    const GpuPaintDomainFacetDesc& facet_desc = mesh->domain_facet_descs[static_cast<size_t>(facet_idx)];
    if (facet_desc.first_cell >= mesh_state.domain_cell_states.size() || facet_desc.cell_count == 0)
        return false;

    const size_t first_cell = facet_desc.first_cell;
    const size_t cell_count = std::min<size_t>(facet_desc.cell_count, mesh_state.domain_cell_states.size() - first_cell);
    if (cell_count == 0)
        return false;

    out_state = mesh_state.domain_cell_states[first_cell];
    for (size_t offset = 1; offset < cell_count; ++offset) {
        if (mesh_state.domain_cell_states[first_cell + offset] != out_state) {
            out_mixed = true;
            break;
        }
    }

    return true;
}

void update_facet_summary_from_domain_cells(
    const GpuPaintMeshResources*          mesh,
    CpuFacetStateMirror::MeshState&       mesh_state,
    int                                   facet_idx)
{
    uint32_t summary_state = 0u;
    bool mixed = false;
    if (!recompute_facet_summary_from_domain_cells(mesh, mesh_state, facet_idx, summary_state, mixed))
        return;

    if (static_cast<size_t>(facet_idx) >= mesh_state.source_facet_states.size())
        mesh_state.source_facet_states.resize(static_cast<size_t>(facet_idx) + 1, 0u);

    mesh_state.source_facet_states[static_cast<size_t>(facet_idx)] = summary_state;
    if (mixed) {
        if (std::find(mesh_state.mixed_facets.begin(), mesh_state.mixed_facets.end(), facet_idx) == mesh_state.mixed_facets.end())
            mesh_state.mixed_facets.emplace_back(facet_idx);
    } else {
        remove_value_local(mesh_state.mixed_facets, facet_idx);
    }
}

bool build_selector_import_cells_for_facet(
    const GpuPaintMeshResources&            mesh,
    const CpuFacetStateMirror::MeshState&   mesh_state,
    int                                     facet_idx,
    uint32_t&                               out_subdivision_level,
    std::vector<TriangleSelector::SourceFacetMicroCellState>& out_cells)
{
    out_subdivision_level = 0u;
    out_cells.clear();

    if (!has_authoritative_domain_cell_states(&mesh, mesh_state) ||
        facet_idx < 0 ||
        static_cast<size_t>(facet_idx) >= mesh.domain_facet_descs.size())
        return false;

    const GpuPaintDomainFacetDesc& facet_desc = mesh.domain_facet_descs[static_cast<size_t>(facet_idx)];
    if (facet_desc.cell_count == 0)
        return false;

    const size_t first_cell = facet_desc.first_cell;
    if (first_cell >= mesh.domain_cell_descs.size() || first_cell >= mesh_state.domain_cell_states.size())
        return false;

    const size_t available_desc_count = mesh.domain_cell_descs.size() - first_cell;
    const size_t available_state_count = mesh_state.domain_cell_states.size() - first_cell;
    const size_t cell_count = std::min<size_t>(facet_desc.cell_count, std::min(available_desc_count, available_state_count));
    if (cell_count != facet_desc.cell_count)
        return false;

    out_subdivision_level = gpu_paint_domain_subdivision_level(facet_desc);
    const uint64_t expected_cell_count = static_cast<uint64_t>(out_subdivision_level) * static_cast<uint64_t>(out_subdivision_level);
    if (expected_cell_count != cell_count)
        return false;

    out_cells.reserve(cell_count);
    for (size_t offset = 0; offset < cell_count; ++offset) {
        const size_t cell_idx = first_cell + offset;
        const GpuPaintDomainCellDesc& cell_desc = mesh.domain_cell_descs[cell_idx];
        if (cell_desc.facet_id != static_cast<uint32_t>(facet_idx))
            return false;

        const GpuPaintDomainCellTriangle triangle = gpu_paint_domain_cell_triangle(facet_desc, cell_desc);
        TriangleSelector::SourceFacetMicroCellState cell_state;
        cell_state.barycentric_center = (triangle.barycentric[0] + triangle.barycentric[1] + triangle.barycentric[2]) / 3.0f;
        cell_state.state = static_cast<EnforcerBlockerType>(mesh_state.domain_cell_states[cell_idx]);
        out_cells.emplace_back(cell_state);
    }

    return true;
}

bool import_domain_cells_to_selector(
    TriangleSelectorGUI&                    selector,
    const GpuPaintMeshResources&            mesh,
    const CpuFacetStateMirror::MeshState&   mesh_state,
    const std::vector<int>&                 dirty_source_facets)
{
    if (is_source_facet_implicit_domain(&mesh)) {
        for (const int facet_idx : dirty_source_facets) {
            if (facet_idx < 0 || static_cast<size_t>(facet_idx) >= mesh_state.domain_cell_states.size())
                return false;
            selector.set_facet(facet_idx, static_cast<EnforcerBlockerType>(mesh_state.domain_cell_states[static_cast<size_t>(facet_idx)]));
        }
        return true;
    }

    std::vector<TriangleSelector::SourceFacetMicroCellImport> imports;
    imports.reserve(dirty_source_facets.size());
    for (const int facet_idx : dirty_source_facets) {
        uint32_t subdivision_level = 0u;
        std::vector<TriangleSelector::SourceFacetMicroCellState> import_cells;
        if (!build_selector_import_cells_for_facet(mesh, mesh_state, facet_idx, subdivision_level, import_cells))
            return false;
        imports.emplace_back(TriangleSelector::SourceFacetMicroCellImport{
            facet_idx, subdivision_level, std::move(import_cells)});
    }

    return selector.import_source_facet_micro_cells_atomic(imports).success;
}

} // namespace

FacetsAnnotation& GLGizmoPainterBase::gpu_paint_target_annotation(ModelVolume& volume) const
{
    return volume.surface_paint_annotation(gpu_paint_annotation_target());
}

const FacetsAnnotation& GLGizmoPainterBase::gpu_paint_target_annotation(const ModelVolume& volume) const
{
    return volume.surface_paint_annotation(gpu_paint_annotation_target());
}

const char* GLGizmoPainterBase::profiling_painter_name(PainterGizmoType painter_type)
{
    switch (painter_type) {
    case PainterGizmoType::FDM_SUPPORTS:     return "fdm_supports";
    case PainterGizmoType::SEAM:             return "seam";
    case PainterGizmoType::MMU_SEGMENTATION: return "mmu_segmentation";
    case PainterGizmoType::FUZZY_SKIN:       return "fuzzy_skin";
    default:                                 return "unknown";
    }
}

const char* GLGizmoPainterBase::profiling_paint_operation_name(TriangleSelector::PaintOpStats::Operation operation)
{
    switch (operation) {
    case TriangleSelector::PaintOpStats::Operation::SelectPatch: return "select_patch";
    case TriangleSelector::PaintOpStats::Operation::SeedFill:    return "seed_fill";
    case TriangleSelector::PaintOpStats::Operation::BucketFill:  return "bucket_fill";
    case TriangleSelector::PaintOpStats::Operation::None:
    default:
        return "none";
    }
}

GLGizmoPainterBase::RenderDataTotals GLGizmoPainterBase::collect_render_data_totals() const
{
    RenderDataTotals totals;
    for (const auto& selector_ptr : m_triangle_selectors) {
        if (!selector_ptr)
            continue;

        const TriangleSelectorGUI::RenderDataStats& stats = selector_ptr->render_data_stats();
        totals.request_total += stats.total_requests;
        totals.paint_changed_request_total += stats.total_paint_changed_requests;
        totals.update_total += stats.total_updates;
    }

    return totals;
}

void GLGizmoPainterBase::ensure_paint_bvh()
{
    if (m_paint_bvh == nullptr || m_paint_bvh->empty())
        rebuild_paint_bvh();
}

// Resource lifecycle bridge:
// Mesh resources hold per-mesh rendering data and the CPU state mirror.
// Stroke resources hold the editing pipeline, transient allocations, and
// authority restoration. Rebuilding on the GUI/GL thread invalidates borrowed
// resource pointers and cancels any live session.
void GLGizmoPainterBase::ensure_gpu_paint_mesh_resources()
{
    if (!m_gpu_paint_config.gpu_first_enabled || !m_gpu_paint_acceleration.available())
        return;

    if (m_gpu_paint_resources_dirty || m_gpu_paint_resources == nullptr || m_gpu_paint_renderer == nullptr || m_cpu_facet_state_mirror == nullptr)
        rebuild_gpu_paint_mesh_resources();
}

void GLGizmoPainterBase::ensure_gpu_paint_stroke_resources()
{
    if (!m_gpu_paint_stroke_config.gpu_stroke_enabled || !m_gpu_paint_acceleration.available())
        return;

    // Unsupported tools demote Authority before changing the selector. The
    // replacement annotation is published at mouse-up; importing any earlier
    // would restore the preceding paint value or interrupt an active edit.
    const bool reseed_from_legacy = m_gpu_paint_phase1_reseed_pending &&
        m_button_down == Button::None && !m_gpu_paint_stroke_session.active &&
        m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle &&
        m_tool_type == ToolType::BRUSH &&
        (m_cursor_type == TriangleSelector::CursorType::CIRCLE ||
         m_cursor_type == TriangleSelector::CursorType::SPHERE ||
         (m_cursor_type == TriangleSelector::HEIGHT_RANGE && gpu_height_range_available()));
    if (reseed_from_legacy) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_legacy_edit_reseed"
                << " result=started source=committed_annotation"
                << " mixed_facet_colors_preserved=1";
        });
    }
    if (reseed_from_legacy || m_gpu_paint_stroke_pipeline == nullptr ||
        m_gpu_paint_stroke_resources.size() != m_triangle_selectors.size())
        rebuild_gpu_paint_stroke_resources();
}

// History can retain a canonical Legacy annotation without a Store. Import
// on the normal conversion wakeup or next edit, never inside serialization.
void GLGizmoPainterBase::resume_gpu_paint_legacy_import_for_edit()
{
    if (m_gpu_paint_legacy_import_deferred_for_history)
        rebuild_gpu_paint_stroke_resources();
}

void GLGizmoPainterBase::release_gpu_paint_mesh_resources()
{
    m_gpu_paint_acceleration.reset();
    release_gpu_paint_stroke_resources();
    m_gpu_paint_history_volume_ids.clear();
    m_gpu_paint_history_mesh_signatures.clear();
    m_gpu_paint_history_project_identity = 0u;
    m_gpu_paint_history_object_id = 0u;
    m_gpu_paint_history_transition_predecessors.clear();
    m_gpu_paint_history_rejected_source = size_t(-1);
    m_gpu_paint_history_rejected_target = size_t(-1);
    m_gpu_paint_history_paint_snapshot_volumes.clear();
    m_gpu_paint_history_reconcile_progress = {};
    m_gpu_paint_history_snapshot_time = 0u;
    m_gpu_paint_history_snapshot_time_valid = false;

    if (m_gpu_paint_renderer != nullptr && m_gpu_paint_resources != nullptr) {
        for (size_t mesh_idx = 0; mesh_idx < m_gpu_paint_resources->mesh_count(); ++mesh_idx) {
            if (GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(static_cast<int>(mesh_idx)))
                m_gpu_paint_renderer->release_mesh_resources(*mesh);
        }
    }

    if (m_gpu_paint_resources != nullptr)
        m_gpu_paint_resources->clear();
    if (m_cpu_facet_state_mirror != nullptr)
        m_cpu_facet_state_mirror->clear();

    m_gpu_paint_resources_dirty = true;
}

void GLGizmoPainterBase::cancel_gpu_paint_entry_imports()
{
    for (auto& task : m_gpu_paint_entry_imports) if (task) task->cancel();
    m_gpu_paint_entry_imports.clear();
    m_gpu_paint_legacy_conversion_attempts.clear();
    m_gpu_paint_imported_snapshot_continuations.clear();
}

void GLGizmoPainterBase::release_gpu_paint_stroke_resources()
{
    if (m_gpu_page_gap_session) m_gpu_page_gap_session->release();
    if (m_gpu_page_fill_session) m_gpu_page_fill_session->release();
    cancel_gpu_paint_idle_cold_history("release");
    cancel_gpu_paint_entry_imports();
    m_gpu_paint_entry_import_failed = false;
    m_gpu_paint_entry_abort_pending = false;
    m_gpu_paint_entry_cpu_fallback = false;
    m_gpu_paint_entry_cpu_meshes.clear();
    m_gpu_paint_entry_page_seed_pending.clear();
    m_gpu_paint_entry_handoff_pending.clear();
    cancel_gpu_paint_page_preparation("resources_released");
    // Invalidate owner-thread heartbeat callbacks before any selector/resource
    // identity they captured can be cleared or replaced. The destructor weak
    // token protects object lifetime; this generation protects one open
    // stroke resource lifetime, including object switches within the same gizmo.
    ++m_gpu_paint_callback_generation;
    if (m_gpu_paint_callback_generation == 0u)
        ++m_gpu_paint_callback_generation;
    // The generation change also cancels an already posted queue callback.
    // Permit the preserved input owner to schedule its replacement after reseed.
    m_gpu_paint_queue_tick = false;
    m_gpu_paint_queue.cancel_wakeup();
    reset_gpu_paint_working_preview_tick();
    m_gpu_paint_finalization_wait_timer.reset();
    m_gpu_paint_finalization_background_wait = false;
    m_gpu_paint_finalization_poll_interval_ms = 1;
    m_gpu_paint_finalization_schedule = {};
    m_gpu_paint_finalization_preview_requested_us = 0u;
    m_gpu_paint_finalization_preview_serial = 0u;
    m_gpu_paint_finalization_preview_refresh_requests = 0u;
    m_gpu_paint_finalization_preview_refresh_suppressed = 0u;
    m_gpu_paint_finalization_tick_queued = false;
    m_gpu_paint_compatibility_publish_queued = false;
    m_gpu_paint_compatibility_publication_only = false;
    m_gpu_paint_history_reconcile_retry_queued = false;
    if (m_gpu_paint_stroke_pipeline != nullptr) {
        for (GpuPaintStrokeMeshResources& mesh : m_gpu_paint_stroke_resources)
            m_gpu_paint_stroke_pipeline->release_mesh_resources(mesh);
        m_gpu_paint_stroke_pipeline->clear_session(m_gpu_paint_stroke_session);
    }

    m_gpu_paint_stroke_resources.clear();
    m_gpu_paint_phase1_reseed_pending = false;
    m_gpu_paint_legacy_import_deferred_for_history = false;
}

TriangleSelector::SourceGeometryMode GLGizmoPainterBase::gpu_paint_selector_source_geometry(
    const ModelVolume& volume) const
{
    const auto& data = gpu_paint_target_annotation(volume).get_data();
    return m_gpu_paint_config.gpu_first_enabled && m_gpu_paint_stroke_config.gpu_stroke_enabled &&
        m_gpu_paint_acceleration.available() &&
        gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) &&
        !data.triangles_to_split.empty() ? TriangleSelector::SourceGeometryMode::DeferredGpuEntry :
                                        TriangleSelector::SourceGeometryMode::Eager;
}

void GLGizmoPainterBase::deserialize_gpu_paint_selector(
    TriangleSelectorGUI& selector, const ModelVolume& volume, EnforcerBlockerType max_ebt)
{
    // Bind the CPU display plan before a selector can allocate its first
    // VBO. MMU palette changes can rebuild selectors without re-entering.
    if (m_cpu_paint_stream_parts) {
        auto* patch = dynamic_cast<TriangleSelectorPatch*>(&selector);
        if (!patch || m_triangle_selectors.size() > m_cpu_paint_stream_parts) {
            abort_gpu_paint_entry(true);
            return;
        }
        patch->set_stream_display(true);
    }
    const auto& data = gpu_paint_target_annotation(volume).get_data();
    m_gpu_paint_entry_max_states[volume.id().id] = max_ebt;
    // Construction and paint capture use the same eligibility predicate.
    // Complete import/publication still proves the exact value before input.
    if (gpu_paint_selector_source_geometry(volume) == TriangleSelector::SourceGeometryMode::DeferredGpuEntry &&
        selector.defer_deserialize(data, max_ebt))
        return;
    if (selector.source_geometry_deferred()) {
        // Invalid/stale entry input must not turn an empty source shell into an
        // unbudgeted synchronous decode or publish it as unpainted geometry.
        abort_gpu_paint_entry(false);
        return;
    }
    selector.deserialize(data, false, max_ebt);
}

void GLGizmoPainterBase::rebuild_gpu_paint_mesh_resources()
{
    if (!m_gpu_paint_acceleration.available())
        return;
    release_gpu_paint_mesh_resources();

    const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const std::vector<const ModelVolume*> volumes = collect_model_part_volumes(mo);
    if (volumes.empty())
        return;

    ensure_paint_bvh();

    if (m_gpu_paint_renderer == nullptr)
        m_gpu_paint_renderer = std::make_unique<GpuPaintRenderer>();
    if (m_gpu_paint_resources == nullptr)
        m_gpu_paint_resources = std::make_unique<GpuPaintPhase0Resources>();
    if (m_cpu_facet_state_mirror == nullptr)
        m_cpu_facet_state_mirror = std::make_unique<CpuFacetStateMirror>();

    m_gpu_paint_resources->resize(volumes.size());
    m_cpu_facet_state_mirror->resize(volumes.size());

    for (size_t mesh_idx = 0; mesh_idx < volumes.size(); ++mesh_idx) {
        GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(static_cast<int>(mesh_idx));
        if (mesh == nullptr)
            continue;

        m_gpu_paint_renderer->init_mesh_resources(
            *mesh,
            static_cast<int>(mesh_idx),
            volumes[mesh_idx]->mesh(),
            m_paint_bvh != nullptr ? m_paint_bvh->mesh_revision(static_cast<int>(mesh_idx)) : 0,
            paint_chunk_tree(static_cast<int>(mesh_idx)));

        if (mesh_idx < m_triangle_selectors.size() &&
            (m_triangle_selectors[mesh_idx]->has_deferred_state() ||
             m_triangle_selectors[mesh_idx]->source_geometry_deferred())) {
            // No coarse colors are manufactured for deferred paint. A missing
            // mirror is explicitly unusable until an exact authority restore
            // or a real CPU consumer establishes its contents.
            auto* mirror = m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_idx));
            mirror->commit_revision = 1u;
            mirror->selector_state_deferred = true;
            mirror->has_mixed_state = true;
            mesh->has_mixed_source_facets = true;
            mesh->enabled_for_mesh = false;
            continue;
        }
        sync_cpu_facet_state_mirror_full(static_cast<int>(mesh_idx));
        if (const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_idx))) {
            update_gpu_paint_mesh_state(static_cast<int>(mesh_idx), *mesh_state);
            sync_gpu_paint_state_full(static_cast<int>(mesh_idx));
        }
    }

    m_gpu_paint_resources_dirty = false;
}

bool GLGizmoPainterBase::restore_gpu_paint_stroke_authority(size_t mesh_idx, bool defer_legacy_import,
    bool* legacy_import_deferred)
{
    if (legacy_import_deferred) *legacy_import_deferred = false;
    if (m_gpu_paint_entry_abort_pending) return false;
    ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const auto volumes = collect_model_part_volumes(mo);
    const auto retire_pending = [&] {
        if (mesh_idx < m_gpu_paint_entry_imports.size() && m_gpu_paint_entry_imports[mesh_idx]) {
            m_gpu_paint_entry_imports[mesh_idx]->cancel();
            m_gpu_paint_entry_imports[mesh_idx].reset();
            m_gpu_paint_entry_import_failed = true;
        }
        return false;
    };
    if (mesh_idx >= volumes.size() || mesh_idx >= m_gpu_paint_stroke_resources.size() ||
        mesh_idx >= m_gpu_paint_entry_imports.size()) return retire_pending();
    GpuPaintMeshResources* render_mesh = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(mesh_idx)) : nullptr;
    // The runtime record above owns only transient GL/working resources.
    // At Authority, restore the exact project-lifetime CPU Store before
    // any display/stroke support query runs. A live project must match its
    // Published annotation token/barrier. Only a registry-empty project
    // reload may start a history-free epoch from a canonical split 0/3
    // annotation. A durable registry proof restores the structural Store
    // without rebuilding its potentially very large derived compatibility
    // projection. Published records need no local projection at all;
    // pending records retain their explicit background obligation. New imports
    // establish Published equivalence before input; identity failures stay Legacy.
    if (!gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) ||
        mo == nullptr || mo->get_model() == nullptr ||
        render_mesh == nullptr || m_cpu_facet_state_mirror == nullptr ||
        m_gpu_paint_stroke_resources[mesh_idx].source_facet_count == 0u ||
        m_gpu_paint_stroke_resources[mesh_idx].source_facet_count >
            std::numeric_limits<uint32_t>::max())
        return retire_pending();

    if (m_gpu_paint_entry_imports[mesh_idx] && m_gpu_paint_entry_imports[mesh_idx]->is_cpu_recovery()) {
        if (legacy_import_deferred) *legacy_import_deferred = true;
        return false;
    }
    if (m_gpu_paint_entry_imports[mesh_idx] && m_gpu_paint_entry_imports[mesh_idx]->is_legacy_conversion() &&
        advance_gpu_paint_legacy_conversion(mesh_idx)) {
        if (legacy_import_deferred) *legacy_import_deferred = true;
        begin_gpu_paint_conversion(true);
        return false;
    }
    ModelVolume* volume = const_cast<ModelVolume*>(volumes[mesh_idx]);
    uint64_t mesh_hash = 0u;
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = gpu_paint_annotation_target();
    key.project_identity = mo->get_model()->id().id;
    key.object_id = mo->id().id;
    key.volume_id = volume->id().id;
    // This is a versioned FNV identity used by the process-local registry,
    // so a TBB block reduction would change its value and break
    // Registry/Store compatibility. Pay
    // the sequential scan once per stroke resource mesh revision and reuse
    // the exact result for all stroke/render admissions below.
    const auto& prior = m_gpu_paint_stroke_resources[mesh_idx];
    const bool cached_key = prior.authority_mesh_hash_valid &&
        prior.authority_mesh_identity == volume->mesh_ptr() &&
        prior.authority_mesh_hash_volume_id == key.volume_id &&
        prior.authority_mesh_hash_mesh_revision == prior.mesh_revision;
    mesh_hash = cached_key ? prior.authority_mesh_hash : 0u;
    const bool key_ready = cached_key || gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), mesh_hash);
    key.mesh_hash = mesh_hash;
    GpuPaintStrokeMeshResources& stroke_resources =
        m_gpu_paint_stroke_resources[mesh_idx];
    gpu_paint_log_memory_snapshot(render_mesh, &stroke_resources,
        "entry_import_before");
    stroke_resources.authority_mesh_hash_valid =
        key_ready && mesh_hash != 0u;
    stroke_resources.authority_mesh_hash =
        stroke_resources.authority_mesh_hash_valid ? mesh_hash : 0u;
    stroke_resources.authority_mesh_hash_volume_id =
        stroke_resources.authority_mesh_hash_valid ? key.volume_id : 0u;
    stroke_resources.authority_mesh_hash_mesh_revision =
        stroke_resources.authority_mesh_hash_valid ?
            stroke_resources.mesh_revision : 0u;
    stroke_resources.authority_mesh_identity =
        stroke_resources.authority_mesh_hash_valid ?
            volume->mesh_ptr() :
            std::shared_ptr<const TriangleMesh>{};
    stroke_resources.model_annotation_timestamp =
        gpu_paint_target_annotation(*volume).timestamp();
    stroke_resources.authority_annotation_token_valid = false;
    stroke_resources.authority_annotation_token = 0u;
    stroke_resources.authority_annotation_token_volume_id = 0u;
    stroke_resources.authority_annotation_token_commit_revision = 0u;
    uint64_t legacy_original_token = 0u;
    if (key_ready && gpu_paint_authority_project_registry(key.annotation_target).legacy_conversion_original_token(key, volume->mesh_ptr()) != 0u &&
        gpu_paint_authority_annotation_token(gpu_paint_target_annotation(*volume).get_data(), legacy_original_token) &&
        gpu_paint_authority_project_registry(key.annotation_target).legacy_conversion_original_active(
            key, volume->mesh_ptr(), legacy_original_token)) {
        // Only the exact conversion Undo receipt authorizes this CPU value.
        // The normal rebuild has retired all GPU views; finish_entry_selector
        // still admits and constructs its private CPU candidate under the cap.
        if (m_gpu_paint_entry_imports[mesh_idx]) m_gpu_paint_entry_imports[mesh_idx]->cancel();
        m_gpu_paint_entry_imports[mesh_idx].reset();
        m_gpu_paint_imported_snapshot_continuations.erase(key.volume_id);
        if (mesh_idx < m_gpu_paint_entry_page_seed_pending.size()) m_gpu_paint_entry_page_seed_pending[mesh_idx] = false;
        if (mesh_idx < m_gpu_paint_entry_handoff_pending.size()) m_gpu_paint_entry_handoff_pending[mesh_idx] = false;
        return false;
    }
    GpuPaintAuthorityRuntimeRestoreRequest restore_request;
    restore_request.rollout_stage =
        gpu_paint_requested_hierarchy_rollout_stage();
    restore_request.key = key;
    restore_request.facet_count = static_cast<uint32_t>(
        m_gpu_paint_stroke_resources[mesh_idx].source_facet_count);
    restore_request.new_epoch_revision.mesh_revision =
        m_gpu_paint_stroke_resources[mesh_idx].mesh_revision;
    restore_request.new_epoch_revision.domain_revision =
        m_gpu_paint_stroke_resources[mesh_idx].domain_revision;
    const CpuFacetStateMirror::MeshState* mirror_before_restore =
        m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_idx));
    restore_request.new_epoch_revision.commit_revision =
        mirror_before_restore != nullptr ?
            mirror_before_restore->commit_revision : 0u;
    restore_request.structural_node_budget =
        gpu_paint_sparse_hierarchy_node_budget();
    restore_request.compatibility_budget =
        gpu_paint_hierarchy_compatibility_default_budget();
    restore_request.defer_legacy_import = defer_legacy_import;
    restore_request.prepare_import_async = true;
    restore_request.import_refresh_host_budget = true;
    for (size_t preceding = 0; preceding < mesh_idx; ++preceding) {
        const auto* previous_mesh = m_gpu_paint_resources->mesh(int(preceding));
        if (previous_mesh && previous_mesh->paged_store_residency &&
            previous_mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending)
            restore_request.import_worker_start_allowed = false;
    }
    const auto max_state = m_gpu_paint_entry_max_states.find(key.volume_id);
    restore_request.import_max_state = max_state != m_gpu_paint_entry_max_states.end() ?
        uint32_t(max_state->second) : uint32_t(EnforcerBlockerType::ExtruderMax);
    restore_request.entry_import = m_gpu_paint_entry_imports[mesh_idx];
    if (!restore_request.entry_import) {
        const auto device_budget = gpu_paint_query_memory_budget(0u);
        // Entry preparation reserves a new GPU working window. Its admission
        // must use device-only headroom; the combined host/GPU intersection is
        // a separate budget for residency and can be much smaller under RAM
        // pressure even when the device has room for the new Page.
        if (device_budget.telemetry.compute_supported)
            restore_request.import_gpu_headroom_bytes = device_budget.gpu_limit_bytes;
        // Every paint channel needs a published empty origin before its first
        // Page stroke. Scene Undo restores that exact annotation; an implicit
        // Page bootstrap alone has no checkpoint proof for subsequent reentry.
        restore_request.allow_empty_annotation_import = device_budget.telemetry.compute_supported &&
            m_gpu_paint_config.gpu_first_enabled && m_gpu_paint_stroke_config.gpu_stroke_enabled;
        gpu_paint_log_memory_budget(device_budget, "entry_import");
    }
    if (volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash ==
            key.mesh_hash)
        restore_request.inherited_legacy_baseline =
            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data;

    auto* plater = wxGetApp().plater();
    restore_request.application_snapshot_time = plater ? plater->get_active_snapshot_time() : 0u;
    auto pending_snapshot = m_gpu_paint_imported_snapshot_continuations.find(key.volume_id);
    if (pending_snapshot != m_gpu_paint_imported_snapshot_continuations.end() &&
        !gpu_paint_imported_snapshot_context_current(pending_snapshot->second)) {
        m_gpu_paint_imported_snapshot_continuations.erase(pending_snapshot);
        pending_snapshot = m_gpu_paint_imported_snapshot_continuations.end();
    }
    if (pending_snapshot == m_gpu_paint_imported_snapshot_continuations.end() && key_ready && plater) {
        GpuPaintApplicationHistoryNavigation navigation;
        std::shared_ptr<GpuPaintCanonicalStoreOwner> seed;
        uint64_t target_token = 0u;
        if (plater->gpu_paint_imported_snapshot_navigation(key.project_identity, key.object_id, key.volume_id,
                navigation, seed) && gpu_paint_authority_annotation_token(gpu_paint_target_annotation(*volume).get_data(), target_token)) {
            std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> context;
            GpuPaintAuthorityProjectReport report;
            const auto captured = gpu_paint_authority_project_registry(gpu_paint_annotation_target()).capture_imported_snapshot_navigation(
                key, restore_request.facet_count, restore_request.new_epoch_revision.mesh_revision,
                restore_request.new_epoch_revision.domain_revision, seed, navigation,
                restore_request.application_snapshot_time, target_token, gpu_paint_target_annotation(*volume).timestamp(), context, report);
            if (captured == GpuPaintAuthorityProjectStatus::Ready && context) {
                GpuPaintImportedSnapshotContinuation pending;
                pending.context = std::move(context); pending.mesh = volume->mesh_ptr();
                pending.project = key.project_identity; pending.object = key.object_id; pending.volume = key.volume_id;
                pending.generation = m_gpu_paint_callback_generation;
                pending_snapshot = m_gpu_paint_imported_snapshot_continuations.emplace(key.volume_id, std::move(pending)).first;
            }
        }
    }
    if (pending_snapshot != m_gpu_paint_imported_snapshot_continuations.end())
        restore_request.imported_snapshot_navigation = pending_snapshot->second.context;
    GpuPaintAuthorityRuntimeRestoreCandidate restore_candidate;
    GpuPaintAuthorityRuntimeRestoreReport restore_report;
    const GpuPaintAuthorityRuntimeRestoreStatus restore_status =
        key_ready ? gpu_paint_prepare_authority_runtime_restore(
            gpu_paint_authority_project_registry(gpu_paint_annotation_target()), volume->mesh(),
            gpu_paint_target_annotation(*volume), restore_request,
            restore_candidate, restore_report) :
            GpuPaintAuthorityRuntimeRestoreStatus::InvalidInput;
    gpu_paint_log_memory_snapshot(render_mesh, &stroke_resources,
        "entry_import_after_restore");
    if (legacy_import_deferred)
        *legacy_import_deferred = restore_report.legacy_import_deferred;
    if (restore_status == GpuPaintAuthorityRuntimeRestoreStatus::DeferredImport) {
        m_gpu_paint_entry_imports[mesh_idx] = std::move(restore_candidate.entry_import);
        begin_gpu_paint_conversion(true);
        return false; // Timer owns continuation; never rebuild all mesh resources.
    }
    if (restore_status == GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected &&
        restore_report.import_failure == GpuPaintEntryFailure::UnsupportedTopology &&
        restore_report.durable_status == GpuPaintAuthorityProjectStatus::NotApplicable &&
        !restore_request.imported_snapshot_navigation &&
        advance_gpu_paint_legacy_conversion(mesh_idx, true)) {
        if (legacy_import_deferred) *legacy_import_deferred = true;
        begin_gpu_paint_conversion(true);
        return false;
    }
    if (restore_candidate.ready || (restore_status != GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable &&
        restore_status != GpuPaintAuthorityRuntimeRestoreStatus::DeferredCompatibility))
        m_gpu_paint_imported_snapshot_continuations.erase(key.volume_id);
    const bool had_entry_task = m_gpu_paint_entry_imports[mesh_idx] != nullptr;
    m_gpu_paint_entry_imports[mesh_idx].reset();
    if (restore_status == GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected ||
        restore_status == GpuPaintAuthorityRuntimeRestoreStatus::AllocationFailure ||
        (had_entry_task && !restore_candidate.ready))
        m_gpu_paint_entry_import_failed = true;
    // Only a failed NEW import may consider a separately budgeted CPU route.
    // A history/registry/identity failure must never discard the retained epoch.
    const bool fallback_candidate =
        !restore_request.imported_snapshot_navigation &&
        restore_status == GpuPaintAuthorityRuntimeRestoreStatus::ImportRejected &&
        restore_report.durable_status == GpuPaintAuthorityProjectStatus::NotApplicable &&
        (restore_report.import_failure == GpuPaintEntryFailure::UnsupportedTopology ||
         restore_report.import_status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    if (!fallback_candidate &&
        restore_status != GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
        restore_status != GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported &&
        restore_status != GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable &&
        restore_status != GpuPaintAuthorityRuntimeRestoreStatus::DeferredCompatibility) {
        // Preserve the actual import failure before rollback drops the worker
        // report. A user cancellation or a successful CPU retry is not an error.
        if (!m_gpu_paint_entry_abort_pending) {
            try {
                BOOST_LOG_TRIVIAL(warning) << "phase=paint_entry_restore result=rejected mesh_idx=" << mesh_idx
                    << " status=" << gpu_paint_authority_runtime_restore_status_name(restore_status)
                    << " import_status=" << gpu_paint_authority_reload_import_status_name(restore_report.import_status)
                    << " import_failure=" << gpu_paint_entry_failure_name(restore_report.import_failure);
            } catch (...) {} // Diagnostics must never interfere with rollback.
        }
        using Status = GpuPaintAuthorityRuntimeRestoreStatus;
        switch (restore_status) {
        case Status::HistoryNoMatch:
        case Status::HistoryAmbiguous:
        case Status::HistoryRejected:
        case Status::DurableStoreRejected:
            abort_gpu_paint_entry(PaintEntryIssue::History);
            break;
        case Status::AllocationFailure:
            abort_gpu_paint_entry(PaintEntryIssue::ResourceLimit);
            break;
        default:
            abort_gpu_paint_entry(PaintEntryIssue::Unverified);
            break;
        }
    }
    bool deferred_selector_admitted = false;
    const bool runtime_restore_deferred =
        restore_status == GpuPaintAuthorityRuntimeRestoreStatus::
            DeferredCompatibility;
    if (restore_report.legacy_import_deferred)
        m_gpu_paint_legacy_import_deferred_for_history = true;
    if (runtime_restore_deferred) {
        // A detached producer still owns the exact per-mesh compatibility
        // lane. Keep the project registry, canonical Store and legacy
        // annotation untouched and retry stroke setup from the normal render
        // heartbeat. Pending work must never be reported as Legacy or
        // trigger a second whole-model producer on the GUI thread.
        stroke_resources.hierarchy_compatibility_lane_wait =
            std::move(restore_candidate.compatibility_lane_wait);
        if (stroke_resources.hierarchy_compatibility_lane_wait.valid()) {
            m_gpu_paint_history_reconcile_retry_pending = true;
            m_schedule_update = true;
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
        }
    }
    SurfacePaintSparseHierarchy empty_restore_shadow;
    bool runtime_ready = restore_candidate.ready &&
        (restore_status ==
             GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable ||
         restore_status ==
             GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported);
    bool renderer_staged = false;
    bool handoff_reuse_pending = false;
    const bool imported_new_epoch =
        runtime_ready && restore_candidate.imported_new_epoch;
    const bool runtime_page = runtime_ready && restore_candidate.page_owner &&
        restore_candidate.page_baseline.valid();
    if (runtime_page) {
        auto& stroke = m_gpu_paint_stroke_resources[mesh_idx];
        const auto& baseline = restore_candidate.page_baseline;
        const auto owner = restore_candidate.page_owner;
        if (restore_candidate.page_history_preflight.armed()) {
            // The loaded Model annotation and private Registry already name the
            // exact published target. Commit only the owner's guarded cursor,
            // then install its no-throw Registry value before staging display.
            GpuPaintCanonicalStoreShadowReport apply_report;
            const auto apply_status = owner->commit_history_transition(
                restore_candidate.page_history_preflight, apply_report);
            if ((apply_status != GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
                 apply_status != GpuPaintCanonicalStoreShadowStatus::NoChange) ||
                !restore_candidate.private_registry) {
                abort_gpu_paint_entry(PaintEntryIssue::History); return false;
            }
            gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
                *restore_candidate.private_registry);
        }
        const auto current_page = owner->current();
        const bool trusted_origin = current_page &&
            ((current_page->kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage && !baseline.receipt) ||
             (current_page->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
              baseline.cpu_store_fallback_available && baseline.compatibility_identity_available));
        if ((!owner->page_authority_active() && !trusted_origin) || owner->page_authority_circuit_broken() ||
            !page_baseline_exact_match(owner->current_page_baseline(), baseline) ||
            baseline.default_state != SurfacePaintState::Unpainted) {
            abort_gpu_paint_entry(PaintEntryIssue::History); return false;
        }
        auto* mirror = m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_idx));
        if (!mirror) { abort_gpu_paint_entry(false); return false; }
        mirror->commit_revision = baseline.revision.commit_revision;
        mirror->selector_state_deferred = true; mirror->has_mixed_state = true;
        stroke.authority_baseline_initialized = false;
        render_mesh->enabled_for_mesh = true;
        deferred_selector_admitted = true;
        handoff_reuse_pending = !restore_report.history_reconciled && m_gpu_paint_entry_conversion_active &&
            gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation &&
            gpu_paint_compact_entry_transfer_matches(
                m_parent, *mo->get_model(), *mo, *volume, key.mesh_hash);
        if (mesh_idx < m_gpu_paint_entry_handoff_pending.size())
            m_gpu_paint_entry_handoff_pending[mesh_idx] = handoff_reuse_pending;
        if (!handoff_reuse_pending) {
            // The seed carries only the retained authority owner. It has no GL
            // backing and is replaced by a private Page derivative. Entry is
            // still behind its conversion barrier until that derivative is Ready.
            try {
                auto seed = std::make_shared<GpuPaintPagedStoreResidency>();
                seed->inherit_canonical_store_shadow_owner(owner);
                render_mesh->paged_store_residency = std::move(seed);
                const auto status = m_gpu_paint_stroke_pipeline->stage_or_poll_page_authority_residency(
                    *render_mesh, stroke, baseline, baseline.revision,
                    render_mesh->page_authority_residency_pending, false);
                renderer_staged = status != GpuPaintPageResidencyTransitionStatus::Rejected;
                if (renderer_staged && render_mesh->page_authority_residency_pending)
                    render_mesh->paged_store_residency = std::move(render_mesh->page_authority_residency_pending);
            } catch (...) { renderer_staged = false; }
            if (!renderer_staged) { abort_gpu_paint_entry(PaintEntryIssue::Display); return false; }
        }
        if (restore_report.published_registry_proof) {
            // Durable re-entry has already reconciled the exact Model target,
            // retained Page owner and Published Registry. A preceding terminal
            // close for this same owner no longer owns an unfulfilled value.
            if (Plater* plater = wxTheApp ? wxGetApp().plater() : nullptr) {
                const GpuPaintPageCompatibilityApplicationScope scope {key, owner, baseline,
                    volume->mesh_ptr(), gpu_paint_target_annotation(*volume).timestamp(),
                    plater->get_active_snapshot_time()};
                (void)gpu_paint_retire_fulfilled_page_compatibility(scope, restore_report.annotation_token);
            }
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_runtime_restore result=retained_page"
                << " volume_id=" << key.volume_id << " commit_revision=" << baseline.revision.commit_revision
                << " history_size=" << owner->history_size() << " history_cursor=" << owner->history_cursor()
                << " handoff_reused=" << handoff_reuse_pending
                << " history_reconciled=" << restore_report.history_reconciled << " cpu_store_created=0";
        });
    } else if (runtime_ready) {
        GpuPaintStrokeMeshResources& stroke =
            m_gpu_paint_stroke_resources[mesh_idx];
        static_assert(std::is_nothrow_move_assignable<
                          GpuPaintSparseHierarchyStoreOwner>::value,
                      "Authority Store install must not allocate");
        static_assert(std::is_nothrow_move_assignable<
                          SurfacePaintSparseHierarchy>::value,
                      "Empty Authority Shadow reset must not allocate");
        static_assert(std::is_nothrow_move_assignable<
                          GpuPaintHierarchyCompatibilityOwner>::value,
                      "Compatibility owner install must not allocate");
        stroke.sparse_hierarchy_store =
            std::move(restore_candidate.store);
        // A Published durable restore intentionally leaves its local
        // compatibility owner empty. The registry proof in this report,
        // not presence of a local conversion cache, admits lazy reentry.
        deferred_selector_admitted = restore_report.published_registry_proof &&
            stroke.sparse_hierarchy_store.store.hierarchy().default_state() == SurfacePaintState::Unpainted;
        stroke.hierarchy_compatibility =
            std::move(restore_candidate.compatibility);
        if (stroke.sparse_hierarchy_store.store.hierarchy()
                .default_state() == SurfacePaintState::Inherited) {
            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data =
                std::move(
                    restore_candidate.inherited_legacy_baseline);
            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash =
                key.mesh_hash;
        } else {
            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data.reset();
            volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).mesh_hash = 0u;
        }
        // The canonical Store already owns an immutable shared hierarchy.
        // Do not duplicate every retained structural node into the obsolete W1
        // mirror on interface entry. Renderer staging below reads the
        // Store directly, and pointer-down acquires hierarchy_shared() in
        // O(1). History navigation may construct a private shadow later
        // when it actually needs a reversible candidate.
        stroke.authority_baseline =
            std::move(empty_restore_shadow);
        stroke.authority_baseline_initialized = false;
        const SurfacePaintRevision& revision =
            stroke.sparse_hierarchy_store.store.revision();
        stroke.authority_baseline_mesh_revision = 0u;
        stroke.authority_baseline_domain_revision = 0u;
        stroke.authority_baseline_commit_revision = 0u;
        stroke.authority_baseline_logical_hash = 0u;
        if (CpuFacetStateMirror::MeshState* mirror =
                m_cpu_facet_state_mirror->mesh(
                    static_cast<int>(mesh_idx)))
            mirror->commit_revision = revision.commit_revision;
        if (restore_candidate.private_registry != nullptr) {
            static_assert(std::is_nothrow_swappable<
                              GpuPaintAuthorityProjectRegistry>::value,
                          "Reload registry install must not allocate");
            gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(
                *restore_candidate.private_registry);
        }
        render_mesh->enabled_for_mesh = true;
        // Keep the exact Scene Page owner in its transfer until the entry
        // coordinator installs its editing revision and history together.
        // Building another Store-derived residency here duplicates the Page
        // image and starts a disposable archive worker during reentry.
        handoff_reuse_pending = deferred_selector_admitted &&
            m_gpu_paint_entry_conversion_active &&
            gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation &&
            gpu_paint_compact_entry_transfer_matches(
                m_parent, *mo->get_model(), *mo, *volume, key.mesh_hash);
        if (mesh_idx < m_gpu_paint_entry_handoff_pending.size())
            m_gpu_paint_entry_handoff_pending[mesh_idx] = handoff_reuse_pending;
        if (!handoff_reuse_pending) {
            try {
                renderer_staged = m_gpu_paint_stroke_pipeline->
                    stage_persistent_hierarchy_preview(
                        *render_mesh, stroke, revision.commit_revision);
            } catch (...) {
                // Display preparation cannot invalidate the exact CPU value.
                renderer_staged = false;
            }
        }
    }
    if (restore_report.annotation_token != 0u) {
        const CpuFacetStateMirror::MeshState* mirror_after_restore =
            m_cpu_facet_state_mirror->mesh(static_cast<int>(mesh_idx));
        stroke_resources.authority_annotation_token_valid =
            mirror_after_restore != nullptr;
        stroke_resources.authority_annotation_token =
            mirror_after_restore != nullptr ?
                restore_report.annotation_token : 0u;
        stroke_resources.authority_annotation_token_volume_id =
            mirror_after_restore != nullptr ? key.volume_id : 0u;
        stroke_resources.authority_annotation_token_commit_revision =
            mirror_after_restore != nullptr ?
                mirror_after_restore->commit_revision : 0u;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_hierarchy_authority_runtime_restore"
            << " mesh_idx=" << mesh_idx
            << " volume_id=" << key.volume_id
            << " result=" << (runtime_ready ?
                (imported_new_epoch ? "imported" : "durable") :
                (runtime_restore_deferred ? "deferred" : "legacy"))
            << " status="
            << gpu_paint_authority_runtime_restore_status_name(
                   restore_status)
            << " core_status="
            << surface_paint_authority_obligation_status_name(
                   restore_report.core_status)
            << " annotation_imported="
            << PaintProfiling::bool_flag(imported_new_epoch)
            << " imported_snapshot_reseeded=" << PaintProfiling::bool_flag(restore_report.imported_snapshot_reseeded)
            << " legacy_import_deferred="
            << PaintProfiling::bool_flag(restore_report.legacy_import_deferred)
            << " annotation_unchanged="
            << PaintProfiling::bool_flag(
                   restore_report.annotation_unchanged)
            << " compatibility_status="
            << gpu_paint_hierarchy_compatibility_status_name(
                   restore_report.compatibility_status)
            << " durable_status="
            << static_cast<uint32_t>(restore_report.durable_status)
            << " import_status="
            << gpu_paint_authority_reload_import_status_name(
                   restore_report.import_status)
            << " import_failure=" << gpu_paint_entry_failure_name(restore_report.import_failure)
            << " compatibility_deferred="
            << PaintProfiling::bool_flag(
                   restore_report.compatibility_deferred)
            << " published_registry_proof="
            << PaintProfiling::bool_flag(
                   restore_report.published_registry_proof)
            << " published_revision_reused="
            << PaintProfiling::bool_flag(
                   runtime_ready &&
                   restore_report.published_registry_proof)
            << " compatibility_rebuild_skipped="
            << PaintProfiling::bool_flag(
                   runtime_ready &&
                   restore_report.published_registry_proof)
            << " persistence_mode=legacy_annotation_only"
            << " inherited_baseline_retained="
            << PaintProfiling::bool_flag(
                   volume->gpu_paint_legacy_baseline(gpu_paint_annotation_target()).data != nullptr)
            << " legacy_semantic_verified="
            << PaintProfiling::bool_flag(
                   restore_report.legacy_semantic_equivalence_verified)
            << " legacy_topology_normalized="
            << PaintProfiling::bool_flag(
                   restore_report.legacy_topology_normalized)
            << " legacy_exact_value_validated="
            << PaintProfiling::bool_flag(
                   restore_report.legacy_exact_value_validated)
            << " legacy_source_nodes="
            << restore_report.legacy_source_node_count
            << " legacy_preflight_failure="
            << paint_domain_preflight_failure_name(
                   restore_report.legacy_preflight_failure)
            << " exact_legacy_bootstrap="
            << PaintProfiling::bool_flag(
                   restore_report.exact_legacy_bootstrap)
            << " renderer_staged="
            << PaintProfiling::bool_flag(renderer_staged)
            << " bootstrap_residency_deferred="
            << PaintProfiling::bool_flag(handoff_reuse_pending)
            << " restore_shadow_copy_bytes=0"
            << " support_gate_not_yet_evaluated=1";
    });

    if (runtime_ready && !renderer_staged && !handoff_reuse_pending)
        m_gpu_paint_entry_import_failed = true;
    if (mesh_idx < m_gpu_paint_entry_page_seed_pending.size())
        m_gpu_paint_entry_page_seed_pending[mesh_idx] = imported_new_epoch && renderer_staged;
    gpu_paint_log_memory_snapshot(render_mesh, &stroke_resources,
        "entry_import_after_install");
    return deferred_selector_admitted && (renderer_staged || handoff_reuse_pending);
}

// This is an additional guard on the existing CPU recovery path. A failed
// history or identity check must never become an invitation to decode Model.
bool GLGizmoPainterBase::gpu_paint_cpu_entry_admitted(const Model& model) const try
{
    auto activity = gpu_paint_input_activity();
    // The entry dialog itself owns the input barrier during this check.
    // Keep every other pending operation, including a close, blocking.
    if (m_gpu_paint_entry_conversion_active) activity.conversion_pending = false;
    if (!activity.can_begin() || m_paint_stroke_active || m_gpu_paint_queue.capturing ||
        m_gpu_paint_entry_abort_pending || m_gpu_paint_page_legacy_materialization_required ||
        m_gpu_paint_scene_handoff_requested || gpu_paint_scene_handoff_pending() ||
        gpu_paint_project_page_state(model.id().id) != GpuPaintProjectPageState::NotRequired ||
        gpu_paint_compatibility_close_required())
        return false;

    GpuPaintLegacyAnnotationConsumerReport report;
    const bool verified = gpu_paint_verify_projection_owners(model, report) &&
        gpu_paint_valid_model_projection(model);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_cpu_entry_check result=" << (verified ? "verified" : "rejected")
            << " stage=" << report.stage << " target=" << unsigned(report.annotation_target)
            << " checked_targets=" << report.checked_targets << " authority_tokens=" << report.authority_tokens;
    });
    return verified;
} catch (const std::bad_alloc&) {
    return false;
}

namespace {
// A fresh Page entry borrows positions, indices and normals for its provisional
// body. Keep those intact while the CPU selector is being prepared. Neither
// the Page stroke nor the provisional body borrows the three edit buffers.
uint64_t retire_cpu_entry_edit_buffers(GLCanvas3D& canvas, const GpuPaintStrokeMeshResources& stroke,
    GpuPaintMeshResources& mesh)
{
    if (!gpu_paint_page_borrowed_geometry_matches(stroke, mesh) ||
        mesh.paged_store_residency || mesh.page_authority_residency_pending ||
        mesh.sparse_domain.resident || mesh.sparse_domain.borrowed_root_state_buffer ||
        stroke.sparse_domain.resident || stroke.sparse_domain.root_state_buffer ||
        !mesh.facet_state_tbo_buffer || !mesh.domain_cell_state_tbo_buffer ||
        !canvas.make_current_for_postinit())
        return 0u;

    const uint64_t bytes = mesh.source_chunk_facet_bytes +
        (mesh.uploaded_facet_states.size() + mesh.uploaded_domain_cell_states.size()) * sizeof(uint32_t);
    const GLuint textures[] = {mesh.facet_state_tbo_texture, mesh.domain_cell_state_tbo_texture,
                               mesh.source_chunk_facet_texture};
    const GLuint buffers[] = {mesh.facet_state_tbo_buffer, mesh.domain_cell_state_tbo_buffer,
                              mesh.source_chunk_facet_buffer};
    paint_compute::DeleteTextures(3, textures);
    paint_compute::DeleteBuffers(3, buffers);
    mesh.facet_state_tbo_texture = mesh.facet_state_tbo_buffer = 0u;
    mesh.domain_cell_state_tbo_texture = mesh.domain_cell_state_tbo_buffer = 0u;
    mesh.source_chunk_facet_texture = mesh.source_chunk_facet_buffer = 0u;
    mesh.source_chunk_facet_bytes = 0u;
    mesh.source_chunk_projection_signature = 0u;
    mesh.source_chunk_screen_bounds.clear();
    mesh.full_state_upload_required = true;
    return bytes;
}
} // namespace

void GLGizmoPainterBase::finish_gpu_paint_entry_selector(size_t mesh_idx, bool admitted)
{
    auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(int(mesh_idx)) : nullptr;
    if (!mirror || !mirror->selector_state_deferred || admitted || m_gpu_paint_entry_abort_pending ||
        m_gpu_paint_history_reconcile_retry_pending) return;
    const auto* stroke = gpu_paint_stroke_mesh(int(mesh_idx));
    // A restored/imported Store or Page owns history. A failed derived display
    // must not demote that authority into an independently edited CPU selector.
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(mesh_idx)) : nullptr;
    const auto page_owner = render && render->paged_store_residency ?
        render->paged_store_residency->canonical_store_owner() : nullptr;
    const bool page_handoff = mesh_idx < m_gpu_paint_entry_handoff_pending.size() &&
        m_gpu_paint_entry_handoff_pending[mesh_idx];
    if ((stroke && stroke->sparse_hierarchy_store.initialized) ||
        retained_page_owner(page_owner) || page_handoff) {
        abort_gpu_paint_entry(PaintEntryIssue::Display); return;
    }
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const auto volumes = collect_model_part_volumes(object);
    if (mesh_idx >= volumes.size() || mesh_idx >= m_triangle_selectors.size() || !m_triangle_selectors[mesh_idx]) {
        abort_gpu_paint_entry(PaintEntryIssue::Unverified); return;
    }
    const auto& volume = *volumes[mesh_idx];
    const auto& data = gpu_paint_target_annotation(volume).get_data();
    std::shared_ptr<TriangleSelector> original_selector;
    auto* plater = wxGetApp().plater();
    if (!plater || !object || object->get_model() != &plater->model() || !stroke || !stroke->authority_mesh_hash_valid) {
        abort_gpu_paint_entry(PaintEntryIssue::Unverified);
        return;
    }
    {
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = gpu_paint_annotation_target(); key.project_identity = object->get_model()->id().id;
        key.object_id = object->id().id; key.volume_id = volume.id().id; key.mesh_hash = stroke->authority_mesh_hash;
        auto& registry = gpu_paint_authority_project_registry(key.annotation_target);
        uint64_t actual = 0u;
        const auto task = mesh_idx < m_gpu_paint_entry_imports.size() ? m_gpu_paint_entry_imports[mesh_idx] : nullptr;
        if (task && task->is_cpu_recovery()) {
            const SurfacePaintRevision revision{stroke->mesh_revision, stroke->domain_revision, mirror->commit_revision, 0u};
            if (!task->matches(key, revision, gpu_paint_target_annotation(volume).timestamp())) task->cancel();
            if (!task->advance(data)) return;
        }
        // Do not rescan the Model on every worker poll. Verify before starting
        // CPU preparation and again before accepting its asynchronous result.
        if (!gpu_paint_cpu_entry_admitted(plater->model())) {
            abort_gpu_paint_entry(PaintEntryIssue::Unverified);
            return;
        }
        if (task && task->is_cpu_recovery()) {
            original_selector = task->take_cpu_selector();
            m_gpu_paint_entry_imports[mesh_idx].reset();
            if (!original_selector) { abort_gpu_paint_entry(PaintEntryIssue::Unverified); return; }
        }
        if (!original_selector && registry.legacy_conversion_original_token(key, volume.mesh_ptr()) != 0u &&
            gpu_paint_authority_annotation_token(data, actual))
            original_selector = registry.take_legacy_conversion_original_selector(key, volume.mesh_ptr(), actual);
    }
    const bool can_stream = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[mesh_idx].get()) != nullptr;
    const auto sample_plan = [&](uint64_t gpu_headroom) {
        gpu_paint_refresh_host_memory_budget("cpu_entry_recovery", 0u);
        return gpu_paint_plan_entry_fallback(surface_paint_query_host_memory(),
            surface_paint_host_memory().stats(), volume.mesh().facets_count(), volume.mesh().its.vertices.size(),
            data.bitstream.size() / 4u, gpu_headroom, true, can_stream);
    };
    const auto device = gpu_paint_query_memory_budget(0u);
    gpu_paint_log_memory_budget(device, "cpu_entry_recovery");
    const uint64_t initial_headroom = device.telemetry.compute_supported ? device.gpu_limit_bytes : UINT64_MAX;
    uint64_t fallback_gpu_headroom = initial_headroom;
    auto plan = sample_plan(fallback_gpu_headroom);
    uint64_t retired_bytes = 0u;
    if (!original_selector && plan.host_admitted && !plan.gpu_admitted &&
        device.telemetry.gpu_available_valid && m_gpu_paint_entry_import_failed &&
        m_gpu_paint_entry_transaction && !m_gpu_paint_page_history_navigation_pending &&
        !m_gpu_paint_stroke_session.active && volumes.size() == 1u && render) {
        retired_bytes = retire_cpu_entry_edit_buffers(m_parent, *stroke, *render);
        if (retired_bytes) {
            // Deletion is asynchronous. Only an actual observation from the
            // same provider can increase headroom, never the logical byte count.
            const auto after = gpu_paint_query_memory_budget(0u);
            gpu_paint_log_memory_budget(after, "cpu_entry_after_reclaim");
            if (after.telemetry.compute_supported && after.telemetry.gpu_available_valid &&
                after.telemetry.source == device.telemetry.source)
                fallback_gpu_headroom = after.gpu_limit_bytes;
            plan = sample_plan(fallback_gpu_headroom);
        }
    }
    // An existing selector already owns its host reservation. Installation
    // revalidates the lease; the display still needs fresh device admission.
    const bool fallback_admitted = original_selector ? plan.gpu_admitted : plan.admitted;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_entry_fallback result=" << (fallback_admitted ? "admitted" : "blocked")
            << " mesh_idx=" << mesh_idx << " target=" << unsigned(gpu_paint_annotation_target())
            << " host_peak_bound=" << plan.host_bytes << " gpu_bound=" << plan.gpu_bytes
            << " host_admitted=" << plan.host_admitted << " host_reserved=" << bool(original_selector)
            << " gpu_admitted=" << plan.gpu_admitted << " stream_display=" << plan.stream_display
            << " initial_gpu_headroom=" << initial_headroom << " gpu_headroom=" << fallback_gpu_headroom
            << " retired_edit_bytes=" << retired_bytes << " driver_release_unmeasured=1"
            << " annotation_unchanged=1 history_mutated=0 auto_retry=0";
    });
    if (!fallback_admitted) {
        try {
            BOOST_LOG_TRIVIAL(warning) << "phase=paint_entry_cpu_fallback result=blocked mesh_idx=" << mesh_idx
                << " host_peak_bound=" << plan.host_bytes << " host_admitted=" << plan.host_admitted
                << " host_reserved=" << bool(original_selector) << " gpu_bound=" << plan.gpu_bytes
                << " gpu_headroom=" << fallback_gpu_headroom << " gpu_admitted=" << plan.gpu_admitted
                << " gpu_observed=" << device.telemetry.gpu_available_valid
                << " source=" << gpu_paint_memory_source_name(device.telemetry.source);
        } catch (...) {} // Allocation failures must still reach the abort path.
        abort_gpu_paint_entry(true);
        return;
    }
    if (!original_selector && plan.host_bytes > (1ull << 30)) {
        // A large CPU recovery must not expand on the UI thread or overlap the
        // rejected GPU producer. Reuse its one-worker lane and modal barrier.
        uint64_t token = 0u;
        if (!gpu_paint_authority_annotation_token(data, token)) { abort_gpu_paint_entry(PaintEntryIssue::Unverified); return; }
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = gpu_paint_annotation_target(); key.project_identity = object->get_model()->id().id;
        key.object_id = object->id().id; key.volume_id = volume.id().id; key.mesh_hash = stroke->authority_mesh_hash;
        const SurfacePaintRevision revision{stroke->mesh_revision, stroke->domain_revision, mirror->commit_revision, 0u};
        const auto limit = m_gpu_paint_entry_max_states.find(volume.id().id);
        const auto max_state = limit == m_gpu_paint_entry_max_states.end() ? EnforcerBlockerType::ExtruderMax : limit->second;
        m_gpu_paint_entry_imports[mesh_idx] = std::make_shared<GpuPaintAuthorityEntryImport>(key, revision,
            gpu_paint_target_annotation(volume).timestamp(), token, volume.mesh_ptr(), uint32_t(max_state), fallback_gpu_headroom);
        begin_gpu_paint_conversion(true);
        return;
    }
    const auto revision = mirror->commit_revision;
    try {
        auto* selector = m_triangle_selectors[mesh_idx].get();
        if (original_selector) {
            // The navigation already admitted and decoded this exact original.
            // Its lease follows the GUI selector which now owns the CPU arrays.
            if (!gpu_paint_install_legacy_conversion_selector(m_triangle_selectors[mesh_idx],
                    volume.mesh_ptr(), std::move(original_selector))) {
                abort_gpu_paint_entry(PaintEntryIssue::Unverified); return;
            }
        } else if (selector->source_geometry_deferred()) {
            // The conservative entry fallback plan above admits the complete
            // CPU peak (at most 1 GiB). Decode privately and publish only the
            // exact value; a rejected/failed candidate leaves the live shell intact.
            auto prepared = std::make_unique<TriangleSelector>(volume.mesh(), 0.2f);
            const auto limit = m_gpu_paint_entry_max_states.find(volume.id().id);
            const auto max_state = limit == m_gpu_paint_entry_max_states.end() ?
                EnforcerBlockerType::ExtruderMax : limit->second;
            prepared->deserialize(data, false, max_state);
            if (prepared->serialize() != data || !selector->replace_mutable_state_from(*prepared)) {
                abort_gpu_paint_entry(PaintEntryIssue::Unverified);
                return;
            }
        }
        // Asynchronous installation replaces the shell. Apply the admitted
        // display mode to the final selector before it can draw a full mesh.
        if (auto* patch = dynamic_cast<TriangleSelectorPatch*>(m_triangle_selectors[mesh_idx].get())) {
            patch->set_stream_display(plan.stream_display);
            patch->set_filter_state(m_tool_type == ToolType::GAP_FILL);
        } else if (plan.stream_display) {
            abort_gpu_paint_entry(PaintEntryIssue::Display); return;
        }
        sync_cpu_facet_state_mirror_full(int(mesh_idx));
        mirror->commit_revision = revision; // Same exact annotation, no new edit.
        sync_gpu_paint_state_full(int(mesh_idx));
        if (m_gpu_paint_entry_cpu_meshes.size() <= mesh_idx)
            m_gpu_paint_entry_cpu_meshes.resize(mesh_idx + 1u, false);
        m_gpu_paint_entry_cpu_meshes[mesh_idx] = true;
        m_gpu_paint_entry_cpu_fallback = true;
    } catch (const std::bad_alloc&) {
        abort_gpu_paint_entry(true); // Model/registry/history still own the original value.
    }
}

bool GLGizmoPainterBase::advance_gpu_paint_entry_imports()
{
    if (m_gpu_paint_entry_abort_pending) return false;
    bool pending = false;
    size_t completed = 0u, total = 0u;
    bool validating = false, cpu_recovery = false;
    for (size_t mesh_idx = 0; mesh_idx < m_gpu_paint_entry_imports.size(); ++mesh_idx) {
        // Finish the previous volume's archive index before admitting the
        // next CPU importer. Multi-volume entry cannot multiply heavy workers.
        auto* mesh = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(mesh_idx)) : nullptr;
        if (mesh && mesh->paged_store_residency &&
            mesh->paged_store_residency->poll() == GpuPaintPagedStoreResidencyStatus::Pending)
            return true;
        if (!m_gpu_paint_entry_imports[mesh_idx]) continue;
        if (wxGetApp().plater()->get_active_snapshot_time() != m_gpu_paint_entry_import_snapshot)
            m_gpu_paint_entry_imports[mesh_idx]->cancel();
        bool admitted = false;
        if (m_gpu_paint_entry_imports[mesh_idx]->is_cpu_recovery()) finish_gpu_paint_entry_selector(mesh_idx, false);
        else admitted = restore_gpu_paint_stroke_authority(mesh_idx, false);
        if (m_gpu_paint_entry_abort_pending) return false;
        const auto& task = m_gpu_paint_entry_imports[mesh_idx];
        if (task) {
            pending = true; completed += task->completed_roots(); total += task->total_roots();
            validating = validating || task->validating_conversion();
            cpu_recovery = cpu_recovery || task->is_cpu_recovery();
        } else {
            finish_gpu_paint_entry_selector(mesh_idx, admitted);
            if (m_gpu_paint_entry_abort_pending) return false;
            if (m_gpu_paint_entry_imports[mesh_idx]) {
                pending = true; cpu_recovery = m_gpu_paint_entry_imports[mesh_idx]->is_cpu_recovery();
                total += std::max(size_t(1u), m_gpu_paint_entry_imports[mesh_idx]->total_roots());
                continue;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_entry_import result=" << (admitted ? "installed" : "cpu_fallback")
                    << " mesh_idx=" << mesh_idx << " target=" << unsigned(gpu_paint_annotation_target())
                    << " history_mutated=0 annotation_unchanged=1";
            });
            if (mesh && mesh->paged_store_residency &&
                mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending)
                return true;
        }
    }
    if (pending) {
        const size_t units = std::max(size_t(1u), total);
        const auto message = cpu_recovery ? _L("Preparing CPU painting data...") :
            validating ? _L("Validating painting data...") : _L("Converting painting data...");
        update_gpu_paint_conversion(2u * units + completed, 4u * units, message);
    }
    return pending;
}

void GLGizmoPainterBase::rebuild_gpu_paint_stroke_resources(bool defer_legacy_import)
{
    if (!m_gpu_paint_acceleration.available())
        return;
    // Only the expected owner-thread continuation may carry its sealed target
    // over this internal rebuild. Every ordinary release/new Undo clears it.
    std::map<uint64_t, GpuPaintImportedSnapshotContinuation> resume_snapshots;
    if (!defer_legacy_import && m_gpu_paint_legacy_import_deferred_for_history)
        for (const auto& pending : m_gpu_paint_imported_snapshot_continuations)
            if (gpu_paint_imported_snapshot_context_current(pending.second))
                resume_snapshots.emplace(pending.first, pending.second);
    release_gpu_paint_stroke_resources();
    for (auto& pending : resume_snapshots) {
        pending.second.generation = m_gpu_paint_callback_generation;
        if (gpu_paint_imported_snapshot_context_current(pending.second))
            m_gpu_paint_imported_snapshot_continuations.emplace(pending.first, std::move(pending.second));
    }

    ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const std::vector<const ModelVolume*> volumes = collect_model_part_volumes(mo);
    if (volumes.empty())
        return;

    ensure_paint_bvh();

    if (m_gpu_paint_stroke_pipeline == nullptr)
        m_gpu_paint_stroke_pipeline = std::make_unique<GpuPaintStrokePipeline>();

    m_gpu_paint_stroke_resources.resize(volumes.size());
    m_gpu_paint_entry_imports.resize(volumes.size());
    m_gpu_paint_entry_page_seed_pending.assign(volumes.size(), false);
    m_gpu_paint_entry_handoff_pending.assign(volumes.size(), false);
    m_gpu_paint_entry_import_snapshot = wxGetApp().plater()->get_active_snapshot_time();
    std::vector<bool> deferred_selector_admitted(volumes.size(), false);
    std::vector<bool> legacy_import_deferred(volumes.size(), false);
    for (size_t mesh_idx = 0; mesh_idx < volumes.size(); ++mesh_idx) {
        GpuPaintMeshResources* render_mesh =
            (m_gpu_paint_resources != nullptr) ? m_gpu_paint_resources->mesh(static_cast<int>(mesh_idx)) : nullptr;
        m_gpu_paint_stroke_pipeline->init_mesh_resources(
            m_gpu_paint_stroke_resources[mesh_idx],
            static_cast<int>(mesh_idx),
            volumes[mesh_idx]->mesh(),
            paint_chunk_tree(static_cast<int>(mesh_idx)),
            m_paint_bvh != nullptr ? m_paint_bvh->mesh_revision(static_cast<int>(mesh_idx)) : 0,
            render_mesh);

        bool deferred = false;
        deferred_selector_admitted[mesh_idx] = restore_gpu_paint_stroke_authority(
            mesh_idx, defer_legacy_import, &deferred);
        legacy_import_deferred[mesh_idx] = deferred;
        if (m_gpu_paint_entry_abort_pending) return;
    }

    const bool retained_page_entry = std::any_of(m_gpu_paint_stroke_resources.begin(),
        m_gpu_paint_stroke_resources.end(), [&](const auto& resources) {
            const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(resources.mesh_idx) : nullptr;
            const auto owner = render && render->paged_store_residency ?
                render->paged_store_residency->canonical_store_owner() : nullptr;
            return retained_page_owner(owner);
        });
    if (retained_page_entry) {
        std::vector<uint64_t> ids, signatures;
        if (!prepare_gpu_paint_history_identity(ids, signatures)) {
            abort_gpu_paint_entry(PaintEntryIssue::History); return;
        }
        publish_gpu_paint_history_identity(std::move(ids), std::move(signatures));
    }

    // Keep the entry/display barrier until a normal owner-thread callback can
    // launch the bounded import. No worker is started in the serialization stack.
    if (std::any_of(legacy_import_deferred.begin(), legacy_import_deferred.end(),
            [](bool deferred) { return deferred; }))
        begin_gpu_paint_conversion(true);

    // Retain the compact selector only for a proven restored complete value.
    // Includes early restore rejection/unsupported branches above. Never let a
    // missing source mirror qualify a coarse preview or a legacy edit.
    for (size_t mesh_idx = 0; mesh_idx < m_triangle_selectors.size(); ++mesh_idx) {
        auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(int(mesh_idx)) : nullptr;
        if (!mirror || !mirror->selector_state_deferred) continue;
        auto* stroke = gpu_paint_stroke_mesh(int(mesh_idx));
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(mesh_idx)) : nullptr;
        const auto page_owner = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        const bool page_handoff = mesh_idx < m_gpu_paint_entry_handoff_pending.size() &&
            m_gpu_paint_entry_handoff_pending[mesh_idx];
        const bool restored = mesh_idx < deferred_selector_admitted.size() &&
            deferred_selector_admitted[mesh_idx] && stroke &&
            (stroke->sparse_hierarchy_store.initialized ||
             retained_page_owner(page_owner) || page_handoff);
        const bool importing = mesh_idx < m_gpu_paint_entry_imports.size() && m_gpu_paint_entry_imports[mesh_idx];
        const auto disposition = gpu_paint_entry_selector_disposition(restored, importing,
            mesh_idx < legacy_import_deferred.size() && legacy_import_deferred[mesh_idx]);
        if (disposition == GpuPaintEntrySelectorDisposition::Restored ||
            disposition == GpuPaintEntrySelectorDisposition::LegacyFallback)
            finish_gpu_paint_entry_selector(mesh_idx, restored);
        if (m_gpu_paint_entry_abort_pending) return;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_selector_entry mesh_idx=" << mesh_idx
                << " result=" << (disposition == GpuPaintEntrySelectorDisposition::ImportPending ? "import_pending" :
                    disposition == GpuPaintEntrySelectorDisposition::SerializationDeferred ? "serialization_deferred" :
                    restored ? "deferred" : "legacy_materialized")
                << " exact_store=" << PaintProfiling::bool_flag(restored)
                << " history_mutated=0";
        });
    }

    if (gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) &&
        !m_gpu_paint_stroke_resources.empty() &&
        std::none_of(m_gpu_paint_entry_imports.begin(), m_gpu_paint_entry_imports.end(),
            [](const auto& task) { return task != nullptr; })) {
        auto largest = std::max_element(
            m_gpu_paint_stroke_resources.begin(),
            m_gpu_paint_stroke_resources.end(),
            [](const GpuPaintStrokeMeshResources& lhs,
               const GpuPaintStrokeMeshResources& rhs) {
                return lhs.source_facet_count < rhs.source_facet_count;
            });
        if (largest != m_gpu_paint_stroke_resources.end() &&
            largest->source_facet_count >=
                kGpuPaintWorkingPrewarmFacetThreshold) {
            // Limit model-level compatibility prewarm to the largest selected
            // volume. Page working prewarm below is independent; launching a
            // multi-hundred-MiB topology task per volume would compete with
            // painting for host memory.
            const size_t largest_mesh_idx = static_cast<size_t>(
                std::distance(m_gpu_paint_stroke_resources.begin(), largest));
            // Imported 3MF already has an exact immutable Legacy baseline.
            // Building its whole-volume compatibility view during interaction
            // competes for several GiB of host memory with Page painting.
            const bool inherited_legacy_overlay =
                largest->sparse_hierarchy_store.initialized &&
                largest->sparse_hierarchy_store.store.hierarchy()
                        .default_state() == SurfacePaintState::Inherited;
            if (inherited_legacy_overlay &&
                largest->hierarchy_compatibility
                    .requires_compatibility_publication()) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_prewarm_policy"
                        << " result=deferred_to_strict_consumer"
                        << " mesh_idx=" << largest_mesh_idx
                        << " facet_count=" << largest->source_facet_count
                        << " inherited_baseline=1";
                });
            }
            if (gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()) &&
                !m_gpu_paint_history_reconcile_retry_pending &&
                largest->authority_mesh_hash_valid &&
                largest->hierarchy_compatibility
                    .requires_compatibility_publication() &&
                !inherited_legacy_overlay &&
                largest->facet_topology != nullptr &&
                !gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
                    largest->hierarchy_compatibility,
                    largest->authority_mesh_hash) &&
                !largest->hierarchy_compatibility_prewarm.valid()) {
                const bool prewarm_started =
                    gpu_paint_start_hierarchy_compatibility_prewarm(
                        largest->hierarchy_compatibility_prewarm,
                        largest->authority_mesh_hash_volume_id,
                        std::static_pointer_cast<
                            const SurfacePaintFacetTopology>(
                                largest->facet_topology),
                        static_cast<uint32_t>(
                            largest->source_facet_count),
                        largest->authority_mesh_hash,
                        largest->mesh_revision);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_hierarchy_compatibility_prewarm_start"
                        << " result="
                        << (prewarm_started ? "started" : "rejected")
                        << " mesh_idx=" << largest_mesh_idx
                        << " mesh_hash=" << largest->authority_mesh_hash
                        << " mesh_revision=" << largest->mesh_revision
                        << " facet_count=" << largest->source_facet_count
                        << " background=1 bounded_concurrency=1";
                });
            }
            SurfacePaintTransformMetric prewarm_metric;
            (void)gpu_paint_transform_metric(
                largest->mesh_idx, prewarm_metric);
            const auto* prewarm_mesh = m_gpu_paint_resources != nullptr ?
                m_gpu_paint_resources->mesh(largest->mesh_idx) : nullptr;
            if (prewarm_mesh != nullptr) {
                const auto prewarm_source = gpu_paint_mesh_hierarchy_view(*prewarm_mesh);
                (void)m_gpu_paint_stroke_pipeline->prewarm_persistent_hierarchy_working(
                    *largest, prewarm_metric, prewarm_source.owner_resident_bytes);
            }
        }
    }
}

void GLGizmoPainterBase::sync_cpu_facet_state_mirror_full(int mesh_idx)
{
    if (m_cpu_facet_state_mirror == nullptr || mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()))
        return;

    CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    const GpuPaintMeshResources* render_mesh = m_gpu_paint_resources != nullptr ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (mesh_state == nullptr || selector == nullptr)
        return;

    std::vector<TriangleSelector::SourceFacetStateSummary> summary;
    selector->build_source_facet_state_summary(summary);

    mesh_state->source_facet_states.assign(summary.size(), 0);
    mesh_state->mixed_facets.clear();
    for (size_t facet_idx = 0; facet_idx < summary.size(); ++facet_idx) {
        mesh_state->source_facet_states[facet_idx] = summary[facet_idx].state;
        if (summary[facet_idx].mixed)
            mesh_state->mixed_facets.emplace_back(static_cast<int>(facet_idx));
    }

    if (!rebuild_domain_cell_states_from_selector(render_mesh, *selector, *mesh_state))
        rebuild_domain_cell_states_from_facet_states(render_mesh, *mesh_state);
    mesh_state->has_mixed_state = !mesh_state->mixed_facets.empty();
    mesh_state->selector_state_deferred = false;
    ++mesh_state->commit_revision;
    update_gpu_paint_mesh_state(mesh_idx, *mesh_state);
}

void GLGizmoPainterBase::sync_cpu_facet_state_mirror_dirty(int mesh_idx, const std::vector<int>& dirty_source_facets)
{
    if (dirty_source_facets.empty() || m_cpu_facet_state_mirror == nullptr || mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()))
        return;

    CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    const GpuPaintMeshResources* render_mesh = m_gpu_paint_resources != nullptr ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (mesh_state == nullptr || selector == nullptr)
        return;

    if (mesh_state->selector_state_deferred || mesh_state->source_facet_states.empty()) {
        sync_cpu_facet_state_mirror_full(mesh_idx);
        return;
    }

    for (const int facet_idx : dirty_source_facets) {
        if (facet_idx < 0)
            continue;

        TriangleSelector::SourceFacetStateSummary summary;
        if (!selector->query_source_facet_state_summary(facet_idx, summary))
            continue;

        if (static_cast<size_t>(facet_idx) >= mesh_state->source_facet_states.size())
            mesh_state->source_facet_states.resize(static_cast<size_t>(facet_idx) + 1, 0);

        mesh_state->source_facet_states[static_cast<size_t>(facet_idx)] = summary.state;
        if (summary.mixed) {
            if (std::find(mesh_state->mixed_facets.begin(), mesh_state->mixed_facets.end(), facet_idx) == mesh_state->mixed_facets.end())
                mesh_state->mixed_facets.emplace_back(facet_idx);
        } else {
            remove_value_local(mesh_state->mixed_facets, facet_idx);
        }
    }

    sort_unique_local(mesh_state->mixed_facets);
    mesh_state->has_mixed_state = !mesh_state->mixed_facets.empty();

    if (has_domain_cell_mapping(render_mesh)) {
        const bool rebuilt_exact =
            rebuild_domain_cell_states_for_dirty_facets_from_selector(render_mesh, *selector, dirty_source_facets, *mesh_state) ||
            rebuild_domain_cell_states_from_selector(render_mesh, *selector, *mesh_state);
        if (!rebuilt_exact)
            rebuild_domain_cell_states_from_facet_states(render_mesh, *mesh_state);
    } else {
        mesh_state->domain_cell_states.clear();
        mesh_state->domain_cell_states_authoritative = false;
    }

    ++mesh_state->commit_revision;
    update_gpu_paint_mesh_state(mesh_idx, *mesh_state);
}

void GLGizmoPainterBase::update_gpu_paint_mesh_state(int mesh_idx, const CpuFacetStateMirror::MeshState& mesh_state)
{
    if (m_gpu_paint_resources == nullptr)
        return;

    GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(mesh_idx);
    if (mesh == nullptr)
        return;

    const bool allow_mixed_domain_render =
        has_authoritative_domain_cell_states(mesh, mesh_state) ||
        has_exact_hierarchy_authority(
            mesh, gpu_paint_stroke_mesh(mesh_idx), mesh_state);
    // Generic painter tools (supports, seams and fuzzy skin) use the GPU
    // shader only as a display backend. Their CPU selector remains the commit
    // authority, so mixed facet labels are expected and can be rendered
    // directly from the facet-state buffer. The strict mixed-state gate is
    // needed only for the sparse hierarchy authority path.
    const bool generic_gpu_preview =
        gpu_paint_path_config_for_display(mesh_idx).render ==
            RenderBackend::GpuPreview;
    // Non-MMU annotations may start with mixed CPU facet state before their
    // first structural publication. Keep their source buffer renderable.
    const bool target_mixed_allowed =
        gpu_paint_annotation_target() !=
            SurfacePaintAnnotationTarget::MmuSegmentation;
    mesh->has_mixed_source_facets = mesh_state.has_mixed_state;
    mesh->enabled_for_mesh = mesh_state.selector_state_deferred ? allow_mixed_domain_render :
        (target_mixed_allowed || generic_gpu_preview || allow_mixed_domain_render ||
         !m_gpu_paint_config.gpu_first_force_source_facet_mode || !mesh_state.has_mixed_state);
    if (!mesh_state.selector_state_deferred &&
        (mesh->uploaded_facet_states.size() != mesh_state.source_facet_states.size() ||
         (has_domain_cell_mapping(mesh) && mesh->uploaded_domain_cell_states.size() != mesh_state.domain_cell_states.size())))
        mesh->full_state_upload_required = true;
}

bool GLGizmoPainterBase::gpu_height_range_available(bool preview_only) const
{
    if (m_gpu_paint_entry_abort_pending || m_gpu_paint_entry_cpu_fallback) return false;
    if (get_painter_type() != PainterGizmoType::MMU_SEGMENTATION ||
        !m_gpu_paint_config.gpu_first_enabled ||
        !m_gpu_paint_stroke_config.gpu_stroke_enabled ||
        !m_gpu_paint_acceleration.available())
        return false;
    auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
    if (shader == nullptr || ::Slic3r::GUI::paint_compute::GetUniformLocation(shader->get_id(), "gpu_height_preview_enabled") < 0)
        return false;
    if (preview_only)
        return true;
    // Match TriangleSelector::HeightRange. Section view clips rendering and
    // picking, but the picked world-Z band paints or erases both sides of the plane.
    if (overhang_filter_active() || !m_triangle_splitting_enabled ||
        gpu_paint_requested_hierarchy_rollout_stage() != GpuPaintHierarchyRolloutStage::HierarchyAuthority)
        return false;
    const ModelObject* object = m_c && m_c->selection_info() ?
        m_c->selection_info()->model_object() : nullptr;
    return object && std::any_of(object->volumes.begin(), object->volumes.end(),
        [](const ModelVolume* volume) { return volume->is_model_part(); });
}

bool GLGizmoPainterBase::gpu_multipart_height_enabled() const
{
    return m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::HEIGHT_RANGE &&
        m_triangle_selectors.size() > 1u && gpu_height_range_available();
}

bool GLGizmoPainterBase::gpu_paint_tool_uses_legacy_selector() const
{
    if (m_gpu_paint_stroke_session.active &&
        m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::RegionCells)
        return false;
    if (gpu_page_region_tool_available())
        return false;
    // Height shares brush authority only when its complete operation is admitted.
    return m_tool_type != ToolType::BRUSH ||
        (m_cursor_type != TriangleSelector::CIRCLE &&
         m_cursor_type != TriangleSelector::SPHERE &&
         !(m_cursor_type == TriangleSelector::HEIGHT_RANGE && gpu_height_range_available()));
}

GpuPaintPathConfig GLGizmoPainterBase::gpu_paint_path_config_for_display(int mesh_idx) const
{
    const auto* stroke = gpu_paint_stroke_mesh(mesh_idx);
    const GpuPaintMeshResources* render_mesh =
        m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const CpuFacetStateMirror::MeshState* mesh_state =
        m_cpu_facet_state_mirror != nullptr ?
            m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    const bool exact_page_handoff = mesh_state != nullptr &&
        exact_installed_page_source(
            render_mesh, stroke, mesh_state->commit_revision);
    const bool exact_store_handoff = stroke != nullptr &&
        stroke->sparse_hierarchy_store.initialized &&
        !legacy_display_selector_matches_authority(stroke);
    // Edit admission stays tool-specific. During a display hand-off, keep the
    // exact committed image until its CPU counterpart is actually available.
    // Overhang-only restricts edits, not display of an exact committed Page.
    if ((gpu_paint_tool_uses_legacy_selector() || overhang_filter_active()) &&
        (exact_page_handoff || exact_store_handoff) &&
        gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()))
        return gpu_paint_authority_path_config();
    return gpu_paint_path_config_for_current_scope();
}

GpuPaintRenderPathState GLGizmoPainterBase::evaluate_gpu_first_display_state(int mesh_idx) const
{
    if (mesh_idx >= 0 && size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)]) return GpuPaintRenderPathState::DisabledByConfig;
    if (!m_gpu_paint_acceleration.available())
        return GpuPaintRenderPathState::UnsupportedGL;
    if (!m_gpu_paint_config.gpu_first_enabled)
        return GpuPaintRenderPathState::DisabledByConfig;

    const auto* display_stroke = gpu_paint_stroke_mesh(mesh_idx);
    const GpuPaintMeshResources* early_render_mesh =
        m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const CpuFacetStateMirror::MeshState* early_mesh_state =
        m_cpu_facet_state_mirror != nullptr ?
            m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    const bool page_display_handoff = early_mesh_state != nullptr &&
        exact_installed_page_source(
            early_render_mesh, display_stroke,
            early_mesh_state->commit_revision);
    const bool authority_display_handoff =
        (page_display_handoff || (display_stroke != nullptr &&
        display_stroke->sparse_hierarchy_store.initialized &&
        !legacy_display_selector_matches_authority(display_stroke))) &&
        gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage());
    if (gpu_paint_tool_uses_legacy_selector() && !authority_display_handoff)
        return m_cursor_type == TriangleSelector::POINTER ?
            GpuPaintRenderPathState::PointerCursor : GpuPaintRenderPathState::WrongTool;

    auto* shader = wxGetApp().get_current_shader();
    if (shader == nullptr || wxGetApp().get_shader("gpu_paint_gouraud") == nullptr)
        return GpuPaintRenderPathState::WrongShader;

    if (m_gpu_paint_renderer == nullptr || m_gpu_paint_resources == nullptr || m_cpu_facet_state_mirror == nullptr)
        return GpuPaintRenderPathState::MissingMeshResources;

    const GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    if (mesh == nullptr || mesh_state == nullptr)
        return GpuPaintRenderPathState::MissingMeshResources;

    const bool exact_hierarchy_authority = has_exact_hierarchy_authority(
        mesh, gpu_paint_stroke_mesh(mesh_idx), *mesh_state);
    const bool exact_page_source = exact_installed_page_source(
        mesh, gpu_paint_stroke_mesh(mesh_idx),
        mesh_state->commit_revision);
    bool authority_store_required = false;
    const ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    const GpuPaintPathConfig requested_display_path = gpu_paint_path_config_for_display(mesh_idx);
    const bool authority_display_path =
        requested_display_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    const bool generic_gpu_preview =
        requested_display_path.render == RenderBackend::GpuPreview;
    const bool authority_observation_valid =
        !authority_display_path ||
        exact_page_source ||
        authority_volume_requires_exact_runtime(
            get_painter_type(), object, mesh_idx, gpu_paint_stroke_mesh(mesh_idx),
            mesh_state->commit_revision,
            authority_store_required);
    if (!authority_observation_valid ||
        (authority_store_required && !exact_hierarchy_authority) ||
        (gpu_paint_annotation_target() ==
             SurfacePaintAnnotationTarget::MmuSegmentation &&
         !generic_gpu_preview && !authority_store_required &&
         mesh_state->has_mixed_state &&
         !has_authoritative_domain_cell_states(mesh, *mesh_state) &&
         !exact_hierarchy_authority))
        return GpuPaintRenderPathState::MixedSourceFacetFallback;

    const GpuPaintResolvedPath display_path = resolve_gpu_paint_display_path(
        gpu_paint_path_config_for_display(mesh_idx),
        m_gpu_paint_config.gpu_first_enabled,
        m_gpu_paint_stroke_config.gpu_stroke_enabled);
    if (display_path.render == RenderBackend::SparsePreview &&
        gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage())) {
        const GpuPaintPersistentHierarchyRendererQualification& qualification =
            mesh->persistent_hierarchy.renderer_qualification;
        // Compare the residency tuple with the live CPU authority on every
        // display eligibility decision. This also covers commits made through a
        // temporarily unsupported Legacy tool: switching back to HierarchyAuthority
        // cannot resurrect the pre-tool READY image.
        const auto* stroke_owner = gpu_paint_stroke_mesh(mesh_idx);
        const bool paged_qualified = exact_page_source ||
            (mesh->paged_store_residency &&
            stroke_owner && stroke_owner->sparse_hierarchy_store.initialized &&
            mesh->paged_store_residency->matches(
                stroke_owner->sparse_hierarchy_store.store.revision(),
                stroke_owner->sparse_hierarchy_store.store.identity()) &&
            stroke_owner->sparse_hierarchy_store.store.revision().commit_revision ==
                mesh_state->commit_revision);
        if (!paged_qualified && (!qualification.valid ||
            qualification.mesh_revision != mesh->mesh_revision ||
            qualification.domain_revision != mesh->domain_revision ||
            qualification.commit_revision != mesh_state->commit_revision))
            return GpuPaintRenderPathState::SparsePreviewNotReady;
    }
    if (display_path.render == RenderBackend::SparsePreview &&
        !m_gpu_paint_renderer->is_sparse_preview_path_ready(*mesh))
        return GpuPaintRenderPathState::SparsePreviewNotReady;
    if (mesh_state->selector_state_deferred &&
        !(display_path.render == RenderBackend::SparsePreview &&
          (exact_page_source || exact_hierarchy_authority)))
        return GpuPaintRenderPathState::MixedSourceFacetFallback;
    if (!m_gpu_paint_renderer->is_render_path_ready(*mesh))
        return GpuPaintRenderPathState::RendererNotReady;

    return GpuPaintRenderPathState::GPU;
}

bool GLGizmoPainterBase::can_use_gpu_first_display(int mesh_idx) const
{
    return evaluate_gpu_first_display_state(mesh_idx) == GpuPaintRenderPathState::GPU;
}

GpuPaintStrokeSupportReason GLGizmoPainterBase::evaluate_gpu_stroke_preview_support(int mesh_idx, GLGizmoPainterBase::Button button, bool /*shift_down*/) const
{
    if (m_gpu_paint_entry_abort_pending || (mesh_idx >= 0 && size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)])) return GpuPaintStrokeSupportReason::DisabledByConfig;
    if (!m_gpu_paint_acceleration.available())
        return GpuPaintStrokeSupportReason::GpuFirstDisplayUnsupportedGL;

    if (m_cursor_type == TriangleSelector::HEIGHT_RANGE && !gpu_height_range_available())
        return GpuPaintStrokeSupportReason::GpuFirstDisplayWrongTool;

    const bool generic_right_button =
        button == Button::Right &&
        get_painter_type() != PainterGizmoType::MMU_SEGMENTATION &&
        get_right_button_state_type() != EnforcerBlockerType(-1);
    if (button != Button::Left && !generic_right_button)
        return GpuPaintStrokeSupportReason::UnsupportedButton;

    // Shift+Left writes the categorical Unpainted state through the same GPU
    // coverage, Page receipt and publication path as material painting.

    if (!m_gpu_paint_stroke_config.gpu_stroke_enabled)
        return GpuPaintStrokeSupportReason::DisabledByConfig;

    if (!m_gpu_paint_config.gpu_first_enabled)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayDisabledByConfig;

    if (wxGetApp().get_shader("gpu_paint_gouraud") == nullptr)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayWrongShader;

    if (m_tool_type != ToolType::BRUSH)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayWrongTool;

    if (m_cursor_type == TriangleSelector::POINTER)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayPointerCursor;

    if (m_gpu_paint_renderer == nullptr || m_gpu_paint_resources == nullptr || m_cpu_facet_state_mirror == nullptr)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayMissingMeshResources;

    const GpuPaintMeshResources* render_mesh = m_gpu_paint_resources->mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    if (render_mesh == nullptr || mesh_state == nullptr)
        return GpuPaintStrokeSupportReason::GpuFirstDisplayMissingMeshResources;

    const bool exact_hierarchy_authority = has_exact_hierarchy_authority(
        render_mesh, gpu_paint_stroke_mesh(mesh_idx), *mesh_state);
    const bool exact_page_source =
        exact_installed_page_source(
            render_mesh, gpu_paint_stroke_mesh(mesh_idx),
            mesh_state->commit_revision);
    bool authority_store_required = false;
    const ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    const GpuPaintPathConfig requested_stroke_path = gpu_paint_path_config_for_current_scope();
    const bool authority_stroke_path =
        requested_stroke_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    const bool generic_gpu_preview =
        requested_stroke_path.render == RenderBackend::GpuPreview;
    const bool authority_observation_valid =
        !authority_stroke_path ||
        exact_page_source ||
        authority_volume_requires_exact_runtime(
            get_painter_type(), object, mesh_idx, gpu_paint_stroke_mesh(mesh_idx),
            mesh_state->commit_revision,
            authority_store_required);
    if (!authority_observation_valid ||
        (authority_store_required && !exact_hierarchy_authority) ||
        (gpu_paint_annotation_target() ==
             SurfacePaintAnnotationTarget::MmuSegmentation &&
         !generic_gpu_preview && !authority_store_required &&
         mesh_state->has_mixed_state &&
         !has_authoritative_domain_cell_states(render_mesh, *mesh_state) &&
         !exact_hierarchy_authority))
        return GpuPaintStrokeSupportReason::GpuFirstDisplayMixedSourceFacetFallback;

    if (!m_gpu_paint_renderer->is_render_path_ready(*render_mesh))
        return GpuPaintStrokeSupportReason::GpuFirstDisplayRendererNotReady;

    if (overhang_filter_active() && m_cursor_type == TriangleSelector::HEIGHT_RANGE)
        return GpuPaintStrokeSupportReason::OverhangOnly;

    if (m_gpu_paint_stroke_pipeline == nullptr)
        return GpuPaintStrokeSupportReason::PipelineUnavailable;
    if (m_cursor_type == TriangleSelector::HEIGHT_RANGE &&
        !m_gpu_paint_stroke_pipeline->is_height_range_program_ready())
        return GpuPaintStrokeSupportReason::GpuFirstDisplayWrongShader;

    const GpuPaintStrokeMeshResources* stroke_mesh = gpu_paint_stroke_mesh(mesh_idx);
    if (stroke_mesh == nullptr || !m_gpu_paint_stroke_pipeline->is_mesh_ready(*stroke_mesh))
        return GpuPaintStrokeSupportReason::MeshNotReady;

    return GpuPaintStrokeSupportReason::Supported;
}

bool GLGizmoPainterBase::can_continue_gpu_paint_preview_stroke(
    int mesh_idx, Button button, bool /*shift_down*/) const
{
    if (!m_gpu_paint_acceleration.available() ||
        !m_gpu_paint_stroke_session.active ||
        m_gpu_paint_stroke_session.mesh_idx != mesh_idx ||
        (button != Button::Left &&
         !(button == Button::Right &&
           get_painter_type() != PainterGizmoType::MMU_SEGMENTATION &&
           get_right_button_state_type() != EnforcerBlockerType(-1))) ||
        !m_gpu_paint_stroke_config.gpu_stroke_enabled ||
        !m_gpu_paint_config.gpu_first_enabled ||
        m_tool_type != ToolType::BRUSH ||
        m_cursor_type == TriangleSelector::POINTER ||
        (overhang_filter_active() && m_cursor_type == TriangleSelector::HEIGHT_RANGE) ||
        m_gpu_paint_renderer == nullptr ||
        m_gpu_paint_resources == nullptr ||
        m_cpu_facet_state_mirror == nullptr ||
        m_gpu_paint_stroke_pipeline == nullptr ||
        !m_gpu_paint_stroke_session.resolved_path.gpu_preview_enabled)
        return false;

    const GpuPaintMeshResources* render_mesh =
        m_gpu_paint_resources->mesh(mesh_idx);
    const GpuPaintStrokeMeshResources* stroke_mesh =
        gpu_paint_stroke_mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state =
        m_cpu_facet_state_mirror->mesh(mesh_idx);
    return render_mesh != nullptr && stroke_mesh != nullptr &&
           mesh_state != nullptr &&
           m_gpu_paint_stroke_session.mesh_revision ==
               stroke_mesh->mesh_revision &&
           m_gpu_paint_stroke_session.mesh_revision ==
               render_mesh->mesh_revision &&
           m_gpu_paint_stroke_session.domain_revision ==
               stroke_mesh->domain_revision &&
           m_gpu_paint_stroke_session.domain_revision ==
               render_mesh->domain_revision &&
           m_gpu_paint_stroke_session.base_commit_revision ==
               mesh_state->commit_revision &&
           m_gpu_paint_renderer->is_render_path_ready(*render_mesh) &&
           m_gpu_paint_stroke_pipeline->is_mesh_ready(*stroke_mesh);
}

bool GLGizmoPainterBase::gpu_paint_transform_metric(
    int mesh_idx, SurfacePaintTransformMetric& out_metric) const
{
    out_metric = SurfacePaintTransformMetric {};
    const ModelObject* model_object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    const Selection& selection = m_parent.get_selection();
    if (mesh_idx < 0 || model_object == nullptr ||
        !selection.is_from_single_instance())
        return false;

    const size_t instance_idx = selection.get_instance_idx();
    if (instance_idx >= model_object->instances.size() ||
        model_object->instances[instance_idx] == nullptr)
        return false;
    const std::vector<const ModelVolume*> volumes =
        collect_model_part_volumes(model_object);
    if (static_cast<size_t>(mesh_idx) >= volumes.size())
        return false;

    const ModelInstance* model_instance =
        model_object->instances[instance_idx];
    const Transform3d instance_transform =
        m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
            model_instance->get_assemble_transformation().get_matrix() :
            model_instance->get_transformation().get_matrix();
    const ModelVolume* volume = volumes[static_cast<size_t>(mesh_idx)];
    Transform3d mesh_transform = instance_transform * volume->get_matrix();
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        mesh_transform.translate(
            volume->get_transformation().get_offset() *
                (GLVolume::explosion_ratio - 1.0) +
            model_instance->get_offset_to_assembly() *
                (GLVolume::explosion_ratio - 1.0));
    }
    out_metric = make_surface_paint_transform_metric(mesh_transform);
    return out_metric.valid;
}

GpuPaintStrokeMeshResources* GLGizmoPainterBase::gpu_paint_stroke_mesh(int mesh_idx)
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_gpu_paint_stroke_resources.size()) ? &m_gpu_paint_stroke_resources[static_cast<size_t>(mesh_idx)] : nullptr;
}

const GpuPaintStrokeMeshResources* GLGizmoPainterBase::gpu_paint_stroke_mesh(int mesh_idx) const
{
    return (mesh_idx >= 0 && static_cast<size_t>(mesh_idx) < m_gpu_paint_stroke_resources.size()) ? &m_gpu_paint_stroke_resources[static_cast<size_t>(mesh_idx)] : nullptr;
}

bool GLGizmoPainterBase::borrow_gpu_paint_committed_scene_hierarchy_view(
    uint64_t volume_id,
    uint64_t mesh_hash,
    size_t source_facet_count,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& structural_identity,
    GpuPaintPersistentHierarchyGlView& out_view) const noexcept
{
    out_view = GpuPaintPersistentHierarchyGlView {};
    try {
        if (volume_id == 0u || mesh_hash == 0u || source_facet_count == 0u ||
            m_gpu_paint_renderer == nullptr || m_gpu_paint_resources == nullptr ||
            structural_identity.identity_version !=
                kSurfacePaintSparseStructuralHashVersion ||
            structural_identity.visible_hash == 0u ||
            structural_identity.structure_hash == 0u)
            return false;

        for (size_t mesh_index = 0u;
             mesh_index < m_gpu_paint_stroke_resources.size(); ++mesh_index) {
            const GpuPaintStrokeMeshResources& stroke =
                m_gpu_paint_stroke_resources[mesh_index];
            if (!stroke.authority_mesh_hash_valid ||
                stroke.authority_mesh_hash_volume_id != volume_id ||
                stroke.authority_mesh_hash != mesh_hash ||
                stroke.authority_mesh_hash_mesh_revision != revision.mesh_revision ||
                stroke.source_facet_count != source_facet_count ||
                stroke.mesh_revision != revision.mesh_revision ||
                stroke.domain_revision != revision.domain_revision ||
                !stroke.sparse_hierarchy_store.initialized ||
                stroke.sparse_hierarchy_store.facet_count != source_facet_count ||
                stroke.sparse_hierarchy_store.store.revision() != revision ||
                stroke.sparse_hierarchy_store.store.identity() !=
                    structural_identity)
                continue;

            const GpuPaintMeshResources* render_mesh =
                m_gpu_paint_resources->mesh(static_cast<int>(mesh_index));
            if (render_mesh == nullptr || !render_mesh->initialized ||
                render_mesh->source_facet_count != source_facet_count ||
                render_mesh->mesh_revision != revision.mesh_revision ||
                render_mesh->domain_revision != revision.domain_revision)
                return false;

            // A committed direct handoff is already an exact published Store
            // view. Borrow it while Phase-0 staging/compatibility is pending;
            // requiring a second flat image here reintroduced a close-time gap.
            if (m_gpu_paint_stroke_pipeline != nullptr) {
                const auto handoff = m_gpu_paint_stroke_pipeline->
                    persistent_hierarchy_commit_handoff_view(stroke);
                if (handoff.resident && handoff.publication_verified) {
                    out_view = handoff;
                    return true;
                }
            }
            // This call only polls an already-staged publication fence with a
            // zero timeout and promotes verified renderer residency. It does
            // not encode/upload a hierarchy and cannot mutate logical state.
            if (!m_gpu_paint_renderer->is_sparse_preview_path_ready(*render_mesh))
                return false;
            const GpuPaintPersistentHierarchyGlView candidate =
                gpu_paint_mesh_hierarchy_view(*render_mesh);
            if (!candidate.resident || !candidate.publication_verified ||
                (candidate.cow_override &&
                 (!render_mesh->paged_store_residency ||
                  !render_mesh->paged_store_residency->matches(revision, structural_identity))) ||
                candidate.root_count != source_facet_count ||
                candidate.working_revision != revision.commit_revision ||
                candidate.logical_hash != structural_identity.visible_hash ||
                candidate.root_tbo == 0u || candidate.child_block_tbo == 0u ||
                candidate.pool_slot_tbo == 0u)
                return false;

            // The returned GL names remain owned by Phase 0 and are valid only
            // for the current GUI render call. The scene cache never stores the
            // view, so a later gizmo rebuild cannot leave a dangling borrower.
            out_view = candidate;
            return true;
        }
    } catch (...) {
        // A derived scene consumer must fail closed to its own residency cache;
        // it must never turn a renderer inspection failure into an authority
        // transition or a CPU materialization request.
    }
    return false;
}

// Stroke lifecycle bridge:
// Begin freezes the exact Page predecessor; append supplies immutable samples.
// Commit publishes a verified Page receipt. CPU selection happens only before
// GPU admission, and a preview buffer never becomes authority on dispatch alone.
bool GLGizmoPainterBase::begin_gpu_paint_preview_stroke(
    int mesh_idx,
    Button button,
    bool shift_down,
    bool support_prevalidated, GpuPaintWorkingOperation operation)
{
    if (m_gpu_paint_entry_abort_pending || (mesh_idx >= 0 && size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)])) return false;
    // A live stroke already owns an immutable path/admission/revision snapshot.
    // Keep drag samples on that O(1) certificate instead of re-hashing the
    // complete mesh and annotation before every dispatch.
    if (can_continue_gpu_paint_preview_stroke(mesh_idx, button, shift_down))
        return true;
    // A different volume or changed scope cannot replace an accepted stroke.
    // The gesture's release/cancellation boundary owns its private working Pages.
    if (m_gpu_paint_stroke_session.active)
        return false;

    cancel_gpu_paint_idle_cold_history("new_stroke");
    cancel_gpu_paint_page_preparation("new_stroke");
    ensure_gpu_paint_mesh_resources();
    ensure_gpu_paint_stroke_resources();
    resume_gpu_paint_legacy_import_for_edit();
    if (m_gpu_paint_entry_conversion_active) return false;

    const GpuPaintResolvedPath resolved_path = resolve_gpu_paint_path(
        gpu_paint_path_config_for_current_scope(),
        m_gpu_paint_config.gpu_first_enabled,
        m_gpu_paint_stroke_config.gpu_stroke_enabled);
    assert(!resolved_path.gpu_preview_enabled || gpu_paint_resolved_path_is_legal(resolved_path));
    if (!resolved_path.gpu_preview_enabled ||
        (!support_prevalidated &&
         evaluate_gpu_stroke_preview_support(mesh_idx, button, shift_down) !=
             GpuPaintStrokeSupportReason::Supported))
        return false;

    GpuPaintStrokeMeshResources* mesh = gpu_paint_stroke_mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror != nullptr ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    if (mesh == nullptr || mesh_state == nullptr || m_gpu_paint_stroke_pipeline == nullptr)
        return false;

    // Freeze the exact instance/volume metric used by interaction. The same
    // helper also prepared the transform-bound normal cache on tool entry.
    SurfacePaintTransformMetric transform_metric;
    if (!gpu_paint_transform_metric(mesh_idx, transform_metric))
        return false;

    // Authority recovery ran during Phase-1 rebuild, before the support Gate.
    // Never decode FacetsAnnotation here: an absent exact durable Store keeps
    // this mesh on the whole-volume Legacy route without losing hidden nodes.

    cancel_gpu_paint_preview_stroke();
    const uint64_t stroke_id = (m_paint_stroke_active && m_stroke_profile.stroke_id != 0) ?
        m_stroke_profile.stroke_id :
        ++m_paint_stroke_id;
    const GpuPaintWorkingOperation frozen_operation =
        m_cursor_type == TriangleSelector::HEIGHT_RANGE ?
            GpuPaintWorkingOperation::HeightRange : operation;
    GpuPaintCanonicalPageBaseline frozen_page_baseline;
    const GpuPaintMeshResources* render_mesh =
        m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (gpu_paint_working_operation_page_authority_enabled(
            frozen_operation)) {
        const bool exact = exact_installed_page_source(
            render_mesh, mesh, mesh_state->commit_revision,
            &frozen_page_baseline);
        const auto residency = render_mesh != nullptr ?
            render_mesh->paged_store_residency : nullptr;
        const auto owner = residency != nullptr ?
            residency->canonical_store_owner() : nullptr;
        const auto installed = residency != nullptr ? residency->page_baseline() :
            GpuPaintCanonicalPageBaseline {};
        const auto current = owner != nullptr ? owner->current_page_baseline() :
            GpuPaintCanonicalPageBaseline {};
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_baseline_admission"
                << " mesh_idx=" << mesh_idx << " stroke_id=" << stroke_id
                << " result=" << (exact ? "frozen" : "unavailable")
                << " source=" << (exact ? (installed.page_authority ?
                        "page_authority" : (installed.receipt == nullptr ?
                            "implicit_default" : "store_projection")) : "none")
                << " expected_commit_revision=" << mesh_state->commit_revision
                << " installed_commit_revision=" << installed.revision.commit_revision
                << " owner_commit_revision=" << current.revision.commit_revision
                << " installed_valid=" << PaintProfiling::bool_flag(installed.valid())
                << " owner_valid=" << PaintProfiling::bool_flag(current.valid())
                << " receipt_shared=" << PaintProfiling::bool_flag(
                    installed.receipt != nullptr && installed.receipt == current.receipt)
                << " archive_shared=" << PaintProfiling::bool_flag(
                    installed.archive != nullptr && installed.archive == current.archive)
                << " cpu_store_available=" << PaintProfiling::bool_flag(
                    installed.cpu_store_fallback_available)
                << " circuit_broken=" << PaintProfiling::bool_flag(
                    owner != nullptr && owner->page_authority_circuit_broken());
        });
    }
    const bool begun = m_gpu_paint_stroke_pipeline->begin_stroke(
        *mesh,
        m_gpu_paint_stroke_session,
        mesh_state->source_facet_states,
        mesh_state->domain_cell_states,
        stroke_id,
        resolved_path,
        transform_metric,
        mesh_state->commit_revision,
        frozen_operation, frozen_page_baseline,
        frozen_operation == GpuPaintWorkingOperation::HeightRange && !m_gpu_paint_queue.pending.empty() &&
            m_gpu_paint_queue.pending.front()->multipart ? gpu_height_sibling_bytes(size_t(mesh_idx)) : 0u);
    if (begun && gpu_paint_i1_opted_in() && frozen_operation == GpuPaintWorkingOperation::HeightRange) {
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const auto* plater = wxGetApp().plater();
        // Diagnostic cap only. Larger metadata scopes remain paintable, I1 unknown.
        if (object && plater && object->volumes.size() <= 64u) {
            int part_index = 0;
            for (const auto* volume : object->volumes) {
                if (!volume || !volume->is_model_part()) continue;
                if (part_index++ != mesh_idx) continue;
                gpu_paint_i1_predecessor_at_begin(plater->model(), *object, *volume, *mesh,
                    render_mesh, m_gpu_paint_stroke_session, gpu_paint_annotation_target());
                break;
            }
        }
    }
    if (begun)
        m_gpu_paint_stroke_session.overhang_angle = overhang_filter_angle(-1.f);
    return begun;
}

GpuPaintAcceptedHeightContext GLGizmoPainterBase::capture_gpu_paint_accepted_height_context(
    int mesh_idx, const TriangleMesh& source_mesh, const Transform3d& transform, const TriangleSelector::ClippingPlane& clipping,
    GpuPaintAcceptedHeightOrigin origin) const noexcept
{
    GpuPaintAcceptedHeightContext out;
    out.origin = origin;
    if (!gpu_paint_i1_opted_in()) return out;
    try {
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const auto& selection = m_parent.get_selection();
    const int instance_idx = selection.get_instance_idx();
    if (!object || object->volumes.size()>64u || !selection.is_from_single_instance() || instance_idx < 0 ||
        size_t(instance_idx) >= object->instances.size() || !transform.matrix().allFinite()) return out;
    const auto* instance = object->instances[instance_idx];
    const ModelVolume* volume = nullptr;
    int index = 0;
    for (const auto* candidate : object->volumes)
        if (candidate->is_model_part() && index++ == mesh_idx) { volume = candidate; break; }
    auto* plater = wxGetApp().plater();
    if (!volume || !instance || !plater || object->get_model() != &plater->model() ||
        &volume->mesh() != &source_mesh) return out;
    out.project = plater->model().id().id; out.object = object->id().id; out.volume = volume->id().id;
    out.instance = instance->id().id; out.instance_index = instance_idx; out.mesh_idx = mesh_idx;
    out.geometry_owner = uint64_t(reinterpret_cast<uintptr_t>(&source_mesh));
    out.source_facets = source_mesh.its.indices.size(); out.source_vertices = source_mesh.its.vertices.size();
    out.canvas_mode = uint32_t(m_parent.get_canvas_type());
    out.annotation_target = uint32_t(gpu_paint_annotation_target());
    const auto& annotation = volume->surface_paint_annotation(gpu_paint_annotation_target());
    out.annotation_id = annotation.id().id; out.annotation_timestamp = annotation.timestamp();
    const auto* resources = gpu_paint_stroke_mesh(mesh_idx);
    const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    if (resources && mirror && resources->authority_annotation_token_valid &&
        resources->authority_annotation_token_volume_id == out.volume &&
        resources->authority_annotation_token_commit_revision == mirror->commit_revision &&
        resources->model_annotation_timestamp != 0u &&
        resources->model_annotation_timestamp == out.annotation_timestamp) {
        out.annotation_token_observed=true; out.annotation_token=resources->authority_annotation_token;
        out.annotation_token_commit=resources->authority_annotation_token_commit_revision;
    }
    if (resources && resources->initialized && resources->cpu_mesh == &source_mesh &&
        resources->authority_mesh_identity.get() == &source_mesh && resources->authority_mesh_hash_valid &&
        resources->authority_mesh_hash_volume_id == out.volume &&
        resources->authority_mesh_hash_mesh_revision == resources->mesh_revision &&
        m_paint_bvh && resources->cpu_chunk_tree == paint_chunk_tree(mesh_idx) &&
        m_paint_bvh->mesh_revision(mesh_idx) == resources->mesh_revision &&
        resources->cpu_chunk_tree && !resources->cpu_chunk_tree->empty()) {
        const auto& box=resources->cpu_chunk_tree->mesh_bbox();
        if (box.defined && box.min.allFinite() && box.max.allFinite()) {
            out.source_bbox={{box.min.x(),box.min.y(),box.min.z(),box.max.x(),box.max.y(),box.max.z()}};
            out.bbox_tree=uint64_t(reinterpret_cast<uintptr_t>(resources->cpu_chunk_tree));
            out.bbox_mesh_revision=resources->mesh_revision; out.bbox_mesh_hash=resources->authority_mesh_hash;
            out.source_bbox_observed=true;
        }
    }
    for (size_t r=0u;r<4u;++r) for (size_t c=0u;c<4u;++c)
        out.local_to_world[4u*r+c] = transform.matrix()(r,c);
    out.source_observed = true;
    out.volume_clip = {{clipping.normal.x(),clipping.normal.y(),clipping.normal.z(),clipping.offset}};
    out.volume_clip_active = clipping.is_active();
    if (m_c && m_c->object_clipper()) {
        const auto* clipper = m_c->object_clipper();
        const auto* plane = clipper->get_clipping_plane();
        out.object_clipper_observed=true;
        out.object_clip_position=clipper->get_position();
        out.object_clip_plane_present=plane!=nullptr;
        out.shader_clip_canvas_matches=m_c->get_canvas()==&m_parent;
        if (plane) {
            out.object_clip_observed = true; out.object_clip_active = plane->is_active();
            for (size_t i=0u;i<4u;++i) out.object_clip[i] = plane->get_data()[i];
        }
        // Position zero legally has no object plane. The real shader helper
        // still resolves Canvas ground/range clipping in that state.
        if (out.shader_clip_canvas_matches && std::isfinite(out.object_clip_position) &&
            (out.object_clip_position==0. || plane!=nullptr)) {
            const auto shader_clip = get_clipping_plane_data();
            out.shader_object_clip = shader_clip.clp_dataf; out.shader_z_range = shader_clip.z_range;
            out.shader_z_range_f32_bits=gpu_paint_i1_f32_pair_bits(out.shader_z_range);
            out.shader_clip_observed = true;
        }
    }
    out.canvas_clip_observed = true; out.canvas_clip_active = m_parent.get_use_clipping_planes();
    const auto& planes = m_parent.get_clipping_planes();
    for (size_t p=0u;p<2u;++p) for (size_t i=0u;i<4u;++i)
        out.canvas_clips[4u*p+i] = planes[p].get_data()[i];
    // The Canvas's actual Bed3D, including assemble-vs-normal ownership.
    // BuildVolume.printable_area already contains Bed3D::m_position.
    const auto& bed = m_parent.get_bed(); const auto& build = bed.build_volume();
    const auto& polygon = build.printable_area();
    out.bed_observed = true; out.bed_valid = build.valid(); out.bed_type = uint32_t(build.type());
    out.bed_owner = uint64_t(reinterpret_cast<uintptr_t>(&bed));
    out.bed_vertices_original = polygon.size(); out.bed_height = build.printable_height();
    out.bed_position = {{bed.get_position().x(),bed.get_position().y()}};
    const auto& bounds = build.bounding_volume();
    if (bounds.defined && std::isfinite(bounds.min.z()) && std::isfinite(bounds.max.z())) {
        out.bed_z_bounds = {{bounds.min.z(),bounds.max.z()}}; out.bed_z_observed=true;
    }
    if (polygon.size() >= 3u && polygon.size() <= out.max_bed_vertices) {
        bool finite = std::isfinite(out.bed_height);
        for (size_t i=0u;i<polygon.size();++i) {
            out.bed_xy[i] = {{polygon[i].x(),polygon[i].y()}};
            finite = finite && polygon[i].allFinite();
        }
        if (finite) { out.bed_vertex_count=uint32_t(polygon.size()); out.bed_shape_bounded=true; }
    }
    auto& list = plater->get_partplate_list();
    const int plate_idx = list.get_curr_plate_index(); const auto& plates = list.get_plate_list();
    if (plate_idx >= 0 && size_t(plate_idx) < plates.size() && plates[plate_idx]) {
        const auto* plate = plates[plate_idx];
        out.plate_list=list.id().id; out.plate=plate->id().id; out.plate_index=plate_idx;
        // get_origin() is non-const; obtain the same actual plate through the
        // non-const list, without moving/recomputing/applying its origin.
        const auto origin_world = plates[plate_idx]->get_origin();
        out.plate_origin={{origin_world.x(),origin_world.y(),origin_world.z()}}; out.plate_observed=true;
        out.bed_exclusions_observed=true;
        out.bed_exclusions_empty=list.exclude_area_empty() && plate->exclude_area_empty();
        out.bed_exclusion_descriptor=gpu_paint_i1_observe_bed_exclusions(list,*plate);
        const int object_idx=selection.get_object_idx();
        const auto& objects=plater->model().objects;
        if (object_idx>=0 && size_t(object_idx)<objects.size() && objects[size_t(object_idx)]==object) {
            out.plate_assignment_observed=true;
            // Set membership only; geometric containment is independently proved.
            out.plate_instance_bound=plates[plate_idx]->contain_instance(object_idx,instance_idx);
        }
        const auto& plate_shape=plate->get_shape();
        if (out.bed_shape_bounded && plate_shape.size()<=out.max_bed_vertices) {
            out.bed_plate_shape_observed=true;
            bool equal=plate_shape.size()==polygon.size();
            if (equal) for (size_t i=0u;i<polygon.size();++i)
                equal=equal && plate_shape[i].x()==polygon[i].x() && plate_shape[i].y()==polygon[i].y();
            out.bed_plate_shape_equal=equal;
        }
    }
    // Observed shape/assignment is NOT an inside/exclusion/bed legal proof.
    // No is_outside, contain_instance, AABB or tool-available substitution.
    return out;
    } catch (...) {
        GpuPaintAcceptedHeightContext unavailable;
        unavailable.origin=origin;
        return unavailable;
    }
}

GpuPaintStrokeDispatchResult GLGizmoPainterBase::append_gpu_paint_preview_sample(int mesh_idx, const GpuPaintStrokeBrushSample& sample, const TriangleSelector::Cursor& preview_cursor, const std::vector<int>* candidate_chunks, std::vector<int>* resolved_candidate_chunks, bool defer_hierarchy_dispatch)
{
    GpuPaintStrokeMeshResources* mesh = gpu_paint_stroke_mesh(mesh_idx);
    if (mesh == nullptr || m_gpu_paint_stroke_pipeline == nullptr) {
        GpuPaintStrokeDispatchResult result;
        result.fallback_reason = GpuPaintPreviewFallbackReason::PipelineUnavailable;
        return result;
    }

    const GpuPaintMeshResources* render_mesh = m_gpu_paint_resources != nullptr ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE && render_mesh != nullptr &&
        has_domain_cell_mapping(render_mesh) &&
        !is_source_facet_implicit_domain(render_mesh) &&
        sample.facet_hint >= 0) {
        const int shader_seed_cell_idx = gpu_paint_map_seed_cell_id(render_mesh->domain_facet_descs, render_mesh->domain_cell_descs, static_cast<size_t>(sample.facet_hint), sample.hit_barycentric);
        if (shader_seed_cell_idx != sample.seed_cell_id) {
            log_gpu_paint_seed_lookup_mismatch(
                *render_mesh,
                mesh_idx,
                m_gpu_paint_stroke_session.stroke_id,
                sample.facet_hint,
                sample.hit_barycentric,
                sample.seed_cell_id,
                shader_seed_cell_idx);
        }
    }

    return m_gpu_paint_stroke_pipeline->dispatch_brush_sample(
        *mesh, m_gpu_paint_stroke_session, sample, preview_cursor,
        candidate_chunks, resolved_candidate_chunks,
        defer_hierarchy_dispatch);
}

void GLGizmoPainterBase::reset_gpu_paint_working_preview_tick()
{
    m_gpu_paint_working_preview_tick_queued = false;
    ++m_gpu_paint_preview_epoch; // An already posted CallAfter may outlive this timer, even in the same stroke.
    m_gpu_paint_working_preview_tick_stroke_id = 0u;
    m_gpu_paint_working_preview_tick_count = 0u;
    m_gpu_paint_live_brush_timer.reset();
    m_gpu_paint_live_brush_refresh_us = 0u;
}

void GLGizmoPainterBase::schedule_gpu_paint_working_preview_tick()
{
    if (gpu_paint_region_drain_active()) return;
    const GpuPaintStrokeSession& session = m_gpu_paint_stroke_session;
    const bool publication_pending = session.active &&
        session.stroke_id != 0u &&
        session.persistent_hierarchy_working_requested &&
        !session.persistent_hierarchy_working_failed &&
        (session.persistent_hierarchy_latest_wire_pending ||
         session.persistent_hierarchy_latest_ready_serial <
             session.persistent_hierarchy_update_serial);
    if (!publication_pending || gpu_paint_finalization_active() ||
        (m_gpu_paint_working_preview_tick_queued &&
         m_gpu_paint_working_preview_tick_stroke_id == session.stroke_id))
        return;

    if (m_gpu_paint_working_preview_tick_stroke_id != session.stroke_id)
        reset_gpu_paint_working_preview_tick();
    m_gpu_paint_working_preview_tick_queued = true;
    m_gpu_paint_working_preview_tick_stroke_id = session.stroke_id;
    const uint64_t stroke_id = session.stroke_id;
    const uint64_t generation = m_gpu_paint_callback_generation;
    const std::weak_ptr<uint8_t> lifetime =
        m_gpu_paint_finalization_lifetime;
    const auto advance = [this, stroke_id, generation, lifetime, epoch = m_gpu_paint_preview_epoch]() {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
            epoch != m_gpu_paint_preview_epoch || stroke_id != m_gpu_paint_working_preview_tick_stroke_id)
            return;
        m_gpu_paint_working_preview_tick_queued = false;

        const GpuPaintStrokeSession& current =
            m_gpu_paint_stroke_session;
        const bool still_pending = current.active &&
            current.stroke_id == stroke_id &&
            current.persistent_hierarchy_working_requested &&
            !current.persistent_hierarchy_working_failed &&
            (current.persistent_hierarchy_latest_wire_pending ||
             current.persistent_hierarchy_latest_ready_serial <
                 current.persistent_hierarchy_update_serial);
        if (!still_pending || gpu_paint_finalization_active() || gpu_paint_region_drain_active())
            return;

        ++m_gpu_paint_working_preview_tick_count;
        if (m_gpu_paint_working_preview_tick_count == 1u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_working_preview"
                    << " result=coordinator_tick"
                    << " stroke_id=" << stroke_id
                    << " update_serial="
                    << current.persistent_hierarchy_update_serial
                    << " ready_serial="
                    << current.persistent_hierarchy_latest_ready_serial
                    << " nonblocking=1 wx_idle_wakeup=1";
            });
        }

        // A large live brush usually has several thousand descriptors in
        // flight. Advance one nonblocking step on the GL owner independently
        // of SwapBuffers. Input events still request their own preview frames.
        if (m_gpu_paint_live_brush_timer && m_state == On && m_gpu_paint_stroke_pipeline &&
            current.working_operation == GpuPaintWorkingOperation::Brush &&
            !current.persistent_hierarchy_brush_input_frozen &&
            !current.persistent_hierarchy_capacity_blocked) {
            if (auto* mesh = gpu_paint_stroke_mesh(current.mesh_idx);
                mesh && m_parent.make_current_for_postinit()) {
                const auto& runtime = mesh->persistent_hierarchy_working;
                const auto before = gpu_paint_persistent_hierarchy_working_progress_key(runtime);
                const auto wait_before = gpu_paint_persistent_hierarchy_working_wait_kind(runtime);
                m_gpu_paint_stroke_pipeline->poll_persistent_hierarchy_working_preview(
                    *mesh, m_gpu_paint_stroke_session);
                if (before != gpu_paint_persistent_hierarchy_working_progress_key(runtime) ||
                    wait_before != gpu_paint_persistent_hierarchy_working_wait_kind(runtime))
                    ::Slic3r::GUI::paint_compute::Flush();
                if (current.persistent_hierarchy_latest_wire_pending &&
                    !current.persistent_hierarchy_capacity_blocked &&
                    !current.persistent_hierarchy_working_failed) {
                    schedule_gpu_paint_working_preview_tick();
                    const auto now = PaintProfiling::timestamp_us();
                    if (now - m_gpu_paint_live_brush_refresh_us < kGpuPaintPreviewRefreshIntervalMs * 1000u)
                        return;
                    m_gpu_paint_live_brush_refresh_us = now;
                }
            }
        }
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        m_parent.schedule_extra_frame(0);
    };
    if (session.working_operation == GpuPaintWorkingOperation::Brush &&
        session.persistent_hierarchy_page_native_fast_path &&
        !session.persistent_hierarchy_brush_input_frozen &&
        !session.persistent_hierarchy_capacity_blocked &&
        session.persistent_hierarchy_working_wire().segments.size() >= 1024u) {
        try {
            if (!m_gpu_paint_live_brush_timer) {
                auto* app = &wxGetApp();
                m_gpu_paint_live_brush_timer = std::make_unique<GpuPaintProgressWakeup>(
                    [app, advance](const GpuPaintProgressDelivery&) { app->CallAfter(advance); });
            }
            if (m_gpu_paint_live_brush_timer->StartOnce(2)) return;
        } catch (...) {
            // The existing render callback remains the fallback on timer failure.
        }
        m_gpu_paint_live_brush_timer.reset();
    } else {
        m_gpu_paint_live_brush_timer.reset();
    }
    wxGetApp().CallAfter(advance);
}

void GLGizmoPainterBase::request_gpu_paint_working_preview_progress()
{
    if (gpu_paint_region_drain_active()) {
        schedule_gpu_paint_queue();
        return;
    }
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    m_parent.schedule_extra_frame(0);
    schedule_gpu_paint_working_preview_tick();
}

bool GLGizmoPainterBase::prepare_gpu_paint_legacy_reset_snapshot()
{
    const auto reject = [&](const char* reason) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_legacy_reset_snapshot"
                << " result=rejected reason=" << reason
                << " model_reset=0";
        });
        return false;
    };
    // Page-native paint intentionally leaves Model behind. The existing Page
    // close continuation publishes the exact annotation in the background;
    // require that proof before the Undo stack captures the pre-clear Model.
    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    if (object == nullptr || m_gpu_paint_page_legacy_materialization_required ||
        m_gpu_paint_page_close != nullptr || gpu_paint_finalization_active() ||
        m_gpu_paint_stroke_session.active || !m_gpu_paint_queue.pending.empty() ||
        m_gpu_paint_history_reconcile_retry_pending)
        return reject("busy_or_page_projection_pending");

    std::vector<ModelVolume*> parts;
    std::vector<uint8_t> page_model_exact;
    try {
        parts.reserve(object->volumes.size());
        for (ModelVolume* volume : object->volumes)
            if (volume != nullptr && volume->is_model_part())
                parts.push_back(volume);
        page_model_exact.assign(parts.size(), 0u);
    } catch (...) {
        return reject("volume_prepare");
    }
    if (parts.empty() || parts.size() != m_triangle_selectors.size())
        return reject("model_part_count_mismatch");

    for (size_t i = 0u; i < parts.size(); ++i) {
        if (m_triangle_selectors[i] == nullptr)
            return reject("selector_missing");
        const GpuPaintStrokeMeshResources* stroke = gpu_paint_stroke_mesh(
            static_cast<int>(i));
        const GpuPaintMeshResources* render = m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(static_cast<int>(i)) : nullptr;
        const auto residency = render != nullptr ?
            render->paged_store_residency : nullptr;
        const auto owner = residency != nullptr ?
            residency->canonical_store_owner() : nullptr;
        if (owner == nullptr)
            continue;
        const auto current = owner->current_page_baseline();
        // A sealed current Page or Store publication already proves the Model
        // annotation captured by Undo. Do not rebuild a selector just to erase
        // it; the reset below invalidates this exact authority after snapshot.
        if (stroke != nullptr && current.valid() &&
            gpu_paint_page_publication_current(*parts[i], *stroke, owner, current)) {
            page_model_exact[i] = 1u;
            continue;
        }
        if (owner->page_authority_active())
            return reject("page_model_projection_not_exact");
    }

    // A published Model needs no 8M-facet selector reconstruction merely to
    // be cleared. Unproven Store/Legacy volumes keep the exact selector gate.
    for (size_t i = 0u; i < parts.size(); ++i)
        if (!page_model_exact[i] &&
            !prepare_exact_legacy_selector_from_authority(
                static_cast<int>(i), "reset_snapshot_preflight", false))
            return reject("selector_preflight");
    // Keep authority intact while preparing the predecessor. The caller first
    // captures the proved Model snapshot, then the explicit reset boundary in
    // clear_gpu_paint_after_legacy_reset retires this target's owners. Ordinary
    // legacy demotion remains forbidden beside any retained Page/history.

    struct PreparedAnnotation {
        FacetsAnnotation* target = nullptr;
        TriangleSelector::TriangleSplittingData data;
        bool changed = false;
    };
    std::vector<PreparedAnnotation> prepared;
    try {
        prepared.reserve(parts.size());
        for (size_t i = 0u; i < parts.size(); ++i) {
            if (page_model_exact[i])
                continue;
            FacetsAnnotation& annotation = gpu_paint_target_annotation(*parts[i]);
            auto data = m_triangle_selectors[i]->serialize();
            const bool changed = data != annotation.get_data();
            prepared.push_back({&annotation, std::move(data), changed});
        }
    } catch (...) {
        return reject("annotation_prepare");
    }
    size_t updated = 0u;
    for (PreparedAnnotation& item : prepared)
        if (item.changed) {
            item.target->set_serialized_prevalidated(std::move(item.data), true);
            ++updated;
        }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_reset_snapshot"
            << " result=prepared"
            << " volume_count=" << parts.size()
            << " page_model_exact_count="
            << std::count(page_model_exact.begin(), page_model_exact.end(), 1u)
            << " published_model_exact_count="
            << std::count(page_model_exact.begin(), page_model_exact.end(), 1u)
            << " annotation_updated_count=" << updated
            << " model_snapshot_ready=1";
    });
    return true;
}

void GLGizmoPainterBase::clear_gpu_paint_after_legacy_reset()
{
    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    Model* model = object != nullptr ? object->get_model() : nullptr;
    const SurfacePaintAnnotationTarget target = gpu_paint_annotation_target();

    cancel_gpu_paint_preview_stroke();
    clear_gpu_paint_queue();
    reset_gpu_paint_finalization();
    m_button_down = Button::None;
    m_last_mouse_click = Vec2d::Zero();
    m_gpu_paint_cursor_hover_motion_active = false;
    if (m_paint_stroke_active)
        finish_stroke_profile("legacy_reset", 0u);

    // The Legacy reset which follows this helper changes the Model
    // annotation.  Drop the matching target's durable Authority record before
    // releasing local Phase-0/Phase-1 resources; otherwise a later resource
    // rebuild can restore the pre-reset Store and make the reset appear to
    // have failed.  demote_gpu_paint_hierarchy_authority() also cancels the
    // project compatibility producer and clears its negative cache.
    for (size_t i = 0; i < m_triangle_selectors.size(); ++i)
        (void)demote_gpu_paint_hierarchy_authority(
            static_cast<int>(i), "legacy_reset");

    // Explicit reset is a destructive target-local boundary. If ordinary
    // demotion rejected a stale/mismatched transient tuple, forget_volume()
    // can still retire the durable record by project/object/volume identity
    // and its stored mesh hash. This prevents a later Phase-1 rebuild from
    // restoring the value which the selector reset is about to erase.
    if (model != nullptr) {
        auto& registry = gpu_paint_authority_project_registry(target);
        for (ModelVolume* volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            GpuPaintAuthorityProjectReport report;
            (void)registry.forget_volume(
                model->id().id, object->id().id, volume->id().id, report);
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = target;
            key.project_identity = model->id().id;
            key.object_id = object->id().id;
            key.volume_id = volume->id().id;
            gpu_paint_invalidate_project_compatibility(key);
        }
    }

    release_gpu_paint_mesh_resources();

    // The inherited baseline is process-local and belongs to the old
    // annotation epoch. Keeping it after an erase-all lets a later
    // Inherited Store rebuild reintroduce colors that the Legacy selector just
    // removed. Drop only this painter's target; the other three annotations
    // are independent authorities on the same ModelVolume.
    if (object != nullptr) {
        for (ModelVolume* volume : object->volumes)
            if (volume != nullptr && volume->is_model_part())
                volume->gpu_paint_legacy_baseline(target) = {};
    }

    // History reconciliation is tied to the superseded annotation epoch. A
    // pending retry would otherwise make on_mouse() reject every new stroke
    // even though this explicit reset has already discarded that history.
    m_gpu_paint_history_reconcile_retry_pending = false;

    // release_gpu_paint_stroke_resources() clears this flag as part of the
    // generic teardown path.  A reset is followed by a new Legacy baseline,
    // so retain an explicit hand-off marker for an immediate next drag (which
    // may arrive before the next render frame has rebuilt resources).
    m_gpu_paint_phase1_reseed_pending = true;
}

bool GLGizmoPainterBase::gpu_paint_queue_recovery_source_ready(int mesh_idx)
{
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    auto* resources = gpu_paint_stroke_mesh(mesh_idx);
    const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    if (!render || !resources || !mirror) return false;
    // A damaged committed Page cannot be repaired by cancelling private work.
    // Use the same exact owner/revision proof as normal paint admission.
    if (render->paged_store_residency)
        return exact_installed_page_source(render, resources, mirror->commit_revision);
    return has_exact_hierarchy_authority(render, resources, *mirror);
}

void GLGizmoPainterBase::cancel_gpu_paint_preview_stroke()
{
    // A cancelled input image can never be used by a later stroke. A snapshot
    // already adopted by a checked Page publication belongs to that value.
    if (m_gpu_paint_resources && m_gpu_paint_renderer) {
        auto* mesh = m_gpu_paint_resources->mesh(m_gpu_paint_stroke_session.mesh_idx);
        if (mesh && !mesh->page_frame_snapshot.committed)
            m_gpu_paint_renderer->release_page_height_snapshot(*mesh);
    }
    reset_gpu_paint_working_preview_tick();
    m_gpu_paint_deferred_mouse_position = Vec2d::Zero();
    m_gpu_paint_deferred_mouse_pending = false;
    m_force_gpu_paint_endpoint_sample = false;
    // P4-W1: cancel reverses the first-touch journal while the exact producing
    // mesh/domain revision is still live. A failed or unavailable rollback
    // invalidates reuse and forces begin_stroke() to restore the full committed
    // CPU snapshot, so speculative labels can never cross the cancel boundary.
    if (m_gpu_paint_stroke_pipeline != nullptr) {
        GpuPaintStrokeMeshResources* stroke_mesh =
            m_gpu_paint_stroke_session.mesh_idx >= 0 ?
                gpu_paint_stroke_mesh(m_gpu_paint_stroke_session.mesh_idx) :
                nullptr;
        if (m_gpu_paint_stroke_session.active && stroke_mesh != nullptr)
            m_gpu_paint_stroke_pipeline->invalidate_preview_working_state(*stroke_mesh);
        // Cancellation discards private hierarchy work; the committed Store is unchanged.
        // P4H-W2 images and scratch are private to this stroke. Release them
        // even after end_stroke() cleared active; GL deletion is non-blocking
        // and cannot mutate the Phase-0 committed hierarchy or Store.
        const uint64_t memory_stroke = m_gpu_paint_stroke_session.stroke_id;
        const bool memory_cancelled = m_gpu_paint_stroke_session.active;
        if (stroke_mesh != nullptr) {
            gpu_paint_log_memory_snapshot(stroke_mesh->render_mesh_resources, stroke_mesh,
                memory_cancelled ? "cancel_before" : "commit_cleanup_before", memory_stroke,
                &m_gpu_paint_stroke_session);
            m_gpu_paint_stroke_pipeline->cancel_persistent_hierarchy_working(
                *stroke_mesh, m_gpu_paint_stroke_session);
        }
        m_gpu_paint_stroke_pipeline->clear_session(m_gpu_paint_stroke_session);
        if (stroke_mesh != nullptr)
            gpu_paint_log_memory_snapshot(stroke_mesh->render_mesh_resources, stroke_mesh,
                memory_cancelled ? "cancel_after" : "commit_cleanup_after", memory_stroke,
                &m_gpu_paint_stroke_session);
    } else {
        m_gpu_paint_stroke_session.reset();
    }
}

void GLGizmoPainterBase::sync_gpu_paint_state_full(int mesh_idx)
{
    if (m_gpu_paint_renderer == nullptr || m_gpu_paint_resources == nullptr || m_cpu_facet_state_mirror == nullptr)
        return;

    GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    if (mesh == nullptr || mesh_state == nullptr)
        return;

    update_gpu_paint_mesh_state(mesh_idx, *mesh_state);
    if (!mesh->enabled_for_mesh || mesh_state->selector_state_deferred)
        return;

    m_gpu_paint_renderer->upload_full_facet_states(*mesh, mesh_state->source_facet_states, &mesh_state->domain_cell_states);
    ++mesh->cpu_full_sync_count;
    mesh->last_cpu_sync_was_full = true;
}

void GLGizmoPainterBase::sync_gpu_paint_state_dirty(int mesh_idx, const std::vector<int>& dirty_source_facets)
{
    if (dirty_source_facets.empty() || m_gpu_paint_renderer == nullptr || m_gpu_paint_resources == nullptr || m_cpu_facet_state_mirror == nullptr)
        return;

    GpuPaintMeshResources* mesh = m_gpu_paint_resources->mesh(mesh_idx);
    const CpuFacetStateMirror::MeshState* mesh_state = m_cpu_facet_state_mirror->mesh(mesh_idx);
    if (mesh == nullptr || mesh_state == nullptr)
        return;

    update_gpu_paint_mesh_state(mesh_idx, *mesh_state);
    if (!mesh->enabled_for_mesh || mesh_state->selector_state_deferred)
        return;

    m_gpu_paint_renderer->upload_dirty_facet_states(*mesh, dirty_source_facets, mesh_state->source_facet_states, &mesh_state->domain_cell_states);
    ++mesh->cpu_dirty_sync_count;
    mesh->cpu_dirty_query_total += dirty_source_facets.size();
    mesh->last_cpu_dirty_query_count = dirty_source_facets.size();
    mesh->last_cpu_sync_was_full = false;
}

void GLGizmoPainterBase::request_selector_render_update(int mesh_idx, const std::vector<int>& dirty_chunks, const std::vector<int>& dirty_source_facets, bool paint_changed, bool has_render_change)
{
    if (mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()) || m_triangle_selectors[mesh_idx] == nullptr)
        return;

    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    const GpuPaintRenderPathState render_path = evaluate_gpu_first_display_state(mesh_idx);
    const bool use_gpu_direct = render_path == GpuPaintRenderPathState::GPU;

    selector->note_gpu_paint_route(
        m_paint_stroke_id,
        mesh_idx,
        use_gpu_direct ? "gpu_direct" : "cpu_fallback",
        render_path_state_name(render_path),
        dirty_chunks.size(),
        dirty_source_facets.size(),
        paint_changed,
        has_render_change,
        !dirty_source_facets.empty(),
        false,
        selector->has_gpu_fallback_render_sync_pending(),
        render_path == GpuPaintRenderPathState::MixedSourceFacetFallback);

    if (use_gpu_direct) {
        selector->defer_render_update_for_gpu_fallback(paint_changed);
        return;
    }

    if (!dirty_chunks.empty() || !dirty_source_facets.empty())
        selector->request_update_render_chunks(dirty_chunks, dirty_source_facets, paint_changed);
    else
        selector->request_update_render_data(paint_changed);
}

void GLGizmoPainterBase::schedule_gpu_paint_compatibility_publication()
{
    if (m_gpu_paint_compatibility_publish_queued || m_state != On ||
        m_c == nullptr || m_c->selection_info() == nullptr ||
        m_gpu_paint_stroke_session.active ||
        m_gpu_paint_finalization_state != GpuPaintFinalizationState::Idle)
        return;

    ModelObject* object = m_c->selection_info()->model_object();
    if (object == nullptr || object->get_model() == nullptr)
        return;
    const bool has_pending_candidate = std::any_of(
        m_gpu_paint_stroke_resources.begin(),
        m_gpu_paint_stroke_resources.end(),
        [](const GpuPaintStrokeMeshResources& resources) {
            return resources.hierarchy_compatibility_pending != nullptr &&
                !resources.hierarchy_compatibility_auto_publish_suppressed;
        });
    if (!has_pending_candidate)
        return;

    m_gpu_paint_compatibility_publish_queued = true;
    const uint64_t generation = m_gpu_paint_callback_generation;
    const uint64_t expected_project_id = object->get_model()->id().id;
    const uint64_t expected_object_id = object->id().id;
    const std::weak_ptr<uint8_t> lifetime =
        m_gpu_paint_finalization_lifetime;
    GLGizmoPainterBase* self = this;
    wxGetApp().CallAfter([
        self, lifetime, generation, expected_project_id,
        expected_object_id]() {
        // The weak token must be checked before dereferencing the non-owning
        // pointer. Generation mismatch means close/switch/rebuild already
        // cleared the old queue flag; an obsolete callback must not clear a new
        // generation's coalescing state.
        if (lifetime.expired() ||
            generation != self->m_gpu_paint_callback_generation)
            return;
        self->m_gpu_paint_compatibility_publish_queued = false;
        if (self->m_state != On || self->m_c == nullptr ||
            self->m_c->selection_info() == nullptr ||
            self->m_gpu_paint_stroke_session.active ||
            self->m_gpu_paint_finalization_state !=
                GpuPaintFinalizationState::Idle)
            return;
        ModelObject* current_object =
            self->m_c->selection_info()->model_object();
        if (current_object == nullptr || current_object->get_model() == nullptr ||
            current_object->get_model()->id().id != expected_project_id ||
            current_object->id().id != expected_object_id)
            return;

        size_t model_part_count = 0u;
        for (const ModelVolume* volume : current_object->volumes) {
            if (volume != nullptr && volume->is_model_part())
                ++model_part_count;
        }
        if (model_part_count != self->m_triangle_selectors.size() ||
            model_part_count != self->m_gpu_paint_stroke_resources.size() ||
            std::any_of(self->m_triangle_selectors.begin(),
                        self->m_triangle_selectors.end(),
                        [](const auto& selector) {
                            return selector == nullptr;
                        }))
            return;

        {
            // This callback exists solely to move already prepared compatibility
            // values across the Model boundary. The general MMU update routine
            // also serializes every Legacy sibling selector; doing that here
            // would put unrelated O(facet_count) work back onto the GUI thread
            // after the detached producer completed. Scope the narrow mode with
            // restoration so an exception cannot leak it into a later real
            // CPU/Legacy update or the render-dirty notifications below.
            struct ScopedPublicationOnly {
                bool& slot;
                bool previous;
                ~ScopedPublicationOnly() noexcept { slot = previous; }
            } publication_only{
                self->m_gpu_paint_compatibility_publication_only,
                self->m_gpu_paint_compatibility_publication_only};
            self->m_gpu_paint_compatibility_publication_only = true;
            self->update_model_object();
        }
        self->m_parent.set_as_dirty();
        self->m_parent.request_extra_frame();
    });
}

uint64_t GLGizmoPainterBase::gpu_paint_height_drain_display_stroke() const
{
    const auto& session = m_gpu_paint_stroke_session;
    const auto* mesh = m_gpu_paint_resources && session.mesh_idx >= 0 ?
        m_gpu_paint_resources->mesh(session.mesh_idx) : nullptr;
    const auto residency = mesh ? mesh->paged_store_residency : nullptr;
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    // An adopted queue item has its own queue id. Its frozen preview owner,
    // rather than that id, identifies the original accepted authority stroke.
    GpuPaintFrozenHeightQueueInput queued;
    queued.pending_count = m_gpu_paint_queue.pending.size();
    queued.executing_id = m_gpu_paint_queue.executing;
    queued.session_stroke = session.stroke_id;
    queued.session_mesh = session.mesh_idx;
    queued.session_mesh_revision = session.mesh_revision;
    if (!m_gpu_paint_queue.pending.empty() && m_gpu_paint_queue.pending.front()) {
        const auto& front = *m_gpu_paint_queue.pending.front();
        queued.front_id = front.id;
        queued.preview_owner_stroke = front.preview_owner_stroke_id;
        queued.queued_mesh = front.mesh_idx;
        queued.queued_mesh_revision = front.mesh_revision;
    }
    const bool own_queued_input = gpu_paint_frozen_height_queue_is_current(queued);
    const auto& preview = session.height_range_preview;
    GpuPaintFrozenHeightDisplayInput input;
    input.phase = m_gpu_paint_finalization_state;
    input.session_stroke = session.stroke_id;
    input.finalization_stroke = m_gpu_paint_finalization_stroke_id;
    input.enabled = page_height_frame_cache_enabled();
    input.gizmo_active = m_state == On;
    input.scope_matches = mesh && mesh->canonical_frame_cache_scope_isolated &&
        m_triangle_selectors.size() == 1u && m_parent.get_canvas_type() == GLCanvas3D::CanvasView3D;
    input.session_active = session.active;
    input.height_operation = session.working_operation == GpuPaintWorkingOperation::HeightRange;
    input.input_frozen = session.persistent_hierarchy_height_input_frozen;
    input.page_native = session.persistent_hierarchy_page_native_fast_path;
    input.page_published = m_gpu_paint_finalization_page_authority_published;
    input.working_failed = session.persistent_hierarchy_working_failed ||
        session.persistent_hierarchy_terminal_page_failed ||
        session.persistent_hierarchy_capacity_blocked || m_gpu_paint_queue.failed;
    input.history_pending = m_gpu_paint_history_reconcile_retry_pending ||
        m_gpu_paint_page_history_navigation_pending;
    input.additional_input = m_gpu_paint_queue.capturing != 0u ||
        (!m_gpu_paint_queue.pending.empty() && !own_queued_input) ||
        (mesh && !mesh->pending_input_words.empty());
    input.preview_valid = !preview.bands.empty() && preview.stroke_id == session.stroke_id &&
        preview.revision != 0u && preview.z_row.allFinite() &&
        surface_paint_state_code_is_valid(preview.target_state);
    input.exact_baseline = mesh && owner && !owner->page_authority_circuit_broken() &&
        session.mesh_revision == mesh->mesh_revision && session.domain_revision == mesh->domain_revision &&
        session.authority_page_baseline.valid() &&
        page_baseline_exact_match(owner->current_page_baseline(), session.authority_page_baseline) &&
        page_baseline_exact_match(residency->page_baseline(), session.authority_page_baseline);
    input.background_wait = m_gpu_paint_finalization_background_wait;
    input.current_height_tool = m_tool_type == ToolType::BRUSH &&
        m_cursor_type == TriangleSelector::HEIGHT_RANGE;
    const auto reason = gpu_paint_frozen_height_display_reason(input);
    const uint64_t signature = static_cast<uint64_t>(reason) |
        (static_cast<uint64_t>(input.phase) << 8u) |
        (static_cast<uint64_t>(m_tool_type) << 16u) |
        (static_cast<uint64_t>(m_cursor_type) << 24u) |
        (static_cast<uint64_t>(input.input_frozen) << 32u) |
        (static_cast<uint64_t>(input.background_wait) << 33u) |
        (static_cast<uint64_t>(input.page_published) << 34u) |
        (static_cast<uint64_t>(input.preview_valid) << 35u) |
        (static_cast<uint64_t>(input.exact_baseline) << 36u) |
        (static_cast<uint64_t>(input.additional_input) << 37u) |
        (static_cast<uint64_t>(input.working_failed) << 38u) |
        (static_cast<uint64_t>(input.history_pending) << 39u) |
        (static_cast<uint64_t>(input.scope_matches) << 40u);
    const bool diagnostic_scope = input.height_operation && session.stroke_id != 0u;
    const uint64_t diagnostic_stroke = diagnostic_scope ? session.stroke_id : 0u;
    if ((diagnostic_scope || m_gpu_paint_height_display_route_stroke != 0u) &&
        (m_gpu_paint_height_display_route_stroke != diagnostic_stroke ||
         m_gpu_paint_height_display_route_signature != signature)) {
        m_gpu_paint_height_display_route_stroke = diagnostic_stroke;
        m_gpu_paint_height_display_route_signature = signature;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_frozen_height_display_route stroke_id=" << session.stroke_id
                << " result=" << (reason == GpuPaintFrozenHeightDisplayReason::Ready ? "eligible" : "rejected")
                << " reason=" << gpu_paint_frozen_height_display_reason_name(reason)
                << " finalization_stroke=" << input.finalization_stroke
                << " finalization_state=" << static_cast<uint32_t>(input.phase)
                << " current_tool=" << static_cast<uint32_t>(m_tool_type)
                << " current_cursor=" << static_cast<uint32_t>(m_cursor_type)
                << " current_height_tool=" << input.current_height_tool
                << " background_wait=" << input.background_wait
                << " input_frozen=" << input.input_frozen << " page_published=" << input.page_published
                << " preview_valid=" << input.preview_valid << " exact_baseline=" << input.exact_baseline
                << " additional_input=" << input.additional_input
                << " working_failed=" << input.working_failed << " history_pending=" << input.history_pending
                << " scope_matches=" << input.scope_matches << " bands=" << preview.bands.size()
                << " preview_revision=" << preview.revision
                << " policy=sealed_session_before_atomic_page_v2 authority_mutated=0";
        });
    }
    return reason == GpuPaintFrozenHeightDisplayReason::Ready ? session.stroke_id : 0u;
}

uint64_t GLGizmoPainterBase::gpu_paint_immutable_wait_display_id() const
{
    if (m_state != On || m_gpu_paint_entry_abort_pending || m_gpu_paint_queue.failed ||
        m_gpu_paint_page_history_navigation_pending || m_gpu_paint_history_reconcile_retry_pending ||
        m_parent.get_canvas_type() != GLCanvas3D::CanvasView3D)
        return 0u;
    const auto& session = m_gpu_paint_stroke_session;
    if (m_gpu_paint_finalization_background_wait && m_gpu_paint_finalization_stroke_id != 0u) {
        if (m_gpu_paint_finalization_state == GpuPaintFinalizationState::PreparingCommittedDisplay)
            return m_gpu_paint_finalization_stroke_id;
        // Draining starts after accepted input is sealed. Later queued input,
        // camera and guide events still invalidate the canvas normally.
        if (m_gpu_paint_finalization_state == GpuPaintFinalizationState::Draining &&
            session.active && session.stroke_id == m_gpu_paint_finalization_stroke_id &&
            session.persistent_hierarchy_page_native_fast_path &&
            gpu_paint_working_operation_page_authority_enabled(session.working_operation) &&
            !session.persistent_hierarchy_working_failed &&
            !session.persistent_hierarchy_terminal_page_failed &&
            (session.working_operation != GpuPaintWorkingOperation::HeightRange ||
             session.persistent_hierarchy_height_input_frozen))
            return m_gpu_paint_finalization_stroke_id;
    }
    if (!m_gpu_paint_queue.pending.empty() && m_gpu_paint_queue.pending.front()) {
        const auto& front = *m_gpu_paint_queue.pending.front();
        if (front.sealed && (front.clear_all_cold_waiting || front.preparation_poll_after_us != 0u))
            return front.id | (uint64_t(1u) << 63u);
    }
    return 0u;
}

const GpuPaintHeightRangePreview* GLGizmoPainterBase::gpu_paint_height_preview_for_mesh(int mesh_idx) const
{
    const auto& session = m_gpu_paint_stroke_session;
    const auto* mesh = m_gpu_paint_resources != nullptr ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (!session.active || session.mesh_idx != mesh_idx || mesh == nullptr ||
        session.mesh_revision != mesh->mesh_revision || session.domain_revision != mesh->domain_revision ||
        session.working_operation != GpuPaintWorkingOperation::HeightRange ||
        session.persistent_hierarchy_working_failed || session.persistent_hierarchy_capacity_blocked ||
        m_gpu_paint_history_reconcile_retry_pending || session.height_range_preview.bands.empty() ||
        session.height_range_preview.stroke_id != session.stroke_id)
        return nullptr;
    return &session.height_range_preview;
}

bool GLGizmoPainterBase::release_gpu_paint_obsolete_legacy_geometry(int mesh_idx)
{
    if (mesh_idx < 0 || size_t(mesh_idx) >= m_triangle_selectors.size() ||
        !m_triangle_selectors[mesh_idx] || m_gpu_paint_stroke_session.active ||
        m_gpu_paint_page_history_navigation_pending || m_gpu_paint_history_reconcile_retry_pending)
        return false;
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const auto residency = render ? render->paged_store_residency : nullptr;
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
    if (!owner || !owner->page_authority_active() || owner->page_authority_circuit_broken() ||
        !baseline.valid() || baseline.default_state != SurfacePaintState::Unpainted ||
        !exact_installed_page_authority(render, gpu_paint_stroke_mesh(mesh_idx),
            baseline.revision.commit_revision) ||
        !m_parent.make_current_for_postinit())
        return false;
    // Keep the CPU selector, Page source and all Undo owners. Only its derived
    // legacy GL geometry is redundant while this exact Page owns the display.
    // Deletion need not immediately lower RSS: driver retirement is asynchronous.
    if (!m_triangle_selectors[mesh_idx]->discard_gpu_compact_replaced_geometry("page_close_memory_pressure"))
        return false;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_close_memory_reclaim result=derived_geometry_retired"
            << " mesh_idx=" << mesh_idx << " commit_revision=" << baseline.revision.commit_revision
            << " page_owner_retained=1 cpu_selector_retained=1 history_retained=1"
            << " driver_release_unmeasured=1";
    });
    return true;
}

void GLGizmoPainterBase::render_selector_mesh(int mesh_idx, const Transform3d& trafo_matrix) const
{
    // The queued abort returns to the retained scene. Never let an intervening
    // render silently materialize the deferred selector we just refused.
    if (m_gpu_paint_entry_abort_pending) return;
    if (mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()) || m_triangle_selectors[mesh_idx] == nullptr)
        return;

    // render_triangles() enters here with mm_gouraud already active. Resource
    // polling is allowed to submit compute work, but it must not replace that
    // outer draw program. Keep a local safety net as well as the runtime-level
    // restoration so a future helper cannot turn one update frame into a blank
    // model frame.
    auto* selector_render_shader = wxGetApp().get_current_shader();
    const GLuint selector_render_program = selector_render_shader != nullptr ?
        selector_render_shader->get_id() : 0u;
    const auto restore_selector_render_shader =
        [selector_render_shader, selector_render_program, mesh_idx](
            const char* boundary) {
            if (selector_render_shader == nullptr ||
                selector_render_program == 0u)
                return;

            GLint observed_program = 0;
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &observed_program);
            if (observed_program ==
                static_cast<GLint>(selector_render_program))
                return;

            selector_render_shader->start_using();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_render_shader_restore"
                    << " mesh_idx=" << mesh_idx
                    << " boundary=" << boundary
                    << " observed_program=" << observed_program
                    << " restored_program=" << selector_render_program;
            });
        };

    auto* self = const_cast<GLGizmoPainterBase*>(this);
    if (self->m_gpu_paint_entry_abort_pending) {
        restore_selector_render_shader("entry_rejected_before_rebuild");
        return;
    }
    self->ensure_gpu_paint_mesh_resources();
    self->ensure_gpu_paint_stroke_resources();
    if (self->m_gpu_paint_entry_abort_pending) {
        restore_selector_render_shader("entry_rejected");
        return;
    }

    update_gpu_paint_queue_preview(mesh_idx);
    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    GpuPaintMeshResources* mesh = (self->m_gpu_paint_resources != nullptr) ? self->m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const bool entry_handoff_pending = size_t(mesh_idx) < self->m_gpu_paint_entry_handoff_pending.size() &&
        self->m_gpu_paint_entry_handoff_pending[size_t(mesh_idx)];
    if (entry_handoff_pending || (size_t(mesh_idx) < self->m_gpu_paint_entry_imports.size() &&
        self->m_gpu_paint_entry_imports[size_t(mesh_idx)])) {
        if (mesh && self->m_gpu_paint_renderer) {
            mesh->last_render_used_gpu = false; mesh->last_render_provisional = true;
            const auto clipping = get_clipping_plane_data();
            const auto& camera = wxGetApp().plater()->get_camera();
            const GpuPaintIndexedBodyGuides guides {
                clipping.z_range, m_parent.is_using_slope(),
                -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg)),
                trafo_matrix.linear().inverse().transpose().cast<float>(),
                false, {0.f, 0.f}
            };
            self->m_gpu_paint_renderer->render_source_body_while_preparing(*mesh,
                selector->gpu_paint_palette(), trafo_matrix, camera.get_view_matrix(),
                camera.get_projection_matrix(), clipping.clp_dataf, guides);
            restore_selector_render_shader("entry_import_body");
        }
        return;
    }
    if (m_tool_type == ToolType::GAP_FILL)
        selector->set_gap_fill_transform(trafo_matrix);
    self->update_gpu_page_gap_preview(mesh_idx, trafo_matrix);
    if (mesh != nullptr) {
        mesh->canonical_frame_cache_scope_isolated = m_triangle_selectors.size() == 1u;
        const bool transient_height_display = m_gpu_height_preview_active ||
            gpu_paint_height_preview_for_mesh(mesh_idx) != nullptr || !mesh->pending_input_words.empty();
        // Pending brush input is a separate pass over the canonical baseline.
        // View/guide/Store changes are checked by the renderer's full signature.
        const bool canonical_baseline = mesh->committed_frame_cache_is_input_independent();
        const auto& committed_adoption =
            mesh->hover_frame_cache_adoption_receipt;
        // A height composite is captured while the stroke still owns the
        // transient display role, but Store publication can only arm it after
        // the asynchronous final transaction has completed. Preserve that
        // exact candidate across the intervening render frames. Full cache
        // invalidations clear the receipt, and the renderer still requires the
        // final Store identity plus the complete render-context signature.
        const bool committed_adoption_candidate =
            committed_adoption.pending ||
            (committed_adoption.captured_height_composite &&
             mesh->hover_frame_cache_valid &&
             mesh->hover_frame_cache_height_composite &&
             self->m_gpu_paint_stroke_session.active &&
             self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx &&
             self->m_gpu_paint_stroke_session.stroke_id ==
                 committed_adoption.height_stroke_id &&
             self->m_gpu_paint_stroke_session.working_operation ==
                 GpuPaintWorkingOperation::HeightRange &&
             (transient_height_display ||
              self->gpu_paint_finalization_active()));
        if (!mesh->page_frame_snapshot.valid && !canonical_baseline && !committed_adoption_candidate &&
            (mesh->height_preview_active != transient_height_display ||
             (transient_height_display &&
              !mesh->hover_frame_cache_transient_body &&
              !mesh->hover_frame_cache_height_composite)))
            mesh->hover_frame_cache_valid = false;
        mesh->height_preview_active = transient_height_display;
        mesh->last_render_path_state = evaluate_gpu_first_display_state(mesh_idx);
        mesh->last_render_used_gpu = false;
        mesh->last_render_provisional = false;
    }

    GpuPaintStrokeMeshResources* stroke_mesh =
        self->gpu_paint_stroke_mesh(mesh_idx);
    const auto render_fill_hover_contour = [&]() {
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (PageHoverTest::enabled() && m_tool_type == ToolType::BUCKET_FILL) {
            const bool extended_hover = PageHoverTest::cpu_page_predicates_enabled();
            const bool viewport_hover = !extended_hover || !wxGetApp().imgui()->want_mouse();
            if (m_tool_type == ToolType::BUCKET_FILL && (m_smart_fill_angle < 0.f || extended_hover) && viewport_hover)
                self->gizmo_event(SLAGizmoEventType::Moving, m_parent.get_local_mouse_position(), false, false, false);
            else if (extended_hover && !viewport_hover)
                PageHoverTest::cancel(this);
            const auto* object = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
            const ModelVolume* source_volume = nullptr;
            int source_index = 0;
            if (object) for (const auto* v : object->volumes)
                if (v->is_model_part() && source_index++ == mesh_idx) { source_volume = v; break; }
            if (source_volume) {
                const auto plane = get_clipping_plane_in_volume_coordinates(trafo_matrix);
                const Vec4f clip = plane.is_active() ? Vec4f(plane.normal.x(), plane.normal.y(), plane.normal.z(), -plane.offset) : Vec4f::Zero();
                const bool eligible = m_tool_type == ToolType::BUCKET_FILL && (m_smart_fill_angle < 0.f || extended_hover) && viewport_hover &&
                    m_rr.mesh_id == mesh_idx && !self->m_gpu_paint_stroke_session.active && !self->m_paint_stroke_active &&
                    self->m_gpu_paint_queue.pending.empty() && !self->gpu_paint_finalization_active() && !self->m_gpu_paint_history_reconcile_retry_pending;
                PageHoverTest::render(this, mesh_idx, mesh, source_volume->mesh(), selector->get_neighbors(), trafo_matrix, clip, eligible,
                    stroke_mesh ? stroke_mesh->facet_topology : nullptr, source_volume->mesh_ptr(), m_smart_fill_angle,
                    m_c->object_clipper()->get_position());
                if (PageHoverTest::pending()) { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
                return;
            }
        }
#endif
        if (self->render_gpu_page_fill_contour(mesh_idx, trafo_matrix))
            return;

        if (!(m_tool_type == ToolType::BUCKET_FILL ||
              m_tool_type == ToolType::SMART_FILL ||
              (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER)) ||
            m_rr.mesh_id != mesh_idx ||
            self->m_gpu_paint_stroke_session.active || self->m_paint_stroke_active ||
            !self->m_gpu_paint_queue.pending.empty() || self->gpu_paint_finalization_active() ||
            self->m_gpu_paint_history_reconcile_retry_pending || (selector->has_deferred_state() || selector->source_geometry_deferred()))
            return;
        const auto residency = mesh != nullptr ?
            (mesh->paged_store_residency != nullptr ?
                mesh->paged_store_residency :
                mesh->page_authority_residency_pending) : nullptr;
        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
        const auto page = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        const auto selector_matches_authority = [&]() {
            if (stroke_mesh != nullptr && stroke_mesh->sparse_hierarchy_store.initialized &&
                (!stroke_mesh->legacy_display_selector_valid ||
                 stroke_mesh->legacy_display_selector_revision != stroke_mesh->sparse_hierarchy_store.store.revision() ||
                 stroke_mesh->legacy_display_store_identity != stroke_mesh->sparse_hierarchy_store.store.identity() ||
                 stroke_mesh->legacy_display_selector_address != selector ||
                 stroke_mesh->legacy_display_selector_content_revision != selector->fill_region_revision()))
                return false;
            return !owner || !(owner->page_authority_active() || page.page_authority) ||
                (page.valid() && stroke_mesh != nullptr && stroke_mesh->legacy_display_selector_valid &&
                 stroke_mesh->legacy_display_selector_revision == page.revision &&
                 stroke_mesh->legacy_display_selector_address == selector &&
                 stroke_mesh->legacy_display_selector_content_revision == selector->fill_region_revision() &&
                 (!page.compatibility_identity_available ||
                  stroke_mesh->legacy_display_store_identity == page.compatibility_identity));
        };
        // Page commits and history switches can retain an older selector.
        // Repair its read-only projection before testing whether it may draw.
        if (!selector_matches_authority())
            self->m_seed_fill_last_mesh_id = -1;
        const bool hover_refreshed = m_seed_fill_last_mesh_id != mesh_idx;
        if (hover_refreshed) {
            self->gizmo_event(SLAGizmoEventType::Moving, m_parent.get_local_mouse_position(),
                false, false, false);
            if (m_rr.mesh_id != mesh_idx || m_seed_fill_last_mesh_id != mesh_idx ||
                !selector_matches_authority())
                return;
        }
        selector->render_compact_paint_contour(trafo_matrix);
        if (hover_refreshed)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_fill_hover_render result=refreshed"
                    << " mesh_idx=" << mesh_idx
                    << " selector_revision=" << selector->fill_region_revision()
                    << " selection_revision=" << selector->seed_fill_selection_revision()
                    << " page_commit_revision=" << page.revision.commit_revision
                    << " authority_mutated=0 model_mutated=0";
            });
    };
    if (!self->m_gpu_paint_history_reconcile_retry_pending &&
        std::any_of(self->m_gpu_paint_stroke_resources.begin(),
                    self->m_gpu_paint_stroke_resources.end(),
                    [](const GpuPaintStrokeMeshResources& resources) {
                        return resources.hierarchy_compatibility_lane_wait
                            .valid();
                    })) {
        // close() intentionally drops queued GUI callbacks but does not own the
        // detached worker. Re-arm observation on the next open render from the
        // retained ticket; no authority or task is recreated here.
        self->m_gpu_paint_history_reconcile_retry_pending = true;
    }
    bool history_retry_waiting_for_worker = false;
    if (self->m_gpu_paint_history_reconcile_retry_pending) {
        // Undo/Redo has already installed another Model snapshot. Retire every
        // candidate derived from the superseded baseline before the ordinary
        // heartbeat below gets any chance to install it. Cancellation is
        // cooperative and non-blocking; retain each task until poll observes a
        // terminal state so the keyed producer lane cannot be mistaken for an
        // authority failure.
        for (GpuPaintStrokeMeshResources& retry_stroke :
             self->m_gpu_paint_stroke_resources) {
            retry_stroke.hierarchy_compatibility_pending.reset();
            retry_stroke.hierarchy_compatibility_auto_publish_suppressed =
                false;
            if (retry_stroke
                    .hierarchy_compatibility_history_materialization.valid()) {
                GpuPaintHierarchyCompatibilityMaterializationSnapshot
                    history_observation;
                const GpuPaintHierarchyCompatibilityPrewarmStatus
                    history_status =
                        gpu_paint_poll_hierarchy_compatibility_materialization(
                            retry_stroke
                                .hierarchy_compatibility_history_materialization,
                            history_observation);
                // History owns this task. Render frames only maintain its
                // heartbeat; the serialized reconciliation path alone may
                // cancel, consume, or publish the terminal result.
                if (history_status ==
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Running)
                    history_retry_waiting_for_worker = true;
            }
            if (retry_stroke.hierarchy_compatibility_lane_wait.valid()) {
                const GpuPaintHierarchyCompatibilityLaneStatus lane_status =
                    gpu_paint_poll_hierarchy_compatibility_lane(
                        retry_stroke.hierarchy_compatibility_lane_wait);
                if (lane_status ==
                    GpuPaintHierarchyCompatibilityLaneStatus::Busy) {
                    history_retry_waiting_for_worker = true;
                } else {
                    // Invalid is not proof of an executing producer. Retire the
                    // observation just like Idle so a rare mutex/system error
                    // cannot create an endless render heartbeat.
                    retry_stroke.hierarchy_compatibility_lane_wait.reset();
                }
            }
            if (!retry_stroke.hierarchy_compatibility_materialization.valid())
                continue;
            GpuPaintHierarchyCompatibilityMaterializationSnapshot observation;
            const GpuPaintHierarchyCompatibilityPrewarmStatus retry_status =
                gpu_paint_poll_hierarchy_compatibility_materialization(
                    retry_stroke.hierarchy_compatibility_materialization,
                    observation);
            if (retry_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                retry_stroke.hierarchy_compatibility_materialization
                    .request_cancel();
                history_retry_waiting_for_worker = true;
            } else {
                // Ready/Failed is terminal and the worker has released the
                // lane. Discard the obsolete private value; neither Store nor
                // Model annotation is touched.
                retry_stroke.hierarchy_compatibility_materialization.reset();
            }
        }
        if (history_retry_waiting_for_worker) {
            self->m_parent.set_as_dirty();
            self->m_parent.request_extra_frame();
        }
    }
    // ClearAll can replace an Inherited Page value with Unpainted while its
    // old CPU projection is still retained for Undo. Render the Page default.
    const auto display_page_baseline = mesh && mesh->paged_store_residency ?
        mesh->paged_store_residency->page_baseline() : GpuPaintCanonicalPageBaseline {};
    const bool exact_legacy_baseline_overlay = display_page_baseline.valid() ?
        display_page_baseline.default_state == SurfacePaintState::Inherited :
        (stroke_mesh != nullptr && stroke_mesh->sparse_hierarchy_store.initialized &&
         stroke_mesh->sparse_hierarchy_store.store.hierarchy().default_state() == SurfacePaintState::Inherited);
    const bool compatibility_store_current = !display_page_baseline.valid() ||
        !display_page_baseline.page_authority ||
        (stroke_mesh && stroke_mesh->sparse_hierarchy_store.initialized &&
         stroke_mesh->sparse_hierarchy_store.store.revision() == display_page_baseline.revision);
    if (stroke_mesh && (exact_legacy_baseline_overlay || !compatibility_store_current))
        stroke_mesh->hierarchy_compatibility_exact_autostart_pending = false;
    bool exact_legacy_baseline_rendered = false;
    if (stroke_mesh != nullptr &&
        stroke_mesh->hierarchy_compatibility_prewarm.valid()) {
        GpuPaintHierarchyCompatibilityPrewarmSnapshot snapshot;
        const GpuPaintHierarchyCompatibilityPrewarmStatus status =
            gpu_paint_poll_hierarchy_compatibility_prewarm(
                stroke_mesh->hierarchy_compatibility_prewarm, snapshot);
        if (status ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
            // Prewarm is detached and never blocks this render. Keep exactly a
            // frame heartbeat so a restored Store can chain into its exact
            // producer as soon as the keyed topology task is terminal.
            if (!self->m_gpu_paint_finalization_background_wait) {
                self->m_parent.set_as_dirty();
                self->m_parent.request_extra_frame();
            }
        } else if (status ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) {
            const GpuPaintHierarchyCompatibilityStatus install_status =
                gpu_paint_install_hierarchy_compatibility_prewarm(
                    stroke_mesh->hierarchy_compatibility, snapshot);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_prewarm_publish"
                    << " result="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           install_status)
                    << " mesh_idx=" << mesh_idx
                    << " facet_count=" << snapshot.facet_count
                    << " topology_us=" << snapshot.topology_us
                    << " canonical_us=" << snapshot.canonical_us
                    << " background_total_us=" << snapshot.total_us
                    << " gui_install_constant_time=1";
            });
            if (install_status ==
                    GpuPaintHierarchyCompatibilityStatus::Prepared &&
                stroke_mesh->sparse_hierarchy_store.initialized &&
                !exact_legacy_baseline_overlay && compatibility_store_current &&
                stroke_mesh->hierarchy_compatibility
                    .requires_compatibility_publication())
                stroke_mesh->hierarchy_compatibility_exact_autostart_pending =
                    true;
            stroke_mesh->hierarchy_compatibility_prewarm.reset();
        } else if (status ==
                   GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_prewarm_publish"
                    << " result=failed"
                    << " mesh_idx=" << mesh_idx
                    << " facet_count=" << snapshot.facet_count
                    << " materialization_result="
                    << static_cast<uint32_t>(snapshot.result)
                    << " retry_policy=explicit_consumer_only"
                    << " gui_materialization=0";
            });
            stroke_mesh->hierarchy_compatibility_prewarm.reset();
        }
    }

    if (stroke_mesh != nullptr &&
        !exact_legacy_baseline_overlay && compatibility_store_current &&
        stroke_mesh->hierarchy_compatibility_exact_autostart_pending &&
        !self->m_gpu_paint_history_reconcile_retry_pending &&
        !self->m_gpu_paint_stroke_session.active &&
        self->m_gpu_paint_finalization_state ==
            GpuPaintFinalizationState::Idle &&
        !stroke_mesh->hierarchy_compatibility_materialization.valid() &&
        stroke_mesh->hierarchy_compatibility_pending == nullptr) {
        ModelObject* current_object =
            self->m_c != nullptr &&
                    self->m_c->selection_info() != nullptr ?
                self->m_c->selection_info()->model_object() : nullptr;
        ModelVolume* current_volume = nullptr;
        if (current_object != nullptr) {
            for (ModelVolume* volume : current_object->volumes) {
                if (volume != nullptr && volume->is_model_part() &&
                    volume->id().id ==
                        stroke_mesh->authority_mesh_hash_volume_id) {
                    current_volume = volume;
                    break;
                }
            }
        }
        if (current_volume != nullptr) {
            // Consume the one-shot before driving. A hard allocation/topology
            // rejection must not become an infinite render retry; save/slice
            // remains fail-closed and may explicitly request another attempt.
            stroke_mesh->hierarchy_compatibility_exact_autostart_pending =
                false;
            const bool accepted = self->
                drive_gpu_paint_hierarchy_compatibility_producer(
                    mesh_idx, *current_volume, "render_prewarm_chain");
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_autostart"
                    << " mesh_idx=" << mesh_idx
                    << " volume_id=" << current_volume->id().id
                    << " result=" << (accepted ? "accepted" : "rejected")
                    << " active_stroke=0 finalization=idle"
                    << " gui_materialization=0";
            });
        }
    }

    if (!self->m_gpu_paint_history_reconcile_retry_pending &&
        stroke_mesh != nullptr &&
        stroke_mesh->hierarchy_compatibility_pending != nullptr) {
        const ModelObject* current_object =
            self->m_c != nullptr &&
                    self->m_c->selection_info() != nullptr ?
                self->m_c->selection_info()->model_object() : nullptr;
        const ModelVolume* current_volume = nullptr;
        if (current_object != nullptr) {
            for (const ModelVolume* volume : current_object->volumes) {
                if (volume != nullptr && volume->is_model_part() &&
                    volume->id().id ==
                        stroke_mesh->authority_mesh_hash_volume_id) {
                    current_volume = volume;
                    break;
                }
            }
        }
        const GpuPaintHierarchyCompatibilityCandidate& pending =
            *stroke_mesh->hierarchy_compatibility_pending;
        const bool pending_still_exact =
            compatibility_store_current && current_volume != nullptr && pending.ready() &&
            stroke_mesh->sparse_hierarchy_store.initialized &&
            pending.volume_id() == current_volume->id().id &&
            pending.mesh_hash() == stroke_mesh->authority_mesh_hash &&
            pending.revision() ==
                stroke_mesh->sparse_hierarchy_store.store.revision() &&
            pending.store_identity() ==
                stroke_mesh->sparse_hierarchy_store.store.identity() &&
            pending.source_annotation_timestamp() != 0u &&
            pending.source_annotation_timestamp() ==
                gpu_paint_target_annotation(*current_volume).timestamp();
        if (pending_still_exact) {
            if (!stroke_mesh->
                    hierarchy_compatibility_auto_publish_suppressed) {
                if (!self->m_gpu_paint_stroke_session.active &&
                    self->m_gpu_paint_finalization_state ==
                        GpuPaintFinalizationState::Idle) {
                    self->schedule_gpu_paint_compatibility_publication();
                } else {
                    // Keep the immutable candidate private while a
                    // latency-sensitive stroke owns the interaction. A later
                    // idle frame either publishes this exact tuple or discards
                    // it after a newer Store revision wins; no Model/selector
                    // work runs during dragging.
                    if (!self->m_gpu_paint_finalization_background_wait) {
                        self->m_parent.set_as_dirty();
                        self->m_parent.request_extra_frame();
                    }
                }
            }
        } else {
            stroke_mesh->hierarchy_compatibility_pending.reset();
            stroke_mesh->hierarchy_compatibility_auto_publish_suppressed =
                false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_pending_requeue"
                    << " mesh_idx=" << mesh_idx
                    << " result=stale_discarded"
                    << " authority_retained=1 model_mutated=0";
            });
        }
    }

    // Close owns terminal success/failure. Consuming/resetting a failed task
    // here makes its next tick restart the same conversion indefinitely.
    if (!self->m_gpu_paint_history_reconcile_retry_pending &&
        self->m_gpu_paint_page_close == nullptr &&
        stroke_mesh != nullptr &&
        stroke_mesh->hierarchy_compatibility_materialization.valid()) {
        std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
        GpuPaintHierarchyCompatibilityReport report;
        uint64_t background_total_us = 0u;
        const GpuPaintHierarchyCompatibilityPrewarmStatus status =
            gpu_paint_take_hierarchy_compatibility_materialization(
                stroke_mesh->hierarchy_compatibility_materialization,
                candidate, report, background_total_us);
        if (status ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
            // Polling never waits on the worker. Keep a render heartbeat until
            // the immutable result reaches a terminal state, returning to the
            // wx event loop between every check.
            if (!self->m_gpu_paint_finalization_background_wait) {
                self->m_parent.set_as_dirty();
                self->m_parent.request_extra_frame();
            }
        } else if (status ==
                       GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
                   status ==
                       GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
            const SurfacePaintSparseStructuralStore& current_store =
                stroke_mesh->sparse_hierarchy_store.store;
            const ModelObject* current_object =
                self->m_c != nullptr &&
                        self->m_c->selection_info() != nullptr ?
                    self->m_c->selection_info()->model_object() : nullptr;
            const ModelVolume* current_volume = nullptr;
            if (current_object != nullptr) {
                for (const ModelVolume* volume : current_object->volumes) {
                    if (volume != nullptr && volume->is_model_part() &&
                        volume->id().id ==
                            stroke_mesh->authority_mesh_hash_volume_id) {
                        current_volume = volume;
                        break;
                    }
                }
            }
            const bool candidate_matches_current =
                compatibility_store_current && status ==
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
                candidate != nullptr && candidate->ready() &&
                current_volume != nullptr &&
                candidate->volume_id() ==
                    stroke_mesh->authority_mesh_hash_volume_id &&
                candidate->mesh_hash() == stroke_mesh->authority_mesh_hash &&
                candidate->revision() == current_store.revision() &&
                candidate->store_identity() == current_store.identity() &&
                candidate->source_annotation_timestamp() != 0u &&
                candidate->source_annotation_timestamp() ==
                    gpu_paint_target_annotation(*current_volume).timestamp();
            const SurfacePaintCompatibilityBarrierToken* published_barrier =
                stroke_mesh->hierarchy_compatibility
                    .published_barrier_token();
            const bool already_published = candidate_matches_current &&
                published_barrier != nullptr &&
                *published_barrier == candidate->barrier_token();
            if (candidate_matches_current && !already_published) {
                // This is the sole worker-to-GUI ownership transfer. No plan or
                // selector vector is copied. update_model_object() is queued so
                // Model mutation cannot occur inside an active render pass; the
                // originating paint action's TakeSnapshot has already closed.
                stroke_mesh->hierarchy_compatibility_pending =
                    std::move(candidate);
                stroke_mesh->hierarchy_compatibility_auto_publish_suppressed =
                    false;
                if (!self->m_gpu_paint_stroke_session.active &&
                    self->m_gpu_paint_finalization_state ==
                        GpuPaintFinalizationState::Idle) {
                    self->schedule_gpu_paint_compatibility_publication();
                } else {
                    // Publication mutates Model and may serialize Legacy sibling
                    // volumes. Defer that GUI work until the stroke transaction
                    // is completely idle; the private candidate remains exact.
                    if (!self->m_gpu_paint_finalization_background_wait) {
                        self->m_parent.set_as_dirty();
                        self->m_parent.request_extra_frame();
                    }
                }
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_compatibility_background_complete"
                    << " mesh_idx=" << mesh_idx
                    << " volume_id="
                    << stroke_mesh->authority_mesh_hash_volume_id
                    << " current_commit_revision="
                    << current_store.revision().commit_revision
                    << " result="
                    << (already_published ? "already_published" :
                        candidate_matches_current ? "installed" :
                        status == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed ?
                            "failed" : "stale_discarded")
                    << " prepare_status="
                    << gpu_paint_hierarchy_compatibility_status_name(
                           report.status)
                    << " background_total_us=" << background_total_us
                    << " gui_install_constant_time=1"
                    << " latest_revision_wins=1";
            });
            stroke_mesh->hierarchy_compatibility_materialization.reset();
        }
    }
    if (self->m_gpu_paint_history_reconcile_retry_pending &&
        !history_retry_waiting_for_worker &&
        !self->m_gpu_paint_history_reconcile_retry_queued) {
        // Repainting alone never invokes GLGizmosManager::update_data(). Queue
        // exactly one owner-thread retry after all cancelled workers are
        // terminal. The callback rechecks the flag because gizmo close or a
        // different reconciliation may have completed before it runs.
        ModelObject* retry_object =
            self->m_c != nullptr &&
                    self->m_c->selection_info() != nullptr ?
                self->m_c->selection_info()->model_object() : nullptr;
        if (retry_object != nullptr && retry_object->get_model() != nullptr) {
            self->m_gpu_paint_history_reconcile_retry_queued = true;
            const std::weak_ptr<uint8_t> lifetime =
                self->m_gpu_paint_finalization_lifetime;
            const uint64_t generation =
                self->m_gpu_paint_callback_generation;
            const uint64_t expected_project_id =
                retry_object->get_model()->id().id;
            const uint64_t expected_object_id = retry_object->id().id;
            wxGetApp().CallAfter([
                self, lifetime, generation, expected_project_id,
                expected_object_id]() {
                if (lifetime.expired() ||
                    generation != self->m_gpu_paint_callback_generation)
                    return;
                self->m_gpu_paint_history_reconcile_retry_queued = false;
                if (!self->m_gpu_paint_history_reconcile_retry_pending ||
                    self->m_state != On || self->m_c == nullptr ||
                    self->m_c->selection_info() == nullptr)
                    return;
                const ModelObject* current_object =
                    self->m_c->selection_info()->model_object();
                if (current_object == nullptr ||
                    current_object->get_model() == nullptr ||
                    current_object->get_model()->id().id !=
                        expected_project_id ||
                    current_object->id().id != expected_object_id)
                    return;
                self->m_parent.get_gizmos_manager().update_data();
            });
        }
    }
    if (mesh && mesh->paged_store_residency &&
        mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) {
        (void)gpu_paint_mesh_hierarchy_view(*mesh);
        if (mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending &&
            !self->m_gpu_paint_finalization_background_wait) {
            self->m_parent.set_as_dirty();
            self->m_parent.request_extra_frame();
        }
    }
    // Poll an active working view before the outer renderer gate. Normally the
    // committed Phase-0 qualification admits the mesh and the old in-branch
    // poll was sufficient. A zero-copy direct commit deliberately invalidates
    // that flat qualification, however, because READY+COW itself becomes the
    // exact committed baseline. The following stroke can therefore be active
    // and fully resident while can_use_gpu_first_display() still reports
    // SparsePreviewNotReady. Polling once here closes that gate mismatch and the
    // same value is reused below; no extra GL query, upload, copy or wait is
    // added to a rendered frame.
    const bool active_working_request =
        self->m_gpu_paint_stroke_session.active &&
        self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx &&
        self->m_gpu_paint_stroke_session
            .persistent_hierarchy_working_requested &&
        stroke_mesh != nullptr &&
        self->m_gpu_paint_stroke_pipeline != nullptr;
    GpuPaintPersistentHierarchyGlView pre_gate_working_view;
    bool pre_gate_working_view_polled = false;
    if (active_working_request) {
        // The queue owns intermediate-window progress. Finalization owns the
        // last window only while its wakeup is armed; if admission fails, keep
        // the established render-driven poll available as the fallback.
        const bool queue_owns_region_progress =
            self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle &&
            self->gpu_paint_region_drain_active();
        pre_gate_working_view = (self->m_gpu_paint_finalization_background_wait ||
                                queue_owns_region_progress) ?
            gpu_paint_persistent_hierarchy_working_last_ready_view(
                stroke_mesh->persistent_hierarchy_working) :
            self->m_gpu_paint_stroke_pipeline->
                poll_persistent_hierarchy_working_preview(
                    *stroke_mesh, self->m_gpu_paint_stroke_session);
        pre_gate_working_view_polled = true;
        const GpuPaintStrokeSession& working_session =
            self->m_gpu_paint_stroke_session;
        const bool publication_pending =
            working_session.persistent_hierarchy_latest_wire_pending ||
            working_session.persistent_hierarchy_latest_ready_serial <
                working_session.persistent_hierarchy_update_serial;
        if (publication_pending &&
            !self->gpu_paint_finalization_active())
            self->schedule_gpu_paint_working_preview_tick();
        else if (!publication_pending)
            self->reset_gpu_paint_working_preview_tick();
    }

    // Finalization is a transaction/liveness concern, not a renderer-path
    // qualification concern. Advance it before can_use_gpu_first_display() so
    // a transient shader or renderer qualification failure cannot strand the
    // transaction in Draining. The active-stroke poll above is also the only
    // poll used by finalization on this frame.
    if (gpu_paint_finalization_can_tick(self->m_gpu_paint_finalization_state) &&
        !self->m_gpu_paint_finalization_background_wait &&
        self->m_gpu_paint_finalization_mesh_idx == mesh_idx) {
        self->advance_gpu_paint_finalization(
            mesh_idx, pre_gate_working_view);
        // Finalization can publish a flattening checkpoint and retire the GL
        // buffers referenced by the view polled above, even while private-next
        // remains Pending. Acquire the current READY tuple without another
        // poll/dispatch before any renderer qualification or draw uses it.
        pre_gate_working_view = self->m_gpu_paint_stroke_session.active &&
                stroke_mesh != nullptr ?
            gpu_paint_persistent_hierarchy_working_last_ready_view(
                stroke_mesh->persistent_hierarchy_working) :
            GpuPaintPersistentHierarchyGlView {};
    }

    // Finalization can publish Page authority and mark a queued input as
    // committed inside this render. Refresh before building any cache/draw
    // decision; otherwise the same completed footprint survives for one frame
    // and forces a second full Page sweep. The revision check is O(1) when
    // finalization did not change anything. Successor input remains visible.
    update_gpu_paint_queue_preview(mesh_idx);
    if (mesh)
        mesh->height_preview_active = m_gpu_height_preview_active ||
            gpu_paint_height_preview_for_mesh(mesh_idx) != nullptr || !mesh->pending_input_words.empty();

    // Prepare the current rendered model part when the fill tool becomes idle,
    // without waiting for a raycast hit. Keep the existing per-part render scope;
    // this does not choose a seed, edit a volume, or widen display admission.
    bool test_page_hover = false;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    // The armed experiment also owns the brief bucket-tool UI transition
    // before its same-color radio is selected; do not start a legacy prewarm.
    test_page_hover = PageHoverTest::enabled() && m_tool_type == ToolType::BUCKET_FILL;
#endif
    const bool page_fill_route = test_page_hover || self->gpu_page_region_tool_available(mesh_idx);
    const bool bucket_tool_idle = !page_fill_route && self->m_state == On &&
        m_tool_type == ToolType::BUCKET_FILL && mesh != nullptr && stroke_mesh != nullptr &&
        !self->m_gpu_paint_stroke_session.active && !self->m_paint_stroke_active &&
        self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle &&
        !self->m_gpu_paint_finalization_background_wait &&
        self->m_gpu_paint_queue.pending.empty() && !self->m_gpu_paint_queue.capturing &&
        !self->m_gpu_paint_page_history_navigation_pending &&
        !self->m_gpu_paint_history_reconcile_retry_pending;
    if (!bucket_tool_idle && selector->gpu_fill_preview_pending())
        selector->discard_gpu_fill_preview();
    if (bucket_tool_idle) {
        bool deferred = false;
        bool projection_ready = stroke_mesh->sparse_hierarchy_store.initialized;
        const auto residency = mesh->paged_store_residency;
        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
        if (mesh->page_authority_residency_pending != nullptr) {
            projection_ready = false;
        } else if (owner != nullptr) {
            const auto page = owner->current_page_baseline();
            const auto* mirror = self->m_cpu_facet_state_mirror != nullptr ?
                self->m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
            projection_ready = exact_installed_page_source(mesh, stroke_mesh,
                page.revision.commit_revision) && mirror != nullptr &&
                mirror->commit_revision == page.revision.commit_revision;
            if (projection_ready) {
                const auto value = owner->current();
                const auto& local = stroke_mesh->sparse_hierarchy_store;
                // Page-only receipts acquire their verified hierarchy from the
                // projection worker. Its shared owner proves reuse even when the
                // Page receipt itself has no compatibility Store identity.
                const bool store_exact = local.initialized && local.facet_count == page.root_count &&
                    local.store.revision() == page.revision &&
                    local.store.hierarchy().default_state() == page.default_state &&
                    ((page.compatibility_identity_available &&
                      local.store.identity() == page.compatibility_identity) ||
                     (!page.compatibility_identity_available &&
                      ((page.receipt == nullptr && local.store.hierarchy().explicit_node_count() == 0u) ||
                       (value != nullptr && value->matches(page.revision, page.semantic_identity) &&
                        value->cpu_hierarchy_owner() == local.store.hierarchy_shared()))));
                if (!store_exact)
                    projection_ready = self->ensure_gpu_paint_region_store_projection(mesh_idx, &deferred);
            }
        } else {
            // A pristine Legacy model may have neither a Page nor a CPU Store.
            // Its complete live selector still crosses the ordinary project
            // registry/not-required preflight below before preparation starts.
            projection_ready = residency == nullptr && !(selector->has_deferred_state() || selector->source_geometry_deferred());
        }
        if (!projection_ready && selector->gpu_fill_preview_pending())
            selector->discard_gpu_fill_preview();
        if (projection_ready && self->prepare_exact_legacy_selector_from_authority(
                mesh_idx, "legacy_tool_display", false, &deferred) && !(selector->has_deferred_state() || selector->source_geometry_deferred())) {
            const bool was_pending = selector->gpu_fill_preview_pending();
            const uint64_t selection_before = selector->seed_fill_selection_revision();
            const auto status = selector->prepare_gpu_fill_for_tool(m_smart_fill_angle);
            if (m_rr.mesh_id == mesh_idx &&
                (status == GpuPaintFillStepStatus::Pending ||
                 selector->seed_fill_selection_revision() != selection_before))
                self->m_seed_fill_last_mesh_id = -1;
            if (status == GpuPaintFillStepStatus::Pending)
                deferred = true;
            if ((status == GpuPaintFillStepStatus::Pending && !was_pending) ||
                (status != GpuPaintFillStepStatus::Pending && was_pending)) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_fill_tool_prewarm mesh_idx=" << mesh_idx
                        << " result=" << (status == GpuPaintFillStepStatus::Pending ? "pending" :
                            status == GpuPaintFillStepStatus::Complete ? "ready" : "failed")
                        << " source=legacy_tool_display selector_revision=" << selector->fill_region_revision()
                        << " topology_revision=" << selector->fill_region_topology_revision()
                        << " angle=" << m_smart_fill_angle
                        << " hover_seed_required=0 authority_mutated=0";
                });
            }
        }
        if (deferred) {
            self->m_parent.set_as_dirty();
            self->m_parent.request_extra_frame();
        }
        // Component preparation may submit compute while mm_gouraud is active.
        // Restore that outer draw program before the Page or selector body draw.
        restore_selector_render_shader("bucket_tool_prepare");
        if (mesh != nullptr)
            mesh->last_render_path_state = self->evaluate_gpu_first_display_state(mesh_idx);
    } else if (!page_fill_route && self->gpu_paint_tool_uses_legacy_selector() &&
        stroke_mesh != nullptr && stroke_mesh->sparse_hierarchy_store.initialized &&
        !legacy_display_selector_matches_authority(stroke_mesh) &&
        !self->m_gpu_paint_stroke_session.active &&
        self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle &&
        (!stroke_mesh->hierarchy_compatibility.requires_compatibility_publication() ||
         [&]() {
             // requires_compatibility_publication is a lifetime obligation,
             // not a pending-work flag. A matching barrier proves completion.
             const auto* barrier = stroke_mesh->hierarchy_compatibility.published_barrier_token();
             const auto& revision = stroke_mesh->sparse_hierarchy_store.store.revision();
             return barrier != nullptr && barrier->mesh_revision == revision.mesh_revision &&
                 barrier->domain_revision == revision.domain_revision &&
                 barrier->commit_revision == revision.commit_revision;
         }())) {
        // Other legacy tools retain their display repair without fill prewarm.
        self->prepare_exact_legacy_selector_from_authority(
            mesh_idx, "legacy_tool_display", false);
        if (mesh != nullptr)
            mesh->last_render_path_state = self->evaluate_gpu_first_display_state(mesh_idx);
    }

    // This display route consumes the immutable Page baseline and frozen input,
    // independently of private working READY qualification and CPU Store state.
    // It runs after finalization liveness above, so a cache hit cannot swallow
    // the final render boundary. In View3D the painter replaces the opaque
    // scene pass; the relevant scope is its selected model-part count, not
    // GLVolumeCollection (which also retains helpers and hidden scene objects).
    // This is the same isolated scope used by the committed framebuffer cache.
    // Multi-part/inherited displays retain their existing fallback.
    const uint64_t frozen_height_stroke = self->gpu_paint_height_drain_display_stroke();
    const bool current_height_tool = m_tool_type == ToolType::BRUSH &&
        m_cursor_type == TriangleSelector::HEIGHT_RANGE;
    if (page_height_frame_cache_enabled() && mesh && self->m_gpu_paint_renderer &&
        (frozen_height_stroke != 0u || current_height_tool ||
         (mesh->page_frame_snapshot.valid && mesh->page_frame_snapshot.committed)) &&
        m_triangle_selectors.size() == 1u && mesh->canonical_frame_cache_scope_isolated &&
        m_parent.get_canvas_type() == GLCanvas3D::CanvasView3D &&
        !self->m_gpu_paint_history_reconcile_retry_pending) {
        const bool frozen = frozen_height_stroke != 0u &&
            self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx;
        // After atomic adoption only a committed current-value snapshot may
        // qualify. A sealed geometry recipe may instead draw a new complete
        // current-camera frame; the predecessor image never acknowledges it.
        const uint64_t committed_geometry_stroke = self->m_gpu_paint_renderer->
            committed_page_height_geometry_stroke(*mesh);
        const uint64_t committed_stroke = mesh->page_frame_snapshot.valid &&
            mesh->page_frame_snapshot.committed ? mesh->page_frame_snapshot.stroke_id :
            committed_geometry_stroke;
        const bool provisional_hold = mesh->page_frame_snapshot.display_only;
        const bool hold_allowed = !provisional_hold ||
            (self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::PreparingCommittedDisplay &&
             mesh->finalization_compact_wait);
        const bool committed = hold_allowed && committed_stroke != 0u &&
            (!self->m_gpu_paint_stroke_session.active ||
             (self->m_gpu_paint_stroke_session.stroke_id == committed_stroke &&
              self->m_gpu_paint_finalization_stroke_id == committed_stroke &&
              self->m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::HeightRange &&
              self->m_gpu_paint_finalization_page_authority_published));
        if (frozen || committed) {
            const auto residency = mesh->paged_store_residency;
            const auto baseline = frozen ? self->m_gpu_paint_stroke_session.authority_page_baseline :
                (residency ? residency->page_baseline() : GpuPaintCanonicalPageBaseline{});
            const auto owner = residency ? residency->canonical_store_owner() : nullptr;
            const auto* preview = frozen ? gpu_paint_height_preview_for_mesh(mesh_idx) : nullptr;
            auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
            const bool wireframe = selector->get_wireframe_needed() &&
                wxGetApp().plater()->is_wireframe_enabled() && wxGetApp().plater()->is_show_wireframe();
            if (shader && owner && !owner->page_authority_circuit_broken() &&
                page_baseline_exact_match(owner->current_page_baseline(), baseline) &&
                (!frozen || preview)) {
                shader->start_using();
                ScopeGuard restore_snapshot_shader([selector_render_shader, shader] {
                    shader->stop_using();
                    if (selector_render_shader) selector_render_shader->start_using();
                });
                const auto clipping = get_clipping_plane_data();
                shader->set_uniform("z_range", clipping.z_range);
                shader->set_uniform("clipping_plane", clipping.clp_dataf);
                shader->set_uniform("slope.actived", m_parent.is_using_slope());
                shader->set_uniform("slope.normal_z", -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg)));
                const Matrix3f normal = trafo_matrix.linear().inverse().transpose().cast<float>();
                shader->set_uniform("slope.volume_world_normal_matrix", normal);
                const GpuPaintIndexedBodyGuides snapshot_guides {
                    clipping.z_range, m_parent.is_using_slope(),
                    float(-std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg))),
                    normal, m_gpu_height_preview_active,
                    {m_cursor_z, m_cursor_z + m_cursor_height}
                };
                // Pass the guide explicitly to the independent indexed program.
                shader->set_uniform("gpu_height_preview_enabled", m_gpu_height_preview_active);
                shader->set_uniform("gpu_height_preview_z",
                    std::array<float, 2>{m_cursor_z, m_cursor_z + m_cursor_height});
                const auto& camera = wxGetApp().plater()->get_camera();
                if (self->m_gpu_paint_renderer->render_page_height_snapshot(*mesh,
                    selector->gpu_paint_palette(), trafo_matrix, camera.get_view_matrix(),
                    camera.get_projection_matrix(), clipping.clp_dataf, wireframe,
                    m_parent.gpu_paint_background_signature(), baseline, preview, &snapshot_guides)) {
                    if (committed && !mesh->last_render_provisional) {
                        self->advance_gpu_paint_finalization(mesh_idx, {}, true);
                        render_fill_hover_contour();
                    }
                    return;
                }
            } else if (mesh->page_frame_fallback_stroke !=
                           (frozen ? self->m_gpu_paint_stroke_session.stroke_id : mesh->page_frame_snapshot.stroke_id) ||
                       mesh->page_frame_fallback_reason != 11u) {
                mesh->page_frame_fallback_stroke = frozen ? self->m_gpu_paint_stroke_session.stroke_id :
                    mesh->page_frame_snapshot.stroke_id;
                mesh->page_frame_fallback_reason = 11u;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_frame_snapshot result=fallback stroke_id="
                        << mesh->page_frame_fallback_stroke
                        << " reason=owner_or_preview authority_mutated=0";
                });
            }
        }
    }

    // Any ordinary/legacy draw may replace the shared attachment's contents.
    // Do not allow tool, history, scene or optional-path fallback to leave an
    // apparently valid Page proof attached to unrelated pixels.
    if (mesh && self->m_gpu_paint_renderer)
        self->m_gpu_paint_renderer->release_page_height_snapshot(*mesh);

    const auto working_view_is_renderable =
        [mesh](const GpuPaintPersistentHierarchyGlView& view) {
            return mesh != nullptr && view.resident &&
                view.publication_verified &&
                view.root_count == mesh->source_facet_count &&
                view.root_tbo != 0u && view.child_block_tbo != 0u &&
                view.pool_slot_tbo != 0u &&
                (!view.cow_override ||
                 (view.cow_override_tbo != 0u &&
                  view.cow_root_override_capacity != 0u &&
                  view.cow_base_page_capacity != 0u &&
                  view.cow_override_page_capacity != 0u));
        };
    const bool pre_gate_working_view_renderable =
        working_view_is_renderable(pre_gate_working_view);
    // Rendering admission follows the same immutable predecessor proof as
    // mutation and commit. A Page-native first stroke has no previous direct
    // handoff by definition, but its frozen Page baseline plus a verified
    // working tuple is already an exact display source. Keep the narrower
    // direct-handoff proof below as an independently observable compatibility
    // path; it is no longer the only way through the outer renderer gate.
    const bool active_exact_authority_admission =
        active_working_request && mesh != nullptr && stroke_mesh != nullptr &&
        self->m_gpu_paint_stroke_session
            .persistent_hierarchy_working_active &&
        !self->m_gpu_paint_stroke_session
             .persistent_hierarchy_working_failed &&
        stroke_mesh->source_facet_count == mesh->source_facet_count &&
        stroke_mesh->mesh_revision == mesh->mesh_revision &&
        stroke_mesh->domain_revision == mesh->domain_revision &&
        self->m_gpu_paint_stroke_session.mesh_revision ==
            mesh->mesh_revision &&
        self->m_gpu_paint_stroke_session.domain_revision ==
            mesh->domain_revision &&
        gpu_paint_session_started_from_published_hierarchy_authority(
            stroke_mesh, self->m_gpu_paint_stroke_session) &&
        pre_gate_working_view_renderable;
    const bool active_direct_store_matches = [&]() {
        if (!active_working_request || mesh == nullptr ||
            !stroke_mesh->sparse_hierarchy_store.initialized ||
            stroke_mesh->source_facet_count != mesh->source_facet_count ||
            stroke_mesh->sparse_hierarchy_store.facet_count !=
                mesh->source_facet_count)
            return false;
        const SurfacePaintRevision& revision =
            stroke_mesh->sparse_hierarchy_store.store.revision();
        const SurfacePaintSparseStructuralIdentity& identity =
            stroke_mesh->sparse_hierarchy_store.store.identity();
        return revision.mesh_revision == mesh->mesh_revision &&
               revision.domain_revision == mesh->domain_revision &&
               revision.mesh_revision ==
                   self->m_gpu_paint_stroke_session.mesh_revision &&
               revision.domain_revision ==
                   self->m_gpu_paint_stroke_session.domain_revision &&
               revision.commit_revision ==
                   self->m_gpu_paint_stroke_session.base_commit_revision &&
               identity.visible_hash != 0u &&
               identity.structure_hash != 0u &&
               identity == stroke_mesh->
                   persistent_hierarchy_commit_handoff_structural_identity;
    }();
    const bool active_direct_working_available =
        active_working_request &&
        self->m_gpu_paint_stroke_session
            .persistent_hierarchy_working_active &&
        !self->m_gpu_paint_stroke_session
             .persistent_hierarchy_working_failed &&
        stroke_mesh->persistent_hierarchy_commit_handoff_direct &&
        stroke_mesh->persistent_hierarchy_commit_handoff_pending &&
        stroke_mesh->persistent_hierarchy_commit_handoff_revision ==
            self->m_gpu_paint_stroke_session.base_commit_revision &&
        active_direct_store_matches &&
        pre_gate_working_view_renderable;
    if (active_exact_authority_admission ||
        active_direct_working_available)
        mesh->last_render_path_state = GpuPaintRenderPathState::GPU;

    // A retained committed view must not bypass the Legacy display hand-off.
    // Otherwise a fill tool selects LegacyOverlay here and paints the coarse
    // source-facet projection over the exact selector, hiding split brush marks.
    const bool legacy_tool_display_ready =
        self->gpu_paint_tool_uses_legacy_selector() &&
        legacy_display_selector_matches_authority(stroke_mesh);
    const bool commit_handoff_available =
        !legacy_tool_display_ready &&
        !self->m_gpu_paint_stroke_session.active && stroke_mesh != nullptr &&
        self->m_gpu_paint_stroke_pipeline != nullptr &&
        stroke_mesh->persistent_hierarchy_commit_handoff_pending &&
        self->m_gpu_paint_stroke_pipeline->
            persistent_hierarchy_commit_handoff_view(*stroke_mesh).resident;
    const CpuFacetStateMirror::MeshState* initial_height_hover_state =
        self->m_cpu_facet_state_mirror != nullptr ?
            self->m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    // A new, unclaimed volume has no persistent publication before its first
    // stroke, but Phase-0 already owns an exact source-facet image when the
    // selector contains no mixed roots. Draw that immutable initial value with
    // the GPU paint renderer so the height-hover uniforms have a GPU surface to
    // shade. This is display-only: it neither creates a Store nor starts a
    // stroke, and every non-exact or unavailable case stays on whole-mesh CPU.
    const bool initial_height_hover_gpu_preview =
        self->m_gpu_height_preview_active &&
        self->m_tool_type == ToolType::BRUSH &&
        self->m_cursor_type == TriangleSelector::HEIGHT_RANGE &&
        self->gpu_height_range_available(true) &&
        !self->m_gpu_paint_stroke_session.active &&
        self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle &&
        !self->m_gpu_paint_history_reconcile_retry_pending &&
        stroke_mesh != nullptr &&
        !stroke_mesh->sparse_hierarchy_store.initialized &&
        mesh != nullptr &&
        // A committed height stroke can transfer Store ownership to the Page
        // residency and retire its CPU Store. That is not an empty first-stroke
        // model: the uniform Phase-0 hover path would hide committed colors.
        mesh->paged_store_residency == nullptr &&
        mesh->page_authority_residency_pending == nullptr &&
        !mesh->page_frame_snapshot.valid &&
        initial_height_hover_state != nullptr &&
        stroke_mesh->source_facet_count == mesh->source_facet_count &&
        stroke_mesh->mesh_revision == mesh->mesh_revision &&
        stroke_mesh->domain_revision == mesh->domain_revision &&
        initial_height_hover_state->source_facet_states.size() ==
            mesh->source_facet_count &&
        !initial_height_hover_state->has_mixed_state &&
        !mesh->full_state_upload_required && mesh->full_upload_count != 0u &&
        mesh->uploaded_facet_states.size() == mesh->source_facet_count &&
        self->m_gpu_paint_renderer != nullptr &&
        self->m_gpu_paint_renderer->is_render_path_ready(*mesh);
    GLShaderProgram* gpu_paint_shader = wxGetApp().get_shader("gpu_paint_gouraud");
    if ((active_exact_authority_admission ||
         active_direct_working_available ||
         self->can_use_gpu_first_display(mesh_idx) || commit_handoff_available ||
         initial_height_hover_gpu_preview) &&
        self->m_gpu_paint_renderer != nullptr && mesh != nullptr &&
        gpu_paint_shader != nullptr) {
        // CPU baseline draws and GPU draws own different programs. Restore
        // the caller's selector program only at CPU draws or on scope exit.
        GLShaderProgram* previous_gpu_shader = selector_render_shader;
        ScopeGuard restore_gpu_shader([previous_gpu_shader, gpu_paint_shader]() {
            if (previous_gpu_shader != gpu_paint_shader) {
                gpu_paint_shader->stop_using();
                if (previous_gpu_shader != nullptr)
                    previous_gpu_shader->start_using();
            }
        });
        GLuint domain_cell_state_texture_override = 0;
        if (self->m_gpu_paint_stroke_session.active &&
            self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx &&
            stroke_mesh != nullptr &&
            !stroke_mesh->page_native_resources &&
            self->m_gpu_paint_stroke_pipeline != nullptr &&
            self->m_gpu_paint_stroke_pipeline->is_mesh_ready(*stroke_mesh)) {
            domain_cell_state_texture_override = stroke_mesh->preview_domain_cell_state_texture;
        }

        const bool show_wireframe =
            selector->get_wireframe_needed() &&
            wxGetApp().plater()->is_wireframe_enabled() &&
            wxGetApp().plater()->is_show_wireframe();
        const GpuPaintResolvedPath display_path = resolve_gpu_paint_display_path(
            self->gpu_paint_path_config_for_display(mesh_idx),
            self->m_gpu_paint_config.gpu_first_enabled,
            self->m_gpu_paint_stroke_config.gpu_stroke_enabled);
        const RenderBackend render_backend = initial_height_hover_gpu_preview ?
            RenderBackend::GpuPreview : display_path.render;
        GpuPaintPersistentHierarchyGlView hierarchy_working_view =
            pre_gate_working_view_polled ?
                pre_gate_working_view :
                GpuPaintPersistentHierarchyGlView {};
        const GpuPaintPersistentHierarchyGlView* hierarchy_working_override = nullptr;
        bool hierarchy_override_is_committed_handoff = false;
        bool commit_handoff_target_ready = false;
        bool committed_handoff_render_attempted = false;
        bool rendered_from_commit_handoff_working = false;
        const bool cursor_hover_motion_preview =
            self->gpu_paint_cursor_hover_motion_preview_active();
        const bool active_stroke_for_mesh =
            self->m_gpu_paint_stroke_session.active &&
            self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx;
        const uint64_t diagnostic_stroke_id = active_stroke_for_mesh ?
            self->m_gpu_paint_stroke_session.stroke_id : 0u;
        // Pointer drag paint/erase must always render its live working state.
        const bool allow_cold_navigation_preview =
            !self->m_gpu_paint_stroke_session.active &&
            !self->m_paint_stroke_active &&
            self->m_button_down == Button::None;
        const bool sealed_page_native_height_drain = active_stroke_for_mesh &&
            self->m_gpu_paint_finalization_state ==
                GpuPaintFinalizationState::Draining &&
            self->m_gpu_paint_finalization_stroke_id == diagnostic_stroke_id &&
            self->m_gpu_paint_stroke_session.working_operation ==
                GpuPaintWorkingOperation::HeightRange &&
            self->m_gpu_paint_stroke_session.
                persistent_hierarchy_height_input_frozen &&
            self->m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path;
        const Camera& camera = wxGetApp().plater()->get_camera();
        if (self->m_gpu_paint_stroke_session.active &&
            self->m_gpu_paint_stroke_session.mesh_idx == mesh_idx &&
            self->m_gpu_paint_stroke_session.persistent_hierarchy_working_requested &&
            stroke_mesh != nullptr &&
            self->m_gpu_paint_stroke_pipeline != nullptr) {
            if (!pre_gate_working_view_polled) {
                hierarchy_working_view =
                    self->m_gpu_paint_stroke_pipeline->
                        poll_persistent_hierarchy_working_preview(
                            *stroke_mesh, self->m_gpu_paint_stroke_session);
                self->advance_gpu_paint_finalization(
                    mesh_idx, hierarchy_working_view);
                hierarchy_working_view = self->m_gpu_paint_stroke_session.active ?
                    gpu_paint_persistent_hierarchy_working_last_ready_view(
                        stroke_mesh->persistent_hierarchy_working) :
                    GpuPaintPersistentHierarchyGlView {};
            }
            // A pending/invalid working view is not a rendering failure. Keep
            // the last publication-verified committed hierarchy for this frame
            // and switch to the working image only after its full tuple is
            // resident. Passing an empty non-null override forced a one-frame
            // TriangleSelector fallback and made the whole model flash between
            // two renderers at stroke start (and after a busy time slice).
            if (working_view_is_renderable(hierarchy_working_view))
                hierarchy_working_override = &hierarchy_working_view;
        }
        if (commit_handoff_available) {
            // The eligibility probe above performs a zero-timeout poll. Check
            // whether it promoted the exact committed tuple; otherwise keep
            // drawing the final W2 image instead of exposing the facet-level
            // compatibility projection while the publication fence is pending.
            (void)self->m_gpu_paint_renderer->is_sparse_preview_path_ready(
                *mesh);
            const GpuPaintPersistentHierarchyGlView committed_view =
                gpu_paint_mesh_hierarchy_view(*mesh);
            // Once the canonical paged owner is READY, it is an exact match for
            // the retained handoff tuple. Switch the idle display to that owner
            // so its display-sized archive cache can serve camera changes, then
            // retire the old W2 handoff after the first successful draw.
            commit_handoff_target_ready =
                self->m_gpu_paint_stroke_pipeline->
                    persistent_hierarchy_commit_handoff_matches(
                        *stroke_mesh, committed_view);
            if (!commit_handoff_target_ready) {
                hierarchy_working_view =
                    self->m_gpu_paint_stroke_pipeline->
                        persistent_hierarchy_commit_handoff_view(
                            *stroke_mesh);
                if (hierarchy_working_view.resident) {
                    hierarchy_working_override = &hierarchy_working_view;
                    hierarchy_override_is_committed_handoff = true;
                }
            }
        }
        committed_handoff_render_attempted =
            commit_handoff_target_ready && hierarchy_working_override == nullptr;

        const ClippingPlaneDataWrapper gpu_clipping = get_clipping_plane_data();
        const Matrix3f gpu_world_normal_matrix = trafo_matrix.linear()
            .inverse().transpose().cast<float>();
        const float gpu_slope_normal_z =
            -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg));
        const GpuPaintIndexedBodyGuides indexed_body_guides {
            gpu_clipping.z_range,
            m_parent.is_using_slope(),
            gpu_slope_normal_z,
            gpu_world_normal_matrix,
            m_gpu_height_preview_active,
            {m_cursor_z, m_cursor_z + m_cursor_height}
        };
        const auto bind_gpu_paint_shader = [&]() {
            gpu_paint_shader->start_using();
            // Uniform values belong to a program, not to the GL context.
            // These guide parameters also participate in framebuffer cache keys.
            gpu_paint_shader->set_uniform("z_range", gpu_clipping.z_range);
            gpu_paint_shader->set_uniform("clipping_plane", gpu_clipping.clp_dataf);
            gpu_paint_shader->set_uniform("slope.actived", m_parent.is_using_slope());
            gpu_paint_shader->set_uniform("slope.normal_z", gpu_slope_normal_z);
            gpu_paint_shader->set_uniform("slope.volume_world_normal_matrix", gpu_world_normal_matrix);
            gpu_paint_shader->set_uniform("gpu_height_preview_enabled", m_gpu_height_preview_active);
            gpu_paint_shader->set_uniform("gpu_height_preview_z",
                std::array<float, 2>{m_cursor_z, m_cursor_z + m_cursor_height});
        };
        const auto* frame_mirror = self->m_cpu_facet_state_mirror ?
            self->m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
        GpuPaintCommittedFrameBaseline frame_baseline;
        const GpuPaintCommittedFrameBaseline* frame_baseline_ptr = nullptr;
        if (stroke_mesh && stroke_mesh->sparse_hierarchy_store.initialized &&
            stroke_mesh->source_facet_count == mesh->source_facet_count) {
            const auto& store = stroke_mesh->sparse_hierarchy_store.store;
            frame_baseline.revision = store.revision();
            frame_baseline.identity = store.identity();
            frame_baseline.default_state = store.hierarchy().default_state();
            if (frame_baseline.revision.mesh_revision == mesh->mesh_revision &&
                frame_baseline.revision.domain_revision == mesh->domain_revision &&
                frame_mirror && frame_baseline.revision.commit_revision == frame_mirror->commit_revision) {
                // Page residency supplies the committed image; no retired flat
                // working snapshot is borrowed as a second baseline.
                frame_baseline.view = {};
                frame_baseline_ptr = &frame_baseline;
            }
        }
        // Keep the stroke-start image + accepted input on one immutable
        // baseline while a successor Page is published/prepared. Existing
        // mesh/runtime ownership retains and charges the source;
        // no new archive/FBO is made by borrowing it for this render call.
        if (active_stroke_for_mesh && stroke_mesh &&
            self->m_gpu_paint_stroke_session.authority_page_baseline.default_state == SurfacePaintState::Unpainted &&
            self->m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path &&
            self->m_gpu_paint_stroke_session.working_operation != GpuPaintWorkingOperation::HeightRange) {
            const auto& frozen_page = self->m_gpu_paint_stroke_session.authority_page_baseline;
            auto frozen_owner = stroke_mesh->persistent_hierarchy_working.stroke_id == diagnostic_stroke_id ?
                gpu_paint_persistent_hierarchy_working_source_residency(
                    stroke_mesh->persistent_hierarchy_working) : nullptr;
            // SourcePending has not installed the new working runtime yet.
            // Borrow only the already charged current residency whose full
            // immutable Page tuple is the accepted stroke-start baseline.
            // A successor Page can never replace this frozen predecessor.
            if (!frozen_owner || !page_baseline_exact_match(frozen_owner->page_baseline(), frozen_page)) {
                const auto& current_owner = mesh->paged_store_residency;
                if (current_owner && current_owner->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
                    current_owner->view().resident && current_owner->view().publication_verified &&
                    current_owner->matches(frozen_page.revision, frozen_page.semantic_identity) &&
                    page_baseline_exact_match(current_owner->staged_page_baseline(), frozen_page))
                    frozen_owner = current_owner;
            }
            if (frozen_owner && frozen_owner->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
                page_baseline_exact_match(frozen_owner->page_baseline(), frozen_page)) {
                frame_baseline = {};
                frame_baseline.page_owner = frozen_owner;
                frame_baseline.view = frozen_owner->view();
                frame_baseline.revision = frozen_owner->revision();
                frame_baseline.default_state =
                    self->m_gpu_paint_stroke_session.authority_page_baseline.default_state;
                frame_baseline_ptr = &frame_baseline;
            }
        }
        // Fill is one atomic user action, even when many bounded windows are
        // needed. Draw its already-owned exact predecessor during private work;
        // do not decode/upload a different intermediate archive on every frame.
        // Publication ends this route and still requires the normal display ack.
        const bool retain_region_predecessor = active_stroke_for_mesh &&
            self->gpu_paint_region_drain_active() && frame_baseline.page_owner &&
            frame_baseline.view.resident && frame_baseline.view.publication_verified;
        if (retain_region_predecessor) {
            hierarchy_working_view = frame_baseline.view;
            hierarchy_working_override = &hierarchy_working_view;
        }
        // Query the composed-cache signature with the same program/guide
        // state that the GPU renderer uses to capture and restore that cache.
        bind_gpu_paint_shader();
        bool exact_legacy_composed_cache_reusable = false;
        if (exact_legacy_baseline_overlay) {
            // The structural Store is an overlay, not a replacement for this
            // selector. Probe the exact composed framebuffer cache before
            // issuing the potentially very large legacy draw. A normal drag
            // frame hits this cache and submits only the working COW roots.
            // On a cache miss (first frame, camera change, or residency
            // transition), draw the baseline once and let render_mesh resolve
            // the complete hierarchy over it for correctness.
            const bool selected_view_can_restore_composed_cache =
                hierarchy_working_override == nullptr ||
                (hierarchy_working_view.cow_override &&
                 mesh->lightweight_overlay);
            exact_legacy_composed_cache_reusable =
                selected_view_can_restore_composed_cache &&
                self->m_gpu_paint_renderer->
                    can_reuse_exact_legacy_composed_frame(
                        *mesh, selector->gpu_paint_palette(), trafo_matrix,
                        camera.get_view_matrix(), camera.get_projection_matrix(),
                        get_clipping_plane_data().clp_dataf, show_wireframe,
                        render_backend,
                        PaintProfiling::
                            gpu_paint_sparse_preview_display_aa_enabled(),
                        m_gpu_height_preview_active ||
                            gpu_paint_height_preview_for_mesh(mesh_idx) != nullptr,
                        frame_baseline_ptr, m_parent.gpu_paint_background_signature());
            if (!exact_legacy_composed_cache_reusable) {
                std::shared_ptr<const TriangleSelector::TriangleSplittingData>
                    legacy_annotation;
                if (stroke_mesh != nullptr &&
                    stroke_mesh->authority_mesh_hash_valid &&
                    self->m_c != nullptr &&
                    self->m_c->selection_info() != nullptr) {
                    const ModelObject* object =
                        self->m_c->selection_info()->model_object();
                    if (object != nullptr) {
                        for (const ModelVolume* volume : object->volumes) {
                            if (volume == nullptr || !volume->is_model_part() ||
                                volume->id().id !=
                                    stroke_mesh->authority_mesh_hash_volume_id)
                                continue;
                            const auto& baseline =
                                volume->gpu_paint_legacy_baseline(
                                    gpu_paint_annotation_target());
                            if (baseline.mesh_hash ==
                                stroke_mesh->authority_mesh_hash)
                                legacy_annotation = baseline.data;
                            break;
                        }
                    }
                }
                const bool compact_baseline_drawn =
                    self->m_gpu_paint_renderer->
                        render_legacy_compact_baseline(
                            *mesh, legacy_annotation,
                            selector->gpu_paint_palette(), trafo_matrix,
                            camera.get_view_matrix(),
                            camera.get_projection_matrix(),
                            gpu_clipping.clp_dataf,
                            indexed_body_guides, show_wireframe);
                if (compact_baseline_drawn) {
                    selector->discard_gpu_compact_replaced_geometry();
                    exact_legacy_baseline_rendered = true;
                } else {
                    if (selector->source_geometry_deferred() ||
                        (self->m_gpu_paint_entry_conversion_active && selector->has_deferred_state())) {
                        self->abort_gpu_paint_entry(PaintEntryIssue::Display);
                        restore_selector_render_shader("entry_legacy_expansion_blocked");
                        return;
                    }
                    const uint64_t legacy_prepare_start_us =
                        PaintProfiling::timestamp_us();
                    selector->ensure_render_data_ready_for_cpu_fallback();
                    const uint64_t legacy_draw_start_us =
                        PaintProfiling::timestamp_us();
                    ++mesh->cpu_render_count;
                    restore_selector_render_shader(
                        "before_exact_legacy_bootstrap_baseline");
                    selector->render(m_imgui, trafo_matrix, false);
                    exact_legacy_baseline_rendered = true;
                    const uint64_t legacy_draw_us =
                        PaintProfiling::timestamp_us() - legacy_draw_start_us;
                    if (mesh->source_facet_count >= 1000000u &&
                        (mesh->cpu_render_count <= 3u ||
                         mesh->cpu_render_count % 60u == 0u ||
                         legacy_draw_us >= 100000u)) {
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_legacy_baseline_draw"
                                << " mesh_idx=" << mesh_idx
                                << " source_facets=" << mesh->source_facet_count
                                << " cpu_render_count=" << mesh->cpu_render_count
                                << " prepare_cpu_us=" <<
                                    legacy_draw_start_us - legacy_prepare_start_us
                                << " submit_cpu_us=" << legacy_draw_us
                                << " composed_cache_hit=0 exact_selector=1";
                        });
                    }
                }
            }
        }
        bind_gpu_paint_shader();
        const bool paged_store_matches_authority = mesh->paged_store_residency &&
            stroke_mesh && stroke_mesh->sparse_hierarchy_store.initialized &&
            mesh->paged_store_residency->matches(
                stroke_mesh->sparse_hierarchy_store.store.revision(),
                stroke_mesh->sparse_hierarchy_store.store.identity());
        // Test diagnostics reuse the exact installed Page and cached annotation
        // fence. They never hash annotation, prepare a candidate or query GL.
        GpuPaintRenderBinding n1_binding;
        const GLVolume* n1_volume=nullptr;
        const auto capture_n1_binding = [&](GpuPaintRenderBinding& out, const GLVolume*& actual_volume) noexcept {
            out={};actual_volume=nullptr;
            if (!Test::enable_test || m_state!=On || m_triangle_selectors.size()!=1u ||
                m_parent.get_gizmos_manager().get_current()!=this ||
                m_parent.get_gizmos_manager().get_current_type()!=GLGizmosManager::MmuSegmentation ||
                gpu_paint_annotation_target()!=SurfacePaintAnnotationTarget::MmuSegmentation ||
                m_parent.get_canvas_type()!=GLCanvas3D::CanvasView3D ||
                !m_parent.gpu_paint_test_painter_frame_active() || !mesh || !stroke_mesh || !frame_mirror ||
                active_stroke_for_mesh || m_gpu_paint_stroke_session.active || gpu_paint_finalization_active() ||
                !m_gpu_paint_queue.pending.empty() || m_gpu_paint_queue.executing || m_gpu_paint_queue.capturing ||
                m_gpu_paint_queue.failed || m_gpu_paint_page_close || m_gpu_paint_compatibility_publish_queued ||
                m_gpu_paint_history_reconcile_retry_queued || hierarchy_working_override ||
                domain_cell_state_texture_override || exact_legacy_baseline_overlay || show_wireframe ||
                m_gpu_height_preview_active || gpu_paint_height_preview_for_mesh(mesh_idx)) return false;
            try {
                const auto* object=m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
                auto* plater=wxGetApp().plater();
                const auto& selection=m_parent.get_selection();
                const int instance=selection.get_instance_idx();
                if (!object || !plater || object->get_model()!=&plater->model() ||
                    plater->model().objects.size()!=1u || plater->model().objects.front()!=object ||
                    object->volumes.size()>64u || object->instances.size()!=1u ||
                    !selection.is_from_single_instance() || instance<0 || size_t(instance)>=object->instances.size() ||
                    !object->instances[instance]) return false;
                const ModelVolume* volume=nullptr;int volume_index=-1;size_t parts=0u;
                for (size_t index=0u;index<object->volumes.size();++index) {
                    const auto* candidate=object->volumes[index];
                    if (candidate && candidate->is_model_part()) {++parts;volume=candidate;volume_index=int(index);}
                }
                if (parts!=1u || !volume || mesh_idx!=0 || !stroke_mesh->initialized ||
                    stroke_mesh->cpu_mesh!=&volume->mesh() ||
                    stroke_mesh->authority_mesh_identity!=volume->mesh_ptr() ||
                    volume->mesh().facets_count()!=mesh->source_facet_count ||
                    mesh->index_count!=uint64_t(mesh->source_facet_count)*3u) return false;
                const auto& volumes=m_parent.get_volumes().volumes;
                if (volumes.size()>256u) return false;
                for (const auto* candidate:volumes) {
                    if (!candidate || candidate->object_idx()!=0 || candidate->volume_idx()!=volume_index ||
                        candidate->instance_idx()!=instance) continue;
                    if (actual_volume) return false;
                    actual_volume=candidate;
                }
                if (!actual_volume || !actual_volume->visible ||
                    !actual_volume->printable || actual_volume->picking || actual_volume->is_modifier || actual_volume->is_wipe_tower)
                    return false;
                out.consumer=GpuPaintRenderConsumer::Painter;
                out.canvas=uint64_t(reinterpret_cast<uintptr_t>(&m_parent));
                out.context=uint64_t(reinterpret_cast<uintptr_t>(m_parent.gpu_paint_gl_context_identity()));
                out.project=plater->model().id().id;out.object=object->id().id;out.volume=volume->id().id;
                out.geometry_id=actual_volume->geometry_id.first;
                out.geometry_owner=uint64_t(reinterpret_cast<uintptr_t>(volume->mesh_ptr().get()));
                out.facets=volume->mesh().facets_count();out.vertices=volume->mesh().its.vertices.size();
                out.instance=instance;out.instance_id=object->instances[instance]->id().id;
                const auto& annotation=volume->surface_paint_annotation(SurfacePaintAnnotationTarget::MmuSegmentation);
                out.annotation_id=annotation.id().id;out.live_annotation_timestamp=annotation.timestamp();
                GpuPaintCanonicalPageBaseline installed;
                if (!exact_installed_page_authority(mesh,stroke_mesh,frame_mirror->commit_revision,&installed) ||
                    installed.default_state!=SurfacePaintState::Unpainted ||
                    !stroke_mesh->authority_mesh_hash_valid || !stroke_mesh->authority_mesh_hash ||
                    stroke_mesh->authority_mesh_hash_volume_id!=volume->id().id ||
                    stroke_mesh->authority_mesh_hash_mesh_revision!=stroke_mesh->mesh_revision ||
                    !stroke_mesh->authority_annotation_token_valid ||
                    stroke_mesh->authority_annotation_token_volume_id!=volume->id().id ||
                    stroke_mesh->authority_annotation_token_commit_revision!=installed.revision.commit_revision ||
                    !stroke_mesh->model_annotation_timestamp ||
                    stroke_mesh->model_annotation_timestamp!=annotation.timestamp()) return false;
                const auto owner=mesh->paged_store_residency->canonical_store_owner();
                GpuPaintAuthorityModelVolumeKey key;
                key.annotation_target=SurfacePaintAnnotationTarget::MmuSegmentation;
                key.project_identity=out.project;key.object_id=out.object;key.volume_id=out.volume;
                key.mesh_hash=stroke_mesh->authority_mesh_hash;
                GpuPaintAuthorityCompatibilityReceipt receipt;GpuPaintAuthorityProjectReport report;
                if (gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation).
                    lease_canonical_page_for_scene_render(key,owner,installed,stroke_mesh->authority_annotation_token,
                        receipt,report)!=GpuPaintAuthorityProjectStatus::Ready) return false;
                out.page=gpu_paint_render_page_scalars(installed,key.mesh_hash,stroke_mesh->authority_annotation_token);
                out.published_annotation_timestamp=stroke_mesh->model_annotation_timestamp;
                out.page_route=GpuPaintRenderPageRoute::Published;out.lease_current=true;
                return out.valid();
            } catch (...) { return false; } // Optional scalar admission only, not painting exceptions.
        };
        if (Test::enable_test) capture_n1_binding(n1_binding,n1_volume);
        std::optional<GpuPaintTestBodyRender> n1_body;
        if (Test::enable_test && m_parent.gpu_paint_test_body_capture_armed(GpuPaintRenderConsumer::Painter)) {
            n1_body.emplace();n1_body->consumer=GpuPaintRenderConsumer::Painter;
        }
        const auto n1_clipping=get_clipping_plane_data();
        bool rendered_with_gpu = self->m_gpu_paint_renderer->render_mesh(
                *mesh,
                selector->gpu_paint_palette(),
                trafo_matrix,
                camera.get_view_matrix(),
                camera.get_projection_matrix(),
                n1_clipping.clp_dataf,
                show_wireframe,
                render_backend,
                PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
                cursor_hover_motion_preview,
                domain_cell_state_texture_override,
                hierarchy_working_override,
                hierarchy_override_is_committed_handoff || retain_region_predecessor,
                diagnostic_stroke_id,
                exact_legacy_baseline_overlay,
                gpu_paint_height_preview_for_mesh(mesh_idx),
                hierarchy_override_is_committed_handoff && paged_store_matches_authority,
                retain_region_predecessor, frame_baseline_ptr,
                sealed_page_native_height_drain,
                &indexed_body_guides,
                allow_cold_navigation_preview,
                n1_binding.valid() ? &n1_binding : nullptr, n1_body ? &n1_body->n1_render : nullptr,
                m_parent.gpu_paint_background_signature());
        if (retain_region_predecessor) PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_region_display result=" << (rendered_with_gpu ? "retained" : "rejected")
                << " stroke_id=" << diagnostic_stroke_id
                << " commit_revision=" << frame_baseline.revision.commit_revision
                << " private_intermediate_display=0 extra_page_owner=0";
        });
        if (!rendered_with_gpu && committed_handoff_render_attempted &&
            stroke_mesh != nullptr &&
            stroke_mesh->persistent_hierarchy_commit_handoff_pending) {
            // A renderer fault/query can reject the newly promoted tuple even
            // after its publication fence succeeds. Retry this frame from the
            // still-retained exact W2 source; release it only after a committed
            // draw actually succeeds.
            hierarchy_working_view =
                self->m_gpu_paint_stroke_pipeline->
                    persistent_hierarchy_commit_handoff_view(*stroke_mesh);
            if (hierarchy_working_view.resident) {
                bind_gpu_paint_shader();
                n1_binding={}; // This actual retry consumes a working handoff, not the Published-only diagnostic.
                rendered_with_gpu = self->m_gpu_paint_renderer->render_mesh(
                    *mesh, selector->gpu_paint_palette(), trafo_matrix,
                    camera.get_view_matrix(), camera.get_projection_matrix(),
                    get_clipping_plane_data().clp_dataf, show_wireframe,
                    render_backend,
                    PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
                    cursor_hover_motion_preview,
                    domain_cell_state_texture_override,
                    &hierarchy_working_view,
                    true,
                    diagnostic_stroke_id,
                    exact_legacy_baseline_overlay,
                    gpu_paint_height_preview_for_mesh(mesh_idx),
                    paged_store_matches_authority,
                    false, frame_baseline_ptr,
                    sealed_page_native_height_drain,
                    &indexed_body_guides,
                    allow_cold_navigation_preview,
                    nullptr, n1_body ? &n1_body->n1_render : nullptr);
                rendered_from_commit_handoff_working =
                    rendered_with_gpu;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_commit_handoff"
                    << " mesh_idx=" << mesh_idx
                    << " result=committed_draw_rejected_working_retry"
                    << " working_retry_rendered="
                    << PaintProfiling::bool_flag(rendered_with_gpu)
                    << " legacy_fallback_allowed="
                    << PaintProfiling::bool_flag(!rendered_with_gpu);
            });
        }
        if (active_stroke_for_mesh) {
            ++mesh->live_route_trace_count;
            const GpuPaintPersistentHierarchyGlView committed_trace_view =
                gpu_paint_mesh_hierarchy_view(*mesh);
            const GpuPaintPersistentHierarchyGlView& selected_trace_view =
                hierarchy_working_override != nullptr ?
                    hierarchy_working_view : committed_trace_view;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_live_frame_route"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id=" << diagnostic_stroke_id
                    << " route_frame=" << mesh->live_route_trace_count
                    << " gpu_render_count=" << mesh->gpu_render_count
                    << " cpu_render_count=" << mesh->cpu_render_count
                    << " rendered_with_gpu="
                    << PaintProfiling::bool_flag(rendered_with_gpu)
                    << " provisional_display="
                    << PaintProfiling::bool_flag(mesh->last_render_provisional)
                    << " selected_source="
                    << (hierarchy_override_is_committed_handoff ?
                        "committed_handoff" :
                        (hierarchy_working_override != nullptr ?
                            "working" : "committed"))
                    << " active_direct_working_admission="
                    << PaintProfiling::bool_flag(
                        active_direct_working_available)
                    << " active_exact_authority_admission="
                    << PaintProfiling::bool_flag(
                        active_exact_authority_admission)
                    << " authority_page_baseline_valid="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            authority_page_baseline.valid())
                    << " working_view_renderable="
                    << PaintProfiling::bool_flag(
                        pre_gate_working_view_renderable)
                    << " renderer_path_state="
                    << render_path_state_name(mesh->last_render_path_state)
                    << " working_requested="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_working_requested)
                    << " working_active="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_working_active)
                    << " working_failed="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_working_failed)
                    << " capacity_blocked="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_capacity_blocked)
                    << " latest_wire_pending="
                    << PaintProfiling::bool_flag(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_latest_wire_pending)
                    << " hierarchy_state="
                    << gpu_paint_hierarchy_sample_state_name(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_last_state)
                    << " hierarchy_failure_reason="
                    << gpu_paint_hierarchy_failure_reason_name(
                        self->m_gpu_paint_stroke_session.
                            persistent_hierarchy_failure_reason)
                    << " accepted_serial="
                    << self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_accepted_sample_serial
                    << " update_serial="
                    << self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_update_serial
                    << " queued_serial="
                    << self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_queued_serial
                    << " ready_serial="
                    << self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_ready_serial
                    << " rendered_serial="
                    << self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_rendered_serial
                    << " polled_working_resident="
                    << PaintProfiling::bool_flag(
                        hierarchy_working_view.resident)
                    << " polled_working_verified="
                    << PaintProfiling::bool_flag(
                        hierarchy_working_view.publication_verified)
                    << " polled_working_publication_serial="
                    << hierarchy_working_view.publication_serial
                    << " polled_working_revision="
                    << hierarchy_working_view.working_revision
                    << " polled_working_logical_hash="
                    << hierarchy_working_view.logical_hash
                    << " polled_working_cow_roots="
                    << hierarchy_working_view.cow_root_override_count
                    << " committed_resident="
                    << PaintProfiling::bool_flag(
                        committed_trace_view.resident)
                    << " committed_verified="
                    << PaintProfiling::bool_flag(
                        committed_trace_view.publication_verified)
                    << " committed_publication_serial="
                    << committed_trace_view.publication_serial
                    << " committed_working_revision="
                    << committed_trace_view.working_revision
                    << " selected_publication_serial="
                    << selected_trace_view.publication_serial
                    << " selected_working_revision="
                    << selected_trace_view.working_revision
                    << " selected_root_tbo="
                    << selected_trace_view.root_tbo
                    << " selected_child_tbo="
                    << selected_trace_view.child_block_tbo
                    << " selected_slot_tbo="
                    << selected_trace_view.pool_slot_tbo
                    << " selected_cow_tbo="
                    << selected_trace_view.cow_override_tbo
                    << " selected_cow_roots="
                    << selected_trace_view.cow_root_override_count
                    << " hierarchy_fault_latched="
                    << PaintProfiling::bool_flag(
                        mesh->hierarchy_lookup_fault_latched)
                    << " hierarchy_fault_query_active="
                    << PaintProfiling::bool_flag(
                        mesh->hierarchy_lookup_fault_query.active)
                    << " hierarchy_fault_query_pending="
                    << PaintProfiling::bool_flag(
                        mesh->hierarchy_lookup_fault_query.pending)
                    << " domain_override_texture="
                    << domain_cell_state_texture_override
                    << " exact_legacy_baseline_overlay="
                    << PaintProfiling::bool_flag(
                           exact_legacy_baseline_overlay)
                    << " exact_legacy_composed_cache_reusable="
                    << PaintProfiling::bool_flag(
                           exact_legacy_composed_cache_reusable)
                    << " exact_legacy_baseline_rendered="
                    << PaintProfiling::bool_flag(
                           exact_legacy_baseline_rendered);
            });
        }
        if (rendered_with_gpu) {
            if (n1_body && n1_volume) {
                GpuPaintRenderBinding after;const GLVolume* after_volume=nullptr;
                const bool current=n1_binding.valid() && !rendered_from_commit_handoff_working &&
                    !mesh->last_render_provisional && capture_n1_binding(after,after_volume) &&
                    after_volume==n1_volume && after.same_value(n1_binding);
                n1_body->n1_binding=n1_binding;
                n1_body->wireframe=show_wireframe;n1_body->pending=mesh->last_render_provisional;
                n1_body->compact_display=mesh->last_render_compact_display;
                if (current) {
                    n1_body->route="page_complete";n1_body->page_route="published_page";
                    n1_body->accepted_page=n1_body->complete=n1_body->full_range=n1_body->initialized=true;
                    n1_body->source_full=true;n1_body->page=n1_binding.page;
                }
                const auto& clip=n1_clipping.clp_dataf;
                // Painter body has no Scene sinking-contour passes. Freeze before
                // hover/finalization can replace its accepted Page or GL display.
                m_parent.gpu_paint_test_observe_body(*n1_volume,*n1_body,camera.get_view_matrix(),
                    camera.get_projection_matrix(),n1_clipping.z_range,
                    {{double(clip[0]),double(clip[1]),double(clip[2]),double(clip[3])}});
            }
            // Draw transient hover lines after the renderer's stable body
            // capture, independently of the CPU/GPU body display path.
            render_fill_hover_contour();
            if (mesh->last_render_provisional) {
                // Navigation may be incomplete; a sealed predecessor + input
                // composite is complete but still not the new committed tuple.
                // Neither image may acknowledge that tuple or a working serial.
                if (self->m_gpu_paint_finalization_state ==
                        GpuPaintFinalizationState::PreparingCommittedDisplay &&
                    self->m_gpu_paint_finalization_background_wait)
                    return; // Its timer requests the first complete frame when ready.
                self->m_parent.set_as_dirty();
                self->m_parent.request_extra_frame();
                self->m_parent.schedule_extra_frame(33);
                return;
            }
            // Only a successfully rendered complete current value passes the
            // barrier. Merely entering this function, a provisional frame or
            // a retained W2 handoff is not evidence of the committed display.
            if (!hierarchy_working_override && !rendered_from_commit_handoff_working)
                self->advance_gpu_paint_finalization(mesh_idx, {}, true);
            const auto displayed_page_owner = mesh->paged_store_residency ?
                mesh->paged_store_residency->canonical_store_owner() : nullptr;
            const auto displayed_page = displayed_page_owner ?
                displayed_page_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
            const bool complete_page_body = !hierarchy_working_override &&
                !rendered_from_commit_handoff_working &&
                displayed_page_owner && displayed_page_owner->page_authority_active() &&
                !displayed_page_owner->page_authority_circuit_broken() &&
                displayed_page.valid() && displayed_page.default_state == SurfacePaintState::Unpainted &&
                exact_installed_page_authority(mesh, stroke_mesh,
                    displayed_page.revision.commit_revision);
            if (complete_page_body && (!mesh->hierarchy_lookup_fault_latched || mesh->last_render_compact_display)) {
                mesh->preview_warning_delay.reset();
                self->dismiss_gpu_paint_page_display_recovery_warning(mesh_idx);
            }
            // Both exact Page source draws and compact draws own the complete
            // body. Keep CPU selector/history so a later fallback can rebuild.
            if (render_backend == RenderBackend::SparsePreview &&
                (mesh->last_render_compact_display || complete_page_body) &&
                !mesh->last_render_used_pending_composite &&
                !exact_legacy_baseline_overlay)
                selector->discard_gpu_compact_replaced_geometry(
                    complete_page_body ? "complete_page_display_ready" : "compact_display_ready");
            if (committed_handoff_render_attempted &&
                hierarchy_working_override == nullptr &&
                !rendered_from_commit_handoff_working)
                self->m_gpu_paint_stroke_pipeline->
                    complete_persistent_hierarchy_commit_handoff(*stroke_mesh);
            if (hierarchy_working_override != nullptr &&
                !mesh->last_render_used_pending_composite &&
                hierarchy_working_view.resident &&
                hierarchy_working_view.publication_verified &&
                hierarchy_working_view.working_revision <=
                    self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_ready_serial) {
                const uint64_t previous_rendered_serial =
                    self->m_gpu_paint_stroke_session.
                        persistent_hierarchy_latest_rendered_serial;
                self->m_gpu_paint_stroke_session.
                    persistent_hierarchy_latest_rendered_serial = std::max(
                        previous_rendered_serial,
                        hierarchy_working_view.working_revision);
                if (hierarchy_working_view.working_revision >
                    previous_rendered_serial) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_hierarchy_render_visible"
                            << " mesh_idx=" << mesh_idx
                            << " stroke_id="
                            << self->m_gpu_paint_stroke_session.stroke_id
                            << " rendered_serial="
                            << hierarchy_working_view.working_revision;
                    });
                }
            }
            return;
        }

        // A SparsePreview source can become invalid between the earlier eligibility
        // check and the draw. Retain the reason and select a whole-mesh fallback
        // below, where Page authority must also validate the CPU display version.
        mesh->last_render_path_state = render_backend == RenderBackend::SparsePreview
            ? GpuPaintRenderPathState::SparsePreviewNotReady
            : GpuPaintRenderPathState::RendererNotReady;
        mesh->last_render_used_gpu = false;
    }

    // Page-native reentry deliberately has no compatibility CPU Store. Its
    // exact retained Page may still be uploading metadata when the first paint
    // frame arrives. ClearAll's empty annotation creates an eager selector, but
    // the restored Page still owns its deferred CPU projection in the mirror.
    // Keep this one qualified Pending state behind conversion; the conversion
    // timer owns polling and admits input only after an exact draw.
    const auto* entry_mirror = self->m_cpu_facet_state_mirror ?
        self->m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    const bool entry_cpu_mirror_deferred = entry_mirror && entry_mirror->selector_state_deferred;
    if ((selector->has_deferred_state() || selector->source_geometry_deferred() || entry_cpu_mirror_deferred) &&
        self->m_gpu_paint_entry_conversion_active &&
        mesh && stroke_mesh && self->m_gpu_paint_renderer && mesh->paged_store_residency &&
        mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) {
        const auto residency = mesh->paged_store_residency;
        const auto owner = residency->canonical_store_owner();
        const auto staged = residency->staged_page_baseline();
        const auto current = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        const auto palette = selector->gpu_paint_palette();
        const bool wireframe = selector->get_wireframe_needed() &&
            wxGetApp().plater()->is_wireframe_enabled() && wxGetApp().plater()->is_show_wireframe();
        const ModelObject* object = self->m_c && self->m_c->selection_info() ?
            self->m_c->selection_info()->model_object() : nullptr;
        const ModelVolume* volume = nullptr;
        if (object) {
            for (const auto* part : object->volumes)
                if (part && part->is_model_part() && part->id().id == stroke_mesh->authority_mesh_hash_volume_id) {
                    volume = part; break;
                }
        }
        GpuPaintPageEntryPendingDisplayState state;
        state.conversion_active = self->m_gpu_paint_entry_conversion_active;
        state.selector_deferred = (selector->has_deferred_state() || selector->source_geometry_deferred());
        state.cpu_mirror_deferred = entry_cpu_mirror_deferred;
        state.input_idle = !self->m_gpu_paint_stroke_session.active && !self->m_paint_stroke_active &&
            self->m_gpu_paint_queue.pending.empty() && !self->m_gpu_paint_queue.failed &&
            !self->m_gpu_paint_page_history_navigation_pending && !self->m_gpu_paint_history_reconcile_retry_pending &&
            self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle;
        state.residency_pending = residency->status() == GpuPaintPagedStoreResidencyStatus::Pending;
        state.residency_matches = residency->matches(staged.revision, staged.semantic_identity);
        state.publication_current = volume && owner &&
            self->gpu_paint_page_publication_current(*volume, *stroke_mesh, owner, current);
        state.render_resources_ready = mesh->initialized && mesh->lightweight_overlay && mesh->index_count > 0 &&
            mesh->source_position_buffer != 0u && mesh->source_facet_index_buffer != 0u &&
            mesh->source_position_tbo_texture != 0u && mesh->source_facet_index_tbo_texture != 0u &&
            mesh->source_facet_normal_tbo_texture != 0u && !wireframe &&
            !palette.empty() && palette.size() <= kSurfacePaintMaterialCount + 1u &&
            std::all_of(palette.begin(), palette.end(), [](const ColorRGBA& color) { return !color.is_transparent(); });
        state.page_authority_active = owner && owner->page_authority_active();
        state.lookup_fault = mesh->hierarchy_lookup_fault_latched;
        state.circuit_broken = !owner || owner->page_authority_circuit_broken();
        if (gpu_paint_page_entry_pending_wait_valid(state, staged, current,
                mesh->mesh_revision, mesh->domain_revision, uint32_t(mesh->source_facet_count))) {
            const auto clipping = get_clipping_plane_data();
            const auto& camera = wxGetApp().plater()->get_camera();
            const GpuPaintIndexedBodyGuides guides {
                clipping.z_range, m_parent.is_using_slope(),
                -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg)),
                trafo_matrix.linear().inverse().transpose().cast<float>(), false, {0.f, 0.f}
            };
            const bool drawn = self->m_gpu_paint_renderer->render_source_body_while_preparing(*mesh,
                palette, trafo_matrix, camera.get_view_matrix(), camera.get_projection_matrix(), clipping.clp_dataf, guides);
            restore_selector_render_shader("entry_page_residency_pending");
            if (drawn) {
                if (std::strcmp(mesh->last_page_recovery_status, "entry_residency_pending") != 0) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_entry_residency result=waiting"
                            << " mesh_idx=" << mesh_idx << " volume_id=" << volume->id().id
                            << " commit_revision=" << current.revision.commit_revision
                            << " published_page_exact=1 provisional=1 complete_frame_ack=0"
                            << " selector_deferred=" << state.selector_deferred
                            << " cpu_mirror_deferred=" << state.cpu_mirror_deferred
                            << " cpu_selector_expanded=0 owner_timer_poll=1";
                    });
                    mesh->last_page_recovery_status = "entry_residency_pending";
                }
                return;
            }
        }
    }

    if ((selector->has_deferred_state() || selector->source_geometry_deferred()) && self->m_gpu_paint_entry_conversion_active &&
        !self->m_gpu_paint_stroke_session.active && !self->m_paint_stroke_active &&
        self->m_gpu_paint_queue.pending.empty() && !self->gpu_paint_tool_uses_legacy_selector() &&
        mesh && stroke_mesh && self->m_gpu_paint_renderer && mesh->paged_store_residency &&
        mesh->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending &&
        stroke_mesh->sparse_hierarchy_store.initialized &&
        stroke_mesh->sparse_hierarchy_store.store.hierarchy().default_state() == SurfacePaintState::Unpainted &&
        mesh->paged_store_residency->matches(stroke_mesh->sparse_hierarchy_store.store.revision(),
            stroke_mesh->sparse_hierarchy_store.store.identity())) {
        const auto clipping = get_clipping_plane_data();
        const auto& camera = wxGetApp().plater()->get_camera();
        const GpuPaintIndexedBodyGuides guides {
            clipping.z_range, m_parent.is_using_slope(),
            -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg)),
            trafo_matrix.linear().inverse().transpose().cast<float>(),
            m_gpu_height_preview_active, {m_cursor_z, m_cursor_z + m_cursor_height}
        };
        if (self->m_gpu_paint_renderer->render_source_body_while_preparing(*mesh,
            selector->gpu_paint_palette(), trafo_matrix, camera.get_view_matrix(),
            camera.get_projection_matrix(), clipping.clp_dataf, guides)) {
            restore_selector_render_shader("after_deferred_entry_body");
            self->m_parent.schedule_extra_frame(50);
            return; // Provisional only. The entry dialog still owns readiness.
        }
        restore_selector_render_shader("deferred_entry_body_unavailable");
    }

    // A Page commit may deliberately leave both the CPU Store and selector at
    // an older revision. A failed GPU draw is not permission to expand/render
    // that old value, nor to capture it as a current committed framebuffer.
    const auto fallback_residency = mesh ? mesh->paged_store_residency : nullptr;
    const auto fallback_owner = fallback_residency ? fallback_residency->canonical_store_owner() : nullptr;
    const auto fallback_value = fallback_owner ? fallback_owner->current() : nullptr;
    const auto fallback_page = fallback_owner ? fallback_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
    const bool page_owned_display = (fallback_owner &&
        (fallback_owner->page_authority_active() || fallback_owner->page_authority_circuit_broken())) ||
        (display_page_baseline.valid() && display_page_baseline.page_authority);
    const bool exact_page_selector = page_owned_display && fallback_owner &&
        !self->m_gpu_paint_page_history_navigation_pending && !self->m_gpu_paint_history_reconcile_retry_pending &&
        !fallback_owner->page_authority_circuit_broken() && fallback_value && fallback_page.valid() && stroke_mesh && mesh &&
        fallback_page.root_count == mesh->source_facet_count &&
        fallback_page.revision.mesh_revision == mesh->mesh_revision &&
        fallback_page.revision.domain_revision == mesh->domain_revision &&
        stroke_mesh->source_facet_count == mesh->source_facet_count &&
        stroke_mesh->mesh_revision == mesh->mesh_revision &&
        stroke_mesh->domain_revision == mesh->domain_revision &&
        legacy_display_selector_matches_authority(stroke_mesh) &&
        fallback_value->matches(stroke_mesh->sparse_hierarchy_store.store.revision(),
            stroke_mesh->sparse_hierarchy_store.store.identity()) &&
        stroke_mesh->legacy_display_selector_address == selector &&
        stroke_mesh->legacy_display_selector_content_revision == selector->fill_region_revision() &&
        stroke_mesh->legacy_display_store_identity == stroke_mesh->sparse_hierarchy_store.store.identity() &&
        stroke_mesh->authority_mesh_hash_valid && stroke_mesh->authority_mesh_hash != 0u &&
        stroke_mesh->authority_mesh_hash_mesh_revision == mesh->mesh_revision &&
        stroke_mesh->legacy_display_mesh_hash == stroke_mesh->authority_mesh_hash;
    if (page_owned_display && !exact_page_selector) {
        bool recovered = false;
        bool recovered_exact_page = false;
        bool recovered_finalization_target = false;
        if (mesh && self->m_gpu_paint_renderer) {
            // The source mesh and CPU-derived compact display share the current
            // immutable Page identity, without relying on its failed GL lookup.
            const auto clipping = get_clipping_plane_data();
            const auto& camera = wxGetApp().plater()->get_camera();
            const bool wireframe = selector->get_wireframe_needed() &&
                wxGetApp().plater()->is_wireframe_enabled() && wxGetApp().plater()->is_show_wireframe();
            const GpuPaintIndexedBodyGuides guides {
                clipping.z_range, m_parent.is_using_slope(),
                -std::cos(Geometry::deg2rad(m_highlight_by_angle_threshold_deg)),
                trafo_matrix.linear().inverse().transpose().cast<float>(),
                m_gpu_height_preview_active, {m_cursor_z, m_cursor_z + m_cursor_height}
            };
            recovered = self->m_gpu_paint_renderer->render_page_recovery(*mesh,
                selector->gpu_paint_palette(), trafo_matrix, camera.get_view_matrix(),
                camera.get_projection_matrix(), clipping.clp_dataf, wireframe, &guides);
            recovered_exact_page = recovered && !mesh->last_render_provisional;
            restore_selector_render_shader("after_page_recovery");
            // A complete committed frame can retire its queue/history owner
            // even when later input is waiting behind it. Bind the receipt to
            // this finalization target before marking the overall preview as
            // provisional for that later input. Never acknowledge an old Page.
            GpuPaintCanonicalPageBaseline recovered_baseline;
            const auto& queue = self->m_gpu_paint_queue;
            const bool committed_queue_owner = !queue.failed && !queue.pending.empty() &&
                queue.pending.front() && queue.executing == queue.pending.front()->id &&
                queue.pending.front()->mesh_idx == mesh_idx && queue.pending.front()->authority_committed;
            // Allocation failure while adopting a directly accepted stroke
            // leaves the original transaction draining without a queue owner.
            // Its proven committed target must still cross the display barrier;
            // keep the input guard until durable finalization completes.
            const bool original_transaction_owner = queue.pending.empty() &&
                queue.executing == 0u && queue.capturing == 0u;
            recovered_finalization_target = recovered && !mesh->last_render_provisional &&
                self->m_gpu_paint_finalization_mesh_idx == mesh_idx &&
                gpu_paint_finalization_accepts_complete_frame(self->m_gpu_paint_finalization_state) &&
                self->m_gpu_paint_finalization_commit_result &&
                !self->m_gpu_paint_stroke_session.active &&
                !self->m_gpu_paint_page_history_navigation_pending &&
                !self->m_gpu_paint_history_reconcile_retry_pending &&
                (committed_queue_owner || original_transaction_owner) &&
                self->m_gpu_paint_finalization_display_identity.valid() &&
                exact_installed_page_authority(mesh, stroke_mesh,
                    self->m_gpu_paint_finalization_display_revision.commit_revision, &recovered_baseline) &&
                recovered_baseline.revision == self->m_gpu_paint_finalization_display_revision &&
                recovered_baseline.semantic_identity == self->m_gpu_paint_finalization_display_identity;
            // Recovery proves the immutable committed Page only, never the
            // user's additional accepted-but-uncommitted pointer input.
            if (self->m_gpu_paint_stroke_session.active || queue.authority_pending_count() != 0u ||
                self->m_gpu_paint_page_history_navigation_pending || self->m_gpu_paint_history_reconcile_retry_pending)
                mesh->last_render_provisional = true;
            if (display_page_baseline.valid() &&
                display_page_baseline.default_state == SurfacePaintState::Unpainted)
                selector->discard_gpu_compact_replaced_geometry("page_authority_stale_cpu_fallback");
            if (mesh->last_page_recovery_pending)
                self->m_parent.schedule_extra_frame(100);
        }
        // A verified, independent Page draw restores the displayed painting.
        // It does not certify the failed GPU lookup or any pending input.
        const bool current_page_drawn = recovered && mesh && fallback_owner &&
            !fallback_owner->page_authority_circuit_broken() &&
            page_baseline_exact_match(fallback_residency->page_baseline(), fallback_page);
        if (current_page_drawn && !mesh->last_render_provisional) {
            mesh->preview_warning_delay.reset();
            self->dismiss_gpu_paint_page_display_recovery_warning(mesh_idx);
        }
        if (recovered_finalization_target) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_recovery_finalization result=ack"
                    << " stroke_id=" << self->m_gpu_paint_finalization_stroke_id
                    << " commit_revision=" << self->m_gpu_paint_finalization_display_revision.commit_revision
                    << " successor_pending=" << self->m_gpu_paint_queue.authority_pending_count()
                    << " queue_owner_adopted=" << (self->m_gpu_paint_queue.executing != 0u)
                    << " preview_provisional=" << mesh->last_render_provisional
                    << " fault_latch_preserved=" << mesh->hierarchy_lookup_fault_latched;
            });
            self->advance_gpu_paint_finalization(mesh_idx, {}, true);
            if (!mesh->last_render_provisional)
                render_fill_hover_contour();
            return; // Complete this owner; queued successors retain their input.
        }
        if (recovered && mesh && !mesh->last_render_provisional) {
            render_fill_hover_contour();
            return; // A healthy committed display; no pending owner to acknowledge.
        }
        // History stages a private residency before switching the live owner.
        // Its normal asynchronous wait is not a failed display. Keep showing
        // the proven current Page provisionally and retry; real lookup faults,
        // rejected candidates and post-switch mismatches still report failure.
        const auto history_candidate = mesh ? mesh->page_authority_residency_pending : nullptr;
        const auto& history_progress = self->m_gpu_paint_history_reconcile_progress;
        const auto history_includes_mesh = [&] {
            if (size_t(mesh_idx) >= self->m_gpu_paint_history_volume_ids.size()) return false;
            const auto volume = self->m_gpu_paint_history_volume_ids[size_t(mesh_idx)];
            if (volume == history_progress.volume_id) return true;
            const auto edge = self->m_gpu_paint_history_transition_predecessors.find(
                std::max(history_progress.source_snapshot_time, history_progress.observed_snapshot_time));
            if (edge == self->m_gpu_paint_history_transition_predecessors.end() ||
                edge->second.volume_id != history_progress.volume_id) return false;
            const auto& ids = edge->second.companions;
            return std::find(ids.begin(), ids.end(), volume) != ids.end();
        };
        const bool history_residency_preparing = mesh && fallback_owner &&
            self->m_gpu_paint_page_history_navigation_pending &&
            history_progress.transition_valid && !history_progress.valid &&
            (recovered || mesh->last_page_recovery_pending) &&
            history_includes_mesh() &&
            !mesh->hierarchy_lookup_fault_latched && !fallback_owner->page_authority_circuit_broken() &&
            fallback_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            page_baseline_exact_match(fallback_residency->page_baseline(), fallback_page) &&
            fallback_page.revision.mesh_revision == mesh->mesh_revision &&
            fallback_page.revision.domain_revision == mesh->domain_revision &&
            fallback_page.root_count == mesh->source_facet_count &&
            history_candidate && history_candidate->canonical_store_owner() == fallback_owner &&
            (history_candidate->status() == GpuPaintPagedStoreResidencyStatus::Pending ||
             history_candidate->status() == GpuPaintPagedStoreResidencyStatus::Ready);
        if (history_residency_preparing)
            self->m_parent.schedule_extra_frame(100);
        GpuPaintClearAllPrivateResidencyWait clear_all_preparation;
        const auto clear_all_candidate = mesh ? mesh->page_authority_residency_pending : nullptr;
        if (clear_all_candidate) {
            const auto candidate_status = clear_all_candidate->status();
            const auto candidate_owner = clear_all_candidate->canonical_store_owner();
            clear_all_preparation.staged = clear_all_candidate->staged_page_baseline();
            clear_all_preparation.prepared_or_pending =
                candidate_status == GpuPaintPagedStoreResidencyStatus::Pending ||
                candidate_status == GpuPaintPagedStoreResidencyStatus::Ready;
            clear_all_preparation.same_current_owner = candidate_owner && fallback_owner &&
                candidate_owner == fallback_owner && !candidate_owner.owner_before(fallback_owner) &&
                !fallback_owner.owner_before(candidate_owner);
        }
        const bool clear_all_predecessor_wait = mesh && fallback_owner && fallback_residency &&
            fallback_owner->page_authority_active() &&
            !self->m_gpu_paint_stroke_session.active && !self->m_paint_stroke_active &&
            !self->m_gpu_paint_page_history_navigation_pending &&
            !self->m_gpu_paint_history_reconcile_retry_pending &&
            gpu_paint_clear_all_recovery_wait_valid(self->m_gpu_paint_queue, mesh_idx,
                fallback_residency->page_baseline(), fallback_page,
                mesh->mesh_revision, mesh->domain_revision, mesh->source_facet_count,
                recovered, fallback_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready,
                fallback_owner->page_authority_active(), mesh->hierarchy_lookup_fault_latched,
                fallback_owner->page_authority_circuit_broken(), clear_all_preparation);
        if (clear_all_predecessor_wait && self->m_gpu_paint_queue.pending.front()->id !=
                self->m_gpu_paint_page_display_recovery_clear_wait_id) {
            self->m_gpu_paint_page_display_recovery_clear_wait_id = self->m_gpu_paint_queue.pending.front()->id;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_display_recovery result="
                    << (self->m_gpu_paint_queue.pending.front()->clear_all_cold_waiting ?
                        "clear_all_cold_wait_exact_predecessor" : "clear_all_metadata_wait_exact_predecessor")
                    << " mesh_idx=" << mesh_idx
                    << " queue_id=" << self->m_gpu_paint_page_display_recovery_clear_wait_id
                    << " commit_revision=" << fallback_page.revision.commit_revision
                    << " candidate_preparing=" << clear_all_preparation.prepared_or_pending
                    << " candidate_owner_exact=" << clear_all_preparation.same_current_owner
                    << " provisional=1 warning_suppressed=1 complete_frame_ack=0";
            });
        }
        GpuPaintRegionPrivateResidencyWait region_preparation;
        const auto& region_session = self->m_gpu_paint_stroke_session;
        const auto* region_result = region_session.page_region_edit ? region_session.page_region_edit->result() : nullptr;
        if (region_result && region_result->status == GpuPaintTerminalPageCandidateStatus::Prepared) {
            region_preparation.staged = clear_all_preparation.staged;
            region_preparation.prepared_receipt = region_result->receipt;
            region_preparation.prepared_or_pending = clear_all_preparation.prepared_or_pending;
            region_preparation.same_current_owner = clear_all_preparation.same_current_owner;
        }
        const bool region_predecessor_wait = mesh && fallback_owner && fallback_residency &&
            recovered_exact_page && !mesh->hierarchy_lookup_fault_latched &&
            fallback_residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            fallback_owner->page_authority_active() && !fallback_owner->page_authority_circuit_broken() &&
            !self->m_gpu_paint_page_history_navigation_pending &&
            !self->m_gpu_paint_history_reconcile_retry_pending &&
            self->m_gpu_paint_finalization_state == GpuPaintFinalizationState::Draining &&
            !self->m_gpu_paint_finalization_page_authority_published &&
            self->m_gpu_paint_finalization_mesh_idx == mesh_idx && region_session.mesh_idx == mesh_idx &&
            region_session.mesh_revision == mesh->mesh_revision &&
            region_session.domain_revision == mesh->domain_revision &&
            fallback_page.root_count == mesh->source_facet_count &&
            gpu_paint_region_recovery_wait_valid(self->m_gpu_paint_queue, region_session,
                self->m_gpu_paint_finalization_stroke_id, fallback_residency->page_baseline(),
                fallback_page, region_preparation);
        if (region_predecessor_wait) {
            self->m_parent.schedule_extra_frame(100);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_display_recovery result=region_metadata_wait_exact_predecessor"
                    << " mesh_idx=" << mesh_idx << " stroke_id=" << region_session.stroke_id
                    << " queue_id=" << self->m_gpu_paint_queue.executing
                    << " commit_revision=" << fallback_page.revision.commit_revision
                    << " provisional=1 warning_suppressed=1 complete_frame_ack=0";
            });
        }
#ifdef __APPLE__
        // The first provisional frame can precede a successful compact upload
        // by one redraw. Give only this admitted, faulted Page one retry window.
        // Keep its fault latched and never acknowledge the provisional frame.
        if (recovered && mesh && mesh->last_page_recovery_pending &&
            mesh->hierarchy_lookup_fault_latched && !self->m_gpu_paint_entry_conversion_active) {
            const auto& projection = mesh->root_display_projection;
            if (projection && projection->compact_requested &&
                projection->publication_serial == mesh->hierarchy_lookup_fault_publication_serial &&
                projection->working_revision == mesh->hierarchy_lookup_fault_working_revision &&
                projection->logical_hash == mesh->hierarchy_lookup_fault_logical_hash &&
                PaintProfiling::timestamp_us() - projection->build_started_us < 250000u)
                return; // The pending recovery already scheduled another frame.
        }
#endif
        if (!self->m_gpu_paint_page_display_recovery_notified && !history_residency_preparing &&
            !clear_all_predecessor_wait && !region_predecessor_wait &&
            (!mesh || mesh->hierarchy_lookup_fault_latched || !mesh->last_page_recovery_pending)) {
            if (self->m_gpu_paint_entry_conversion_active) {
                self->abort_gpu_paint_entry(PaintEntryIssue::Display);
                return; // Do not keep a failed entry behind an endless progress dialog.
            }
            // A lookup miss can temporarily leave just the committed body
            // visible while a stroke is in flight or its replacement builds.
            // Never delay entry failure, a failed draw or broken authority.
            if (current_page_drawn && mesh->hierarchy_lookup_fault_latched &&
                !self->m_gpu_paint_queue.failed && !self->m_gpu_paint_page_history_navigation_pending &&
                !self->m_gpu_paint_history_reconcile_retry_pending &&
                (recovered_exact_page || mesh->last_page_recovery_pending) &&
                mesh->preview_warning_delay.waiting(PaintProfiling::timestamp_us())) {
                self->m_parent.schedule_extra_frame(100);
                return;
            }
            self->m_gpu_paint_page_display_recovery_notified = true;
            self->m_gpu_paint_page_display_recovery_mesh_idx = mesh_idx;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_display_recovery result=legacy_fallback_blocked"
                    << " mesh_idx=" << mesh_idx << " stale_selector_not_rendered=1"
                    << " recovery_body_drawn=" << PaintProfiling::bool_flag(recovered)
                    << " recovery_pending=" << PaintProfiling::bool_flag(mesh && mesh->last_page_recovery_pending)
                    << " page_owner_retained=1 model_mutated=0 history_mutated=0";
            });
            wxGetApp().plater()->get_notification_manager()->push_notification(NotificationType::GpuPaintPreviewIncomplete,
                NotificationManager::NotificationLevel::WarningNotificationLevel,
                _u8L("Painting preview is temporarily incomplete. Release the mouse button and wait. If it persists, reopen the painting tool and adjust the view."));
        }
        return; // Never capture a provisional image as the exact legacy baseline.
    }

    if (!exact_legacy_baseline_rendered) {
        if (selector->source_geometry_deferred() ||
                        (self->m_gpu_paint_entry_conversion_active && selector->has_deferred_state())) {
            // The entry coordinator alone admits a CPU expansion. A transient
            // Page/GL miss between timer ticks must not bypass that budget.
            restore_selector_render_shader("entry_cpu_expansion_blocked");
            self->m_parent.schedule_extra_frame(50);
            return;
        }
        selector->ensure_render_data_ready_for_cpu_fallback();
        if (mesh != nullptr)
            ++mesh->cpu_render_count;
        restore_selector_render_shader("before_cpu_fallback");
        selector->render(m_imgui, trafo_matrix, false);
    }
    if (self->m_gpu_paint_renderer != nullptr && mesh != nullptr) {
        const bool show_wireframe =
            selector->get_wireframe_needed() &&
            wxGetApp().plater()->is_wireframe_enabled() &&
            wxGetApp().plater()->is_show_wireframe();
        const GpuPaintResolvedPath display_path = resolve_gpu_paint_display_path(
            self->gpu_paint_path_config_for_display(mesh_idx),
            self->m_gpu_paint_config.gpu_first_enabled,
            self->m_gpu_paint_stroke_config.gpu_stroke_enabled);
        const Camera& camera = wxGetApp().plater()->get_camera();
        self->m_gpu_paint_renderer->capture_stable_frame_after_legacy_mesh(
            *mesh, selector->gpu_paint_palette(), trafo_matrix,
            camera.get_view_matrix(), camera.get_projection_matrix(),
            get_clipping_plane_data().clp_dataf, show_wireframe,
            display_path.render,
            PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
            m_parent.gpu_paint_background_signature());
    }
    // The Page-owned fallback above admits only an exact current selector.
    render_fill_hover_contour();
    if (exact_page_selector && mesh && !self->m_gpu_paint_stroke_session.active &&
        self->m_gpu_paint_queue.authority_pending_count() == 0u) {
        mesh->preview_warning_delay.reset();
        self->dismiss_gpu_paint_page_display_recovery_warning(mesh_idx);
    }
    self->advance_gpu_paint_finalization(mesh_idx, {}, true);
}

void GLGizmoPainterBase::dismiss_gpu_paint_page_display_recovery_warning(int mesh_idx)
{
    if (!m_gpu_paint_page_display_recovery_notified ||
        m_gpu_paint_page_display_recovery_mesh_idx != mesh_idx)
        return;
    wxGetApp().plater()->get_notification_manager()->close_notification_of_type(
        NotificationType::GpuPaintPreviewIncomplete);
    m_gpu_paint_page_display_recovery_notified = false;
    m_gpu_paint_page_display_recovery_mesh_idx = -1;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_display_recovery result=warning_closed_complete_frame"
            << " mesh_idx=" << mesh_idx << " complete_frame_required=1";
    });
}

void GLGizmoPainterBase::render_gpu_paint_mesh_debug_window() const
{
}

void GLGizmoPainterBase::rebuild_paint_bvh()
{
    if (m_paint_bvh == nullptr)
        m_paint_bvh = std::make_unique<PaintBVH>();
    else
        m_paint_bvh->clear();

    const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const std::vector<const ModelVolume*> volumes = collect_model_part_volumes(mo);

    if (volumes.empty()) {
        for (auto& selector : m_triangle_selectors)
            if (selector)
                selector->clear_paint_chunk_tree();
        reset_stroke_chunk_buffers();
        return;
    }

    std::vector<const TriangleMesh*> meshes;
    meshes.reserve(volumes.size());
    for (const ModelVolume* mv : volumes)
        meshes.emplace_back(&mv->mesh());

    m_paint_bvh->rebuild(meshes, m_paint_bvh_build_params);
    reset_stroke_chunk_buffers();

    for (size_t mesh_idx = 0; mesh_idx < m_triangle_selectors.size(); ++mesh_idx) {
        if (!m_triangle_selectors[mesh_idx])
            continue;

        const MeshChunkTree* tree = (m_paint_bvh != nullptr) ? m_paint_bvh->tree(static_cast<int>(mesh_idx)) : nullptr;
        if (tree != nullptr)
            m_triangle_selectors[mesh_idx]->set_paint_chunk_tree(tree);
        else
            m_triangle_selectors[mesh_idx]->clear_paint_chunk_tree();
    }
}

void GLGizmoPainterBase::reset_stroke_chunk_buffers()
{
    m_stroke_candidate_chunks.assign(m_triangle_selectors.size(), {});
    m_stroke_dirty_chunks.assign(m_triangle_selectors.size(), {});
}

const MeshChunkTree* GLGizmoPainterBase::paint_chunk_tree(int mesh_idx) const
{
    return m_paint_bvh != nullptr ? m_paint_bvh->tree(mesh_idx) : nullptr;
}

float GLGizmoPainterBase::paint_bvh_query_radius_local(const Transform3d& trafo_matrix, float radius_world) const
{
    // A world sphere maps to a local ellipsoid. Its enclosing local sphere uses
    // r / sigma_min(M), which intentionally permits false-positive chunks but
    // guarantees that non-uniform scale cannot create a broadphase false negative.
    return surface_paint_conservative_local_radius(
        make_surface_paint_transform_metric(trafo_matrix), radius_world);
}

void GLGizmoPainterBase::collect_candidate_chunks_for_point(const ProjectedMousePosition& hit, std::vector<int>& out_chunks) const
{
    out_chunks.clear();
    if (hit.mesh_idx < 0)
        return;

    collect_candidate_chunks_for_facet(hit.mesh_idx, static_cast<int>(hit.facet_idx), out_chunks);
}

void GLGizmoPainterBase::collect_candidate_chunks_for_facet(int mesh_idx, int facet_idx, std::vector<int>& out_chunks) const
{
    out_chunks.clear();
    if (m_paint_bvh == nullptr)
        return;

    const int chunk_id = m_paint_bvh->chunk_for_facet(mesh_idx, facet_idx);
    if (chunk_id >= 0)
        out_chunks.emplace_back(chunk_id);
}

void GLGizmoPainterBase::collect_candidate_chunks_for_sphere(int mesh_idx, const Vec3f& center, float radius_local, std::vector<int>& out_chunks) const
{
    out_chunks.clear();
    if (m_paint_bvh == nullptr)
        return;

    m_paint_bvh->query_sphere(mesh_idx, center, radius_local, out_chunks);
    sort_unique_local(out_chunks);
}

void GLGizmoPainterBase::collect_candidate_chunks_for_capsule(int mesh_idx, const Vec3f& p0, const Vec3f& p1, float radius_local, std::vector<int>& out_chunks) const
{
    out_chunks.clear();
    if (m_paint_bvh == nullptr)
        return;

    m_paint_bvh->query_capsule(mesh_idx, p0, p1, radius_local, out_chunks);
    sort_unique_local(out_chunks);
}

bool GLGizmoPainterBase::consume_selector_changed_chunks(int mesh_idx, bool paint_changed, std::vector<int>& out_chunks, std::vector<int>* out_source_facets)
{
    out_chunks.clear();
    std::vector<int> dirty_source_facets;

    if (mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()) || m_triangle_selectors[mesh_idx] == nullptr)
        return false;

    TriangleSelectorGUI* selector = m_triangle_selectors[mesh_idx].get();
    selector->consume_pending_render_changed_source_facets(dirty_source_facets);
    if (paint_changed) {
        std::vector<int> paint_source_facets;
        selector->consume_pending_paint_changed_source_facets(paint_source_facets);
        append_unique_local(dirty_source_facets, paint_source_facets);
    }

    for (const int facet_idx : dirty_source_facets) {
        const int chunk_id = m_paint_bvh != nullptr ? m_paint_bvh->chunk_for_facet(mesh_idx, facet_idx) : -1;
        if (chunk_id >= 0)
            out_chunks.emplace_back(chunk_id);
    }

    sort_unique_local(out_chunks);
    if (out_source_facets != nullptr)
        *out_source_facets = dirty_source_facets;

    if (!out_chunks.empty())
        record_candidate_chunks(mesh_idx, out_chunks, true);
    return !dirty_source_facets.empty();
}

void GLGizmoPainterBase::record_candidate_chunks(int mesh_idx, const std::vector<int>& chunk_ids, bool include_query_stats)
{
    if (mesh_idx < 0)
        return;

    if (static_cast<size_t>(mesh_idx) >= m_stroke_candidate_chunks.size())
        m_stroke_candidate_chunks.resize(static_cast<size_t>(mesh_idx) + 1);

    append_unique_local(m_stroke_candidate_chunks[static_cast<size_t>(mesh_idx)], chunk_ids);

    if (include_query_stats && m_paint_bvh != nullptr) {
        const PaintBVHQueryStats& stats = m_paint_bvh->last_query_stats();
        m_stroke_profile.chunk_query_calls += 1;
        m_stroke_profile.chunk_candidate_total += stats.emitted_chunks;
        m_stroke_profile.chunk_query_node_bbox_tests += stats.node_bbox_tests;
        m_stroke_profile.chunk_query_node_hits += stats.node_hits;
        m_stroke_profile.chunk_query_chunk_bbox_tests += stats.chunk_bbox_tests;
    }
}

void GLGizmoPainterBase::mark_paint_chunks_dirty(int mesh_idx, const std::vector<int>& chunk_ids, PaintChunkDirtyFlags flags)
{
    if (mesh_idx < 0 || chunk_ids.empty())
        return;

    if (m_paint_bvh != nullptr)
        m_paint_bvh->mark_chunks_dirty(mesh_idx, chunk_ids, flags);

    if (static_cast<size_t>(mesh_idx) >= m_stroke_dirty_chunks.size())
        m_stroke_dirty_chunks.resize(static_cast<size_t>(mesh_idx) + 1);

    append_unique_local(m_stroke_dirty_chunks[static_cast<size_t>(mesh_idx)], chunk_ids);
    m_stroke_profile.dirty_chunk_mark_calls += 1;
    m_stroke_profile.dirty_chunk_total += chunk_ids.size();
}

void GLGizmoPainterBase::consume_selector_dirty_chunks(int mesh_idx, std::vector<int>& out_chunks, PaintChunkDirtyFlags flags)
{
    out_chunks.clear();
    if (m_paint_bvh != nullptr)
        m_paint_bvh->consume_dirty_chunks(mesh_idx, out_chunks, flags);
    sort_unique_local(out_chunks);
}

void GLGizmoPainterBase::begin_stroke_profile()
{
    if (m_paint_stroke_active)
        return;

    cancel_gpu_paint_idle_cold_history("stroke_profile");
    m_paint_stroke_active = true;
    m_paint_drag_event_count = 0;
    m_stroke_profile = StrokeProfile();
    m_stroke_profile.stroke_id = ++m_paint_stroke_id;
    m_stroke_profile.started_ts_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    m_stroke_render_baseline = collect_render_data_totals();
}

void GLGizmoPainterBase::accumulate_gpu_preview_stroke_profile(const GpuPaintStrokeSession& session)
{
    if (!m_paint_stroke_active)
        return;

    m_stroke_profile.gpu_resolved_path = session.resolved_path;
    m_stroke_profile.gpu_path_snapshot_valid = session.active || session.stroke_id != 0;
    m_stroke_profile.gpu_mesh_revision = session.mesh_revision;
    m_stroke_profile.gpu_domain_revision = session.domain_revision;
    m_stroke_profile.gpu_base_commit_revision = session.base_commit_revision;

    m_stroke_profile.gpu_hierarchy_accepted_serial = std::max(
        m_stroke_profile.gpu_hierarchy_accepted_serial,
        session.persistent_hierarchy_latest_accepted_sample_serial);
    m_stroke_profile.gpu_hierarchy_queued_serial = std::max(
        m_stroke_profile.gpu_hierarchy_queued_serial,
        session.persistent_hierarchy_latest_queued_serial);
    m_stroke_profile.gpu_hierarchy_ready_serial = std::max(
        m_stroke_profile.gpu_hierarchy_ready_serial,
        session.persistent_hierarchy_latest_ready_serial);
    m_stroke_profile.gpu_hierarchy_rendered_serial = std::max(
        m_stroke_profile.gpu_hierarchy_rendered_serial,
        session.persistent_hierarchy_latest_rendered_serial);
    m_stroke_profile.gpu_hierarchy_commit_qualified_serial = std::max(
        m_stroke_profile.gpu_hierarchy_commit_qualified_serial,
        session.persistent_hierarchy_latest_commit_qualified_serial);
    m_stroke_profile.gpu_hierarchy_capacity_issue_flags |=
        session.persistent_hierarchy_capacity_issue_flags;
    m_stroke_profile.gpu_hierarchy_last_state =
        session.persistent_hierarchy_last_state;
    if (session.persistent_hierarchy_failure_reason !=
        GpuPaintHierarchyFailureReason::None)
        m_stroke_profile.gpu_hierarchy_failure_reason =
            session.persistent_hierarchy_failure_reason;

    if (session.last_counters.sample_count == 0)
        return;

    m_stroke_profile.gpu_stroke_sample_count += session.last_counters.sample_count;
    m_stroke_profile.gpu_chunk_cull_dispatch_count += session.last_counters.gpu_chunk_cull_dispatch_count;
    m_stroke_profile.gpu_facet_coverage_dispatch_count += session.last_counters.gpu_facet_coverage_dispatch_count;
    m_stroke_profile.gpu_facet_state_write_dispatch_count += session.last_counters.gpu_facet_state_write_dispatch_count;
    m_stroke_profile.gpu_candidate_chunk_count += session.last_counters.gpu_candidate_chunk_count;
    m_stroke_profile.gpu_covered_domain_cell_count += session.last_counters.gpu_covered_domain_cell_count;
    m_stroke_profile.gpu_dirty_written_facet_count += session.last_counters.gpu_dirty_written_facet_count;
    m_stroke_profile.gpu_dirty_written_cell_count += session.last_counters.gpu_dirty_written_cell_count;
    m_stroke_profile.gpu_readback_facet_count += session.last_counters.gpu_readback_facet_count;
    m_stroke_profile.gpu_readback_cell_count += session.last_counters.gpu_readback_cell_count;
    m_stroke_profile.gpu_fallback_count += session.last_counters.gpu_fallback_count;
    m_stroke_profile.gpu_chunk_cull_mismatch_count += session.last_counters.gpu_chunk_cull_mismatch_count;
    m_stroke_profile.gpu_region_visited_facet_count += session.last_counters.gpu_region_visited_facet_count;
    m_stroke_profile.gpu_region_frontier_step_count += session.last_counters.gpu_region_frontier_step_count;
    m_stroke_profile.gpu_region_accepted_facet_count += session.last_counters.gpu_region_accepted_facet_count;
    m_stroke_profile.gpu_coverage_boundary_test_cell_count += session.last_counters.gpu_coverage_boundary_test_cell_count;
    m_stroke_profile.gpu_coverage_boundary_rejected_cell_count += session.last_counters.gpu_coverage_boundary_rejected_cell_count;
    m_stroke_profile.gpu_coverage_weighted_accepted_cell_count += session.last_counters.gpu_coverage_weighted_accepted_cell_count;
    m_stroke_profile.gpu_coverage_weighted_rejected_cell_count += session.last_counters.gpu_coverage_weighted_rejected_cell_count;
    m_stroke_profile.gpu_region_rejected_cell_count += session.last_counters.gpu_region_rejected_cell_count;
    m_stroke_profile.gpu_region_cross_facet_accepted_count += session.last_counters.gpu_region_cross_facet_accepted_count;
    m_stroke_profile.gpu_region_cross_facet_rejected_count += session.last_counters.gpu_region_cross_facet_rejected_count;
    if (session.last_fallback_reason != GpuPaintPreviewFallbackReason::None)
        m_stroke_profile.gpu_last_fallback_reason = session.last_fallback_reason;
}

void GLGizmoPainterBase::accumulate_selector_stroke_profile(int mesh_idx)
{
    if (!m_paint_stroke_active || mesh_idx < 0 || mesh_idx >= static_cast<int>(m_triangle_selectors.size()) || m_triangle_selectors[mesh_idx] == nullptr)
        return;

    const TriangleSelector::PaintOpStats& stats = m_triangle_selectors[mesh_idx]->last_paint_op_stats();
    m_stroke_profile.paint_op_calls += 1;
    m_stroke_profile.paint_total_us += stats.elapsed_us;
    m_stroke_profile.paint_max_us = std::max<uint64_t>(m_stroke_profile.paint_max_us, stats.elapsed_us);
    m_stroke_profile.visited_facets += stats.visited_facets;
    m_stroke_profile.split_calls += stats.split_calls;
    m_stroke_profile.perform_split_calls += stats.perform_split_calls;
    m_stroke_profile.midpoint_allocations += stats.midpoint_allocations;
    m_stroke_profile.midpoint_reuses += stats.midpoint_reuses;
    m_stroke_profile.remove_useless_children_calls += stats.remove_useless_children_calls;
    m_stroke_profile.garbage_collect_calls += stats.garbage_collect_calls;
    m_stroke_profile.queue_pushes += stats.queue_pushes;
    m_stroke_profile.neighbors_precompute_us += stats.neighbors_precompute_us;

    switch (stats.operation) {
    case TriangleSelector::PaintOpStats::Operation::SelectPatch: ++m_stroke_profile.select_patch_calls; break;
    case TriangleSelector::PaintOpStats::Operation::SeedFill:    ++m_stroke_profile.seed_fill_calls; break;
    case TriangleSelector::PaintOpStats::Operation::BucketFill:  ++m_stroke_profile.bucket_fill_calls; break;
    case TriangleSelector::PaintOpStats::Operation::None:
    default:
        break;
    }
}

void GLGizmoPainterBase::accumulate_raycast_stroke_profile(uint64_t elapsed_us, int hit_mesh_count, bool cache_hit) const
{
    if (!m_paint_stroke_active)
        return;

    m_stroke_profile.raycast_calls += 1;
    m_stroke_profile.raycast_total_us += elapsed_us;
    m_stroke_profile.raycast_max_us = std::max<uint64_t>(m_stroke_profile.raycast_max_us, elapsed_us);
    m_stroke_profile.raycast_hit_mesh_total += static_cast<uint64_t>(std::max(hit_mesh_count, 0));
    if (cache_hit)
        m_stroke_profile.raycast_cache_hits += 1;
}

void GLGizmoPainterBase::finish_stroke_profile(const char* event_name, uint64_t commit_us)
{
    if (!m_paint_stroke_active)
        return;

    m_stroke_profile.commit_us = commit_us;

    const char* safe_event_name = event_name != nullptr ? event_name : "unknown";
    const uint64_t finished_ts_us = PaintProfiling::timestamp_us();
    const uint64_t stroke_elapsed_us = (m_stroke_profile.started_ts_us != 0 && finished_ts_us >= m_stroke_profile.started_ts_us) ?
        (finished_ts_us - m_stroke_profile.started_ts_us) :
        0;
    const bool gpu_commit_used_readback = m_stroke_profile.gpu_commit_route == GpuPaintCommitRoute::GpuReadback;

    const RenderDataTotals render_totals = collect_render_data_totals();
    const uint64_t render_requests = render_totals.request_total >= m_stroke_render_baseline.request_total ?
        (render_totals.request_total - m_stroke_render_baseline.request_total) : 0;
    const uint64_t render_paint_changed_requests = render_totals.paint_changed_request_total >= m_stroke_render_baseline.paint_changed_request_total ?
        (render_totals.paint_changed_request_total - m_stroke_render_baseline.paint_changed_request_total) : 0;
    const uint64_t render_updates = render_totals.update_total >= m_stroke_render_baseline.update_total ?
        (render_totals.update_total - m_stroke_render_baseline.update_total) : 0;

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=stroke_summary"
            << " event=" << PaintProfiling::sanitize_value(safe_event_name)
            << " stroke_id=" << m_stroke_profile.stroke_id
            << " painter=" << profiling_painter_name(get_painter_type())
            << " drag_events=" << m_paint_drag_event_count
            << " stroke_elapsed_us=" << stroke_elapsed_us
            << " upstream_drag_events=" << m_stroke_profile.upstream_drag_event_count
            << " upstream_completed_events=" << m_stroke_profile.upstream_completed_event_count
            << " upstream_adaptive_deferred_events="
            << m_stroke_profile.upstream_adaptive_deferred_event_count
            << " upstream_adaptive_spacing_max_px="
            << m_stroke_profile.upstream_adaptive_spacing_max_px
            << " upstream_event_gap_count=" << m_stroke_profile.upstream_event_gap_count
            << " upstream_event_gap_total_us=" << m_stroke_profile.upstream_event_gap_total_us
            << " upstream_event_gap_max_us=" << m_stroke_profile.upstream_event_gap_max_us
            << " upstream_setup_total_us=" << m_stroke_profile.upstream_setup_total_us
            << " upstream_setup_max_us=" << m_stroke_profile.upstream_setup_max_us
            << " upstream_projection_total_us=" << m_stroke_profile.upstream_projection_total_us
            << " upstream_projection_max_us=" << m_stroke_profile.upstream_projection_max_us
            << " upstream_projection_input_positions=" << m_stroke_profile.upstream_projection_input_position_count
            << " upstream_projection_raycast_positions=" << m_stroke_profile.upstream_projection_raycast_position_count
            << " upstream_projection_output_positions=" << m_stroke_profile.upstream_projection_output_position_count
            << " upstream_projection_closest_facet_calls=" << m_stroke_profile.upstream_projection_closest_facet_count
            << " upstream_support_total_us=" << m_stroke_profile.upstream_support_total_us
            << " upstream_support_max_us=" << m_stroke_profile.upstream_support_max_us
            << " upstream_begin_total_us=" << m_stroke_profile.upstream_begin_total_us
            << " upstream_begin_max_us=" << m_stroke_profile.upstream_begin_max_us
            << " upstream_cursor_sample_total_us=" << m_stroke_profile.upstream_cursor_sample_total_us
            << " upstream_cursor_sample_max_us=" << m_stroke_profile.upstream_cursor_sample_max_us
            << " upstream_append_total_us=" << m_stroke_profile.upstream_append_total_us
            << " upstream_append_max_us=" << m_stroke_profile.upstream_append_max_us
            << " upstream_dirty_total_us=" << m_stroke_profile.upstream_dirty_total_us
            << " upstream_dirty_max_us=" << m_stroke_profile.upstream_dirty_max_us
            << " upstream_handler_total_us=" << m_stroke_profile.upstream_handler_total_us
            << " upstream_handler_max_us=" << m_stroke_profile.upstream_handler_max_us
            << " raycast_calls=" << m_stroke_profile.raycast_calls
            << " raycast_cache_hits=" << m_stroke_profile.raycast_cache_hits
            << " raycast_total_us=" << m_stroke_profile.raycast_total_us
            << " raycast_max_us=" << m_stroke_profile.raycast_max_us
            << " paint_op_calls=" << m_stroke_profile.paint_op_calls
            << " select_patch_calls=" << m_stroke_profile.select_patch_calls
            << " seed_fill_calls=" << m_stroke_profile.seed_fill_calls
            << " bucket_fill_calls=" << m_stroke_profile.bucket_fill_calls
            << " paint_total_us=" << m_stroke_profile.paint_total_us
            << " paint_max_us=" << m_stroke_profile.paint_max_us
            << " visited_facets=" << m_stroke_profile.visited_facets
            << " split_calls=" << m_stroke_profile.split_calls
            << " perform_split_calls=" << m_stroke_profile.perform_split_calls
            << " midpoint_allocations=" << m_stroke_profile.midpoint_allocations
            << " midpoint_reuses=" << m_stroke_profile.midpoint_reuses
            << " remove_useless_children_calls=" << m_stroke_profile.remove_useless_children_calls
            << " chunk_query_calls=" << m_stroke_profile.chunk_query_calls
            << " chunk_candidate_total=" << m_stroke_profile.chunk_candidate_total
            << " dirty_chunk_mark_calls=" << m_stroke_profile.dirty_chunk_mark_calls
            << " dirty_chunk_total=" << m_stroke_profile.dirty_chunk_total
            << " gpu_supported_scope=" << (m_stroke_profile.gpu_supported_scope ? 1 : 0)
            << " gpu_supported_scope_reason=" << gpu_paint_stroke_support_reason_name(m_stroke_profile.gpu_supported_scope_reason)
            << " paint_contract_version=" << m_stroke_profile.gpu_resolved_path.contract_version
            << " gpu_precision_backend=" << gpu_paint_precision_mode_name(m_stroke_profile.gpu_resolved_path.precision)
            << " gpu_domain_backend=" << gpu_paint_domain_backend_name(m_stroke_profile.gpu_resolved_path.domain)
            << " gpu_topology_backend=" << gpu_paint_topology_backend_name(m_stroke_profile.gpu_resolved_path.topology)
            << " gpu_coverage_backend=" << gpu_paint_coverage_backend_name(m_stroke_profile.gpu_resolved_path.coverage)
            << " gpu_commit_backend=" << gpu_paint_commit_backend_name(m_stroke_profile.gpu_resolved_path.commit)
            << " gpu_rollout_stage=" << gpu_paint_hierarchy_rollout_stage_name(m_stroke_profile.gpu_resolved_path.rollout_stage)
            << " gpu_readback_backend=" << gpu_paint_readback_backend_name(m_stroke_profile.gpu_resolved_path.readback)
            << " gpu_path_fallback_reason=" << gpu_paint_path_fallback_reason_name(m_stroke_profile.gpu_resolved_path.fallback_reason)
            << " gpu_path_downgraded=" << (m_stroke_profile.gpu_resolved_path.downgraded ? 1 : 0)
            << " gpu_path_snapshot_valid=" << (m_stroke_profile.gpu_path_snapshot_valid ? 1 : 0)
            << " gpu_mesh_revision=" << m_stroke_profile.gpu_mesh_revision
            << " gpu_domain_revision=" << m_stroke_profile.gpu_domain_revision
            << " gpu_base_commit_revision=" << m_stroke_profile.gpu_base_commit_revision
            << " gpu_stroke_sample_count=" << m_stroke_profile.gpu_stroke_sample_count
            << " gpu_chunk_cull_dispatch_count=" << m_stroke_profile.gpu_chunk_cull_dispatch_count
            << " gpu_facet_coverage_dispatch_count=" << m_stroke_profile.gpu_facet_coverage_dispatch_count
            << " gpu_facet_state_write_dispatch_count=" << m_stroke_profile.gpu_facet_state_write_dispatch_count
            << " gpu_candidate_chunk_count=" << m_stroke_profile.gpu_candidate_chunk_count
            << " gpu_covered_domain_cell_count=" << m_stroke_profile.gpu_covered_domain_cell_count
            << " gpu_dirty_written_facet_count=" << m_stroke_profile.gpu_dirty_written_facet_count
            << " gpu_dirty_written_cell_count=" << m_stroke_profile.gpu_dirty_written_cell_count
            << " gpu_readback_facet_count=" << m_stroke_profile.gpu_readback_facet_count
            << " gpu_readback_cell_count=" << m_stroke_profile.gpu_readback_cell_count
            << " gpu_fallback_count=" << m_stroke_profile.gpu_fallback_count
            << " gpu_fallback_reason=" << gpu_paint_preview_fallback_reason_name(m_stroke_profile.gpu_last_fallback_reason)
            << " gpu_commit_route=" << gpu_paint_commit_route_name(m_stroke_profile.gpu_commit_route)
            << " gpu_commit_used_readback=" << (gpu_commit_used_readback ? 1 : 0)
            << " gpu_commit_fallback_count=" << m_stroke_profile.gpu_commit_fallback_count
            << " gpu_commit_fallback_reason=" << gpu_paint_commit_fallback_reason_name(m_stroke_profile.gpu_commit_fallback_reason)
            << " gpu_commit_failure_stage="
            << gpu_paint_authority_commit_stage_name(
                   m_stroke_profile.gpu_commit_failure_stage)
            << " gpu_commit_failure_detail="
            << gpu_paint_authority_commit_failure_reason_name(
                   m_stroke_profile.gpu_commit_failure_detail)
            << " gpu_compatibility_deferred="
            << PaintProfiling::bool_flag(
                   m_stroke_profile.gpu_compatibility_deferred)
            << " gpu_compatibility_prepare_status="
            << gpu_paint_hierarchy_compatibility_status_name(
                   m_stroke_profile.gpu_compatibility_prepare_status)
            << " gpu_compatibility_required_nodes="
            << m_stroke_profile.gpu_compatibility_required_nodes
            << " gpu_compatibility_required_leaves="
            << m_stroke_profile.gpu_compatibility_required_leaves
            << " gpu_compatibility_required_bytes="
            << m_stroke_profile.gpu_compatibility_required_bytes
            << " gpu_hierarchy_state="
            << gpu_paint_hierarchy_sample_state_name(
                   m_stroke_profile.gpu_hierarchy_last_state)
            << " gpu_hierarchy_accepted_serial="
            << m_stroke_profile.gpu_hierarchy_accepted_serial
            << " gpu_hierarchy_queued_serial="
            << m_stroke_profile.gpu_hierarchy_queued_serial
            << " gpu_hierarchy_ready_serial="
            << m_stroke_profile.gpu_hierarchy_ready_serial
            << " gpu_hierarchy_rendered_serial="
            << m_stroke_profile.gpu_hierarchy_rendered_serial
            << " gpu_hierarchy_commit_qualified_serial="
            << m_stroke_profile.gpu_hierarchy_commit_qualified_serial
            << " gpu_hierarchy_failure_reason="
            << gpu_paint_hierarchy_failure_reason_name(
                   m_stroke_profile.gpu_hierarchy_failure_reason)
            << " gpu_hierarchy_capacity_issue_flags="
            << m_stroke_profile.gpu_hierarchy_capacity_issue_flags
            << " gpu_domain_authoritative=" << (m_stroke_profile.gpu_domain_authoritative ? 1 : 0)
            << " gpu_coverage_mode=hard_sampling"
            << " gpu_coverage_falloff=hard_sphere"
            << " gpu_coverage_sigma_ratio=0"
            << " gpu_coverage_accept_threshold=0.75"
            << " gpu_coverage_edge_threshold=0"
            << " gpu_chunk_cull_mismatch_count=" << m_stroke_profile.gpu_chunk_cull_mismatch_count
            << " gpu_region_visited_facets=" << m_stroke_profile.gpu_region_visited_facet_count
            << " gpu_region_frontier_steps=" << m_stroke_profile.gpu_region_frontier_step_count
            << " gpu_region_accepted_facets=" << m_stroke_profile.gpu_region_accepted_facet_count
            << " gpu_coverage_boundary_test_cells=" << m_stroke_profile.gpu_coverage_boundary_test_cell_count
            << " gpu_coverage_boundary_rejected_cells=" << m_stroke_profile.gpu_coverage_boundary_rejected_cell_count
            << " gpu_coverage_weighted_accepted_cells=" << m_stroke_profile.gpu_coverage_weighted_accepted_cell_count
            << " gpu_coverage_weighted_rejected_cells=" << m_stroke_profile.gpu_coverage_weighted_rejected_cell_count
            << " gpu_region_rejected_cells=" << m_stroke_profile.gpu_region_rejected_cell_count
            << " gpu_region_cross_facet_accepted=" << m_stroke_profile.gpu_region_cross_facet_accepted_count
            << " gpu_region_cross_facet_rejected=" << m_stroke_profile.gpu_region_cross_facet_rejected_count
            << " commit_us=" << m_stroke_profile.commit_us;
    });

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=stroke_render_summary"
            << " event=" << PaintProfiling::sanitize_value(safe_event_name)
            << " stroke_id=" << m_stroke_profile.stroke_id
            << " painter=" << profiling_painter_name(get_painter_type())
            << " render_requests=" << render_requests
            << " render_paint_changed_requests=" << render_paint_changed_requests
            << " render_updates=" << render_updates;
    });

    m_paint_stroke_active = false;
}


bool GLGizmoPainterBase::gpu_paint_finalization_active() const
{
    return m_gpu_paint_finalization_state != GpuPaintFinalizationState::Idle;
}

void GLGizmoPainterBase::schedule_gpu_paint_finalization_tick()
{
    if (!gpu_paint_finalization_can_tick(m_gpu_paint_finalization_state) ||
        m_gpu_paint_finalization_stroke_id == 0u ||
        m_gpu_paint_finalization_tick_queued)
        return;

    // Productive owner-thread steps may continue without another timer round
    // trip. Bound both each callback and the immediate event chain. Pending
    // brush previews refresh at most once per display interval; actual input
    // and camera events still use the normal rendering path.
    m_gpu_paint_finalization_tick_queued = true;
    auto& schedule = m_gpu_paint_finalization_schedule;
    const uint64_t scheduled_us = PaintProfiling::timestamp_us();
    const bool height_fast_drain =
        m_gpu_paint_stroke_session.active &&
        m_gpu_paint_stroke_session.working_operation ==
            GpuPaintWorkingOperation::HeightRange &&
        m_gpu_paint_stroke_session.
            persistent_hierarchy_height_input_frozen;
    const bool immediate = m_gpu_paint_finalization_background_wait &&
        gpu_paint_allow_immediate_progress(schedule.immediate_chain,
            schedule.immediate_chain == 0 ? 0u : scheduled_us - schedule.chain_started_us,
            schedule.immediate_requested, height_fast_drain);
    if (immediate) {
        if (schedule.immediate_chain == 0) schedule.chain_started_us = scheduled_us;
        ++schedule.immediate_chain;
    } else {
        if (schedule.immediate_requested) ++schedule.budget_yields;
        schedule.immediate_chain = 0;
        schedule.chain_started_us = 0;
    }
    schedule.immediate_requested = false;
    schedule.scheduled_immediate = !m_gpu_paint_finalization_background_wait || immediate;
    schedule.scheduled_delay_ms = schedule.scheduled_immediate ? 0 : m_gpu_paint_finalization_poll_interval_ms;
    schedule.scheduled_us = scheduled_us;
    const uint64_t stroke_id = m_gpu_paint_finalization_stroke_id;
    const uint64_t generation = m_gpu_paint_callback_generation;
    const std::weak_ptr<uint8_t> lifetime =
        m_gpu_paint_finalization_lifetime;
    if (height_fast_drain) PaintProfiling::begin_gui_wait_trace(stroke_id);
    auto callback = [this, stroke_id, generation, lifetime](const GpuPaintProgressDelivery& receipt) {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
            stroke_id != m_gpu_paint_finalization_stroke_id)
            return;
        m_gpu_paint_finalization_tick_queued = false;
        if (!gpu_paint_finalization_can_tick(m_gpu_paint_finalization_state))
            return;

        const uint64_t callback_started_us = PaintProfiling::timestamp_us();
        uint64_t notified_us = receipt.notified_us;
        const char* wake_backend = receipt.wake_backend;
        auto& schedule = m_gpu_paint_finalization_schedule;
        const bool height_fast_drain =
            m_gpu_paint_stroke_session.active &&
            m_gpu_paint_stroke_session.working_operation ==
                GpuPaintWorkingOperation::HeightRange &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_height_input_frozen;
        const uint64_t wake_delay_us = callback_started_us - schedule.scheduled_us;
        if (notified_us == 0u) notified_us = schedule.scheduled_us;
        const uint64_t due_us = schedule.scheduled_us + uint64_t(schedule.scheduled_delay_ms) * 1000u;
        const uint64_t deadline_late_us = notified_us > due_us ? notified_us - due_us : 0u;
        const uint64_t gui_queue_us = callback_started_us > notified_us ? callback_started_us - notified_us : 0u;
        schedule.deadline_late_total_us += deadline_late_us;
        schedule.deadline_late_max_us = std::max(schedule.deadline_late_max_us, deadline_late_us);
        schedule.gui_queue_total_us += gui_queue_us;
        schedule.gui_queue_max_us = std::max(schedule.gui_queue_max_us, gui_queue_us);
        schedule.gpu_wait_callbacks += schedule.wait == GpuPaintProgressWait::GpuFence;
        schedule.cpu_wait_callbacks += schedule.wait == GpuPaintProgressWait::CpuWorker;
        schedule.wake_delay_total_us += wake_delay_us;
        schedule.wake_delay_max_us = std::max(schedule.wake_delay_max_us, wake_delay_us);
        if (schedule.scheduled_immediate) ++schedule.immediate_callbacks;
        else ++schedule.timer_callbacks;
        ++m_gpu_paint_finalization_tick_count;
        GpuPaintProgressCallbackTiming timing(schedule,
            m_gpu_paint_finalization_stroke_id, stroke_id,
            m_gpu_paint_finalization_tick_count, callback_started_us, notified_us, gui_queue_us, receipt);
        if (m_gpu_paint_finalization_tick_count <= 4u ||
            m_gpu_paint_finalization_tick_count % 64u == 0u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_progress_wakeup stroke_id=" << stroke_id
                    << " policy=deadline_ready_continuation_v4"
                    << " route=" << (schedule.scheduled_immediate ? "immediate" : "timer")
                    << " requested_delay_ms=" << schedule.scheduled_delay_ms
                    << " actual_wake_delay_us=" << wake_delay_us
                    << " wake_backend=" << wake_backend
                    << " deadline_late_us=" << deadline_late_us
                    << " gui_queue_us=" << gui_queue_us
                    << " wait_kind=" << gpu_paint_progress_wait_name(schedule.wait)
                    << " immediate_chain=" << schedule.immediate_chain;
            });
        }
        if (m_gpu_paint_finalization_tick_count == 1u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_finalization"
                    << " result=coordinator_tick"
                    << " stroke_id=" << stroke_id
                    << " mesh_idx=" << m_gpu_paint_finalization_mesh_idx
                    << " renderer_gate_independent=1"
                    << " progress_policy=deadline_ready_continuation_v4"
                    << " progress_interval_ms=1 gpu_wait_max_ms="
                    << (height_fast_drain ?
                            kGpuPaintHeightFastDrainGpuWaitMaxMs : 8)
                    << " cpu_wait_ms=" << (height_fast_drain ?
                        kGpuPaintHeightFastDrainGpuWaitMaxMs : kGpuPaintCpuWaitIntervalMs)
                    << " ready_step_limit="
                    << gpu_paint_progress_step_limit(height_fast_drain)
                    << " ready_step_budget_us="
                    << gpu_paint_progress_step_budget_us(height_fast_drain)
                    << " immediate_chain_limit="
                    << (height_fast_drain ?
                            kGpuPaintHeightFastDrainImmediateLimit :
                            kGpuPaintProgressImmediateLimit)
                    << " immediate_chain_budget_us="
                    << (height_fast_drain ?
                            kGpuPaintHeightFastDrainImmediateBudgetUs :
                            kGpuPaintProgressImmediateBudgetUs)
                    << " height_fast_drain="
                    << PaintProfiling::bool_flag(height_fast_drain);
            });
        }

        if (m_gpu_paint_finalization_background_wait) {
            // Compute, readback, and terminal publication remain on the
            // existing GL owner thread with this canvas's context current.
            // This timer changes scheduling, not the GL ownership contract.
            const uint64_t context_started = PaintProfiling::timestamp_us();
            const bool context_ready = m_parent.make_current_for_postinit();
            timing.context_us = PaintProfiling::timestamp_us() - context_started;
            if (!context_ready) {
                schedule.immediate_requested = false;
                schedule.wait = GpuPaintProgressWait::Owner;
                m_gpu_paint_finalization_poll_interval_ms = kGpuPaintCpuWaitIntervalMs;
                schedule_gpu_paint_finalization_tick();
                return;
            }
            ++m_gpu_paint_finalization_background_ticks;
            if (m_gpu_paint_finalization_state ==
                GpuPaintFinalizationState::PreparingCommittedDisplay) {
                const uint64_t advance_started_us = PaintProfiling::timestamp_us();
                advance_gpu_paint_committed_display_preparation();
                timing.advance_us = PaintProfiling::timestamp_us() - advance_started_us;
                return;
            }
            const uint64_t preview_started = PaintProfiling::timestamp_us();
            auto* resources = gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx);
            auto view = resources != nullptr ?
                gpu_paint_persistent_hierarchy_working_last_ready_view(
                    resources->persistent_hierarchy_working) :
                GpuPaintPersistentHierarchyGlView {};
            if (m_gpu_paint_stroke_session.page_region_edit) {
                schedule.wait = GpuPaintProgressWait::CpuWorker;
                schedule.immediate_requested = false;
                m_gpu_paint_finalization_poll_interval_ms = 8;
            } else if (resources && m_gpu_paint_stroke_pipeline &&
                gpu_paint_hierarchy_finalization_progress(m_gpu_paint_stroke_session, view,
                    m_gpu_paint_finalization_expected_serial) != GpuPaintHierarchyFinalizationProgress::Ready) {
                ++m_gpu_paint_finalization_background_gpu_ticks;
                const auto& runtime = resources->persistent_hierarchy_working;
                const auto progress_key = [&]() {
                    return gpu_paint_persistent_hierarchy_working_progress_key(runtime);
                };
                const auto before_fences = runtime.progress_fences;
                const auto wait_before = schedule.wait;
                unsigned steps = 0;
                bool made_progress = false;
                do {
                    const auto before = progress_key();
                    const uint64_t before_dispatch = runtime.completion_receipt_serial;
                    view = m_gpu_paint_stroke_pipeline->poll_persistent_hierarchy_working_preview(
                        *resources, m_gpu_paint_stroke_session);
                    // Submit without SwapBuffers or a blocking wait. A newly
                    // dispatched batch gets a delayed recheck, not an immediate
                    // GUI callback that usually arrives before its fence.
                    ::Slic3r::GUI::paint_compute::Flush();
                    ++steps;
                    ++schedule.poll_steps;
                    made_progress = before != progress_key();
                    const auto progress = gpu_paint_hierarchy_finalization_progress(
                        m_gpu_paint_stroke_session, view, m_gpu_paint_finalization_expected_serial);
                    schedule.wait = gpu_paint_persistent_hierarchy_working_wait_kind(runtime);
                    schedule.immediate_requested = gpu_paint_progress_can_continue(schedule.wait, made_progress) &&
                        progress == GpuPaintHierarchyFinalizationProgress::Pending;
                    if (progress != GpuPaintHierarchyFinalizationProgress::Pending)
                        break;
                    if (runtime.completion_receipt_serial != before_dispatch)
                        break;
                    // No progress includes an unsignaled fence or unfinished
                    // CPU checkpoint. Never poll that wait twice in this turn.
                } while (gpu_paint_continue_ready_steps(steps,
                    PaintProfiling::timestamp_us() - callback_started_us,
                    gpu_paint_progress_can_continue(schedule.wait, made_progress),
                    height_fast_drain));
                if (PaintProfiling::timestamp_us() - callback_started_us >=
                    gpu_paint_progress_step_budget_us(height_fast_drain)) {
                    if (schedule.immediate_requested) ++schedule.budget_yields;
                    schedule.immediate_requested = false;
                }
                record_progress_poll(schedule, before_fences, runtime.progress_fences, wait_before,
                    stroke_id, m_gpu_paint_finalization_tick_count, runtime.completion_receipt_serial,
                    steps, made_progress, PaintProfiling::timestamp_us() - callback_started_us, "preview");
                m_gpu_paint_finalization_poll_interval_ms = gpu_paint_next_wait_interval_ms(
                    m_gpu_paint_finalization_poll_interval_ms, wait_before,
                    schedule.wait, made_progress, height_fast_drain,
                    m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path &&
                    gpu_paint_working_operation_page_authority_enabled(
                        m_gpu_paint_stroke_session.working_operation));
                m_gpu_paint_finalization_poll_interval_ms = gpu_paint_geometry_poll_interval(
                    m_gpu_paint_finalization_poll_interval_ms, schedule.geometry_fence_misses,
                    schedule.wait, made_progress, height_fast_drain || runtime.brush_input_frozen);
            } else if (!m_gpu_paint_stroke_session.persistent_hierarchy_finalize_flatten_in_flight) {
                schedule.wait = GpuPaintProgressWait::CpuWorker;
                schedule.immediate_requested = false;
                if (!m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path)
                    m_gpu_paint_finalization_poll_interval_ms = kGpuPaintCpuWaitIntervalMs;
            }
            timing.preview_us = PaintProfiling::timestamp_us() - preview_started;
            // A Page-native mouse-up has immutable accepted input. Keep its
            // last exact pending composite visible while private batches drain;
            // intermediate publications are not new user-visible states. The
            // terminal authority path below still requests the mandatory frame.
            const bool sealed_page_native_drain =
                m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path &&
                gpu_paint_working_operation_page_authority_enabled(
                    m_gpu_paint_stroke_session.working_operation);
            if (view.resident && view.publication_verified &&
                view.publication_serial != m_gpu_paint_finalization_preview_serial) {
                if (sealed_page_native_drain) {
                    m_gpu_paint_finalization_preview_serial = view.publication_serial;
                    ++m_gpu_paint_finalization_preview_refresh_suppressed;
                } else {
                    const uint64_t now = PaintProfiling::timestamp_us();
                    if (now - m_gpu_paint_finalization_preview_requested_us >=
                        uint64_t(kGpuPaintPreviewRefreshIntervalMs) * 1000u) {
                        m_gpu_paint_finalization_preview_serial = view.publication_serial;
                        m_gpu_paint_finalization_preview_requested_us = now;
                        ++m_gpu_paint_finalization_preview_refresh_requests;
                        m_parent.set_as_dirty();
                        m_parent.request_extra_frame();
                    }
                }
            }
            const uint64_t advance_started = PaintProfiling::timestamp_us();
            advance_gpu_paint_finalization(
                m_gpu_paint_finalization_mesh_idx, view);
            timing.advance_us = PaintProfiling::timestamp_us() - advance_started;
            return;
        }

        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        m_parent.schedule_extra_frame(0);
    };
    // One bounded evidence owner per queued CallAfter. The callback never waits
    // for the posting thread: a zero post_end means enqueue completion was not
    // yet observed. Immutable fields precede publication through CallAfter.
    auto* app = &wxGetApp();
    auto fallback = [app, callback](const GpuPaintProgressDelivery& receipt) {
            auto pending = std::make_shared<GpuPaintPendingDelivery>();
            pending->receipt = receipt;
            pending->receipt.post_begin_us = PaintProfiling::timestamp_us();
            pending->receipt.post_end_us = 0u;
            pending->receipt.poster_tid = PaintProfiling::native_thread_id();
            app->CallAfter([callback, pending] {
                auto delivered = pending->receipt;
                delivered.post_end_us = pending->post_end.load(std::memory_order_acquire);
                callback(delivered);
            });
            pending->post_end.store(PaintProfiling::timestamp_us(), std::memory_order_release);
        };
    if (!m_gpu_paint_finalization_background_wait || immediate) {
        GpuPaintProgressDelivery receipt;
        receipt.notified_us = scheduled_us;
        receipt.due_us = scheduled_us;
        receipt.wake_backend = "call_after";
        receipt.delivery_backend = "immediate_call_after";
        fallback(receipt);
        return;
    }

    try {
        if (m_gpu_paint_finalization_wait_timer == nullptr) {
            // Capture the existing app event target on its owner thread. The
            // helper only posts an event; the guarded callback owns all state/GL.
            GpuPaintProgressWakeup::Notification delivery = fallback;
            // Bypass the app-wide pending CallAfter list for height progress.
            // Windows still invokes this callback on the original GUI thread;
            // one pending tick and the existing step/time limits bound work.
            const char* native_progress = std::getenv("CREALITY_GPU_PAINT_NATIVE_PROGRESS");
            const bool native_requested = !native_progress || native_progress[0] != '0' || native_progress[1] != '\0';
            if (native_requested &&
                gpu_paint_working_operation_page_authority_enabled(
                    m_gpu_paint_stroke_session.working_operation))
                delivery = GpuPaintProgressWakeup::MakeOwnerNotification(
                    [app, callback](const GpuPaintProgressDelivery& receipt) {
                        try { callback(receipt); }
                        catch (...) {
                            // Preserve wx's normal main-loop exception handling;
                            // never unwind C++ through a Windows window procedure.
                            const auto error = std::current_exception();
                            app->CallAfter([error] { std::rethrow_exception(error); });
                        }
                    }, fallback, schedule.native_owner_delivery);
            m_gpu_paint_finalization_wait_timer =
                std::make_unique<GpuPaintProgressWakeup>(std::move(delivery));
            if (auto* resources = gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx))
                resources->persistent_hierarchy_working.archive_worker_notification =
                    m_gpu_paint_finalization_wait_timer->CompletionNotifier();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_progress_delivery stroke_id=" << stroke_id
                    << " route=" << (schedule.native_owner_delivery ? "windows_owner_message" : "call_after")
                    << " native_requested=" << (native_requested ? 1 : 0)
                    << " wait_trace=" << PaintProfiling::wait_trace_enabled()
                    << " debugger_attached=" << PaintProfiling::debugger_attached()
                    << " max_pending_ticks=1 gl_owner_unchanged=1 pressure_policy=bounded_callback";
            });
        }
        if (m_gpu_paint_finalization_wait_timer->StartOnce(
                m_gpu_paint_finalization_poll_interval_ms))
            return;
    } catch (...) {
        // Deadline helper admission failed. Keep the established render-driven
        // coordinator available for this stroke.
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_progress_wakeup stroke_id=" << stroke_id
            << " policy=deadline_ready_continuation_v4 result=wake_admission_failed"
            << " fallback=render_coordinator";
    });
    m_gpu_paint_finalization_tick_queued = false;
    m_gpu_paint_finalization_background_wait = false;
    m_gpu_paint_finalization_wait_timer.reset();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    m_parent.schedule_extra_frame(kGpuPaintCpuWaitIntervalMs);
}

void GLGizmoPainterBase::request_gpu_paint_finalization_progress()
{
    if (!gpu_paint_finalization_can_tick(m_gpu_paint_finalization_state))
        return;

    if (!m_gpu_paint_finalization_background_wait) {
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        m_parent.schedule_extra_frame(0);
    }
    schedule_gpu_paint_finalization_tick();
}

bool GLGizmoPainterBase::defer_deactivation(std::function<void()> continuation, std::function<void()> on_cancel)
{
    auto action = GpuPaintDeferredPainterAction::exit_painter(std::move(continuation), std::move(on_cancel));
    // Keep a copy until admission is known. An already-Off or idle painter
    // returning false must not report destruction of unaccepted work as failure.
    const bool accepted = defer_deactivation(action);
    if (!accepted) action.discard_unaccepted();
    return accepted;
}

bool GLGizmoPainterBase::defer_internal_reset(std::function<void()> continuation)
{
    return defer_deactivation(GpuPaintDeferredPainterAction::internal_reset(std::move(continuation)));
}

bool GLGizmoPainterBase::complete_gpu_paint_deferred_action(
    const GpuPaintDeferredPainterAction& continuation)
{
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const uint64_t generation = m_gpu_paint_callback_generation;
    const auto conversion = m_gpu_paint_conversion;
    GpuPaintDeferredPainterActionCallbacks callbacks;
    callbacks.scope_valid = [this, lifetime, generation] {
        return !lifetime.expired() && generation == m_gpu_paint_callback_generation && m_state == On;
    };
    callbacks.before_exit = [this] { begin_gpu_paint_scene_handoff(); };
    const bool saving = continuation.purpose() == GpuPaintDeferredActionPurpose::SaveProject;
    callbacks.after_internal_reset = [this, lifetime, conversion, saving] {
        // Reset can release paint resources and invalidate callback generations.
        // Only close the dialog belonging to this completed internal operation.
        // A filament remap reuses this dialog for its new entry phase.
        if (!lifetime.expired() && conversion == m_gpu_paint_conversion &&
            !m_gpu_paint_entry_conversion_active && !gpu_paint_scene_handoff_pending()) {
            finish_gpu_paint_conversion(true);
            PaintProfiling::log_info([saving](auto& log) {
                log << "phase=gpu_paint_deferred_action result="
                    << (saving ? "save_prepared" : "internal_reset_completed")
                    << " scene_wait_required=0 leaving_snapshot=0";
            });
        }
    };
    return gpu_paint_complete_deferred_painter_action(continuation, callbacks);
}

bool GLGizmoPainterBase::defer_deactivation(GpuPaintDeferredPainterAction continuation)
{
    if (!continuation || m_state != On ||
        (m_gpu_paint_history_reconcile_retry_pending &&
         !m_gpu_paint_page_legacy_materialization_required))
        return false;

    const bool requests_scene_handoff = continuation.requests_scene_handoff();
    // Both a normal close and an internal reset must finish the accepted input
    // for this exact object. Only a close may hand its display to the Scene.
    // Selection/history changes must not keep a transaction for the old model.
    auto* plater = wxGetApp().plater();
    const int object_idx = m_parent.get_selection().get_object_idx();
    if (plater == nullptr || object_idx < 0 ||
        size_t(object_idx) >= plater->model().objects.size() ||
        plater->model().objects[size_t(object_idx)]->id() != m_old_mo_id)
        return false;

    if (m_gpu_paint_queue.published_undo_pending && m_gpu_paint_queue.pending.empty()) {
        m_gpu_paint_queue_deactivation = std::move(continuation);
        return true;
    }
    if (!m_gpu_paint_queue.pending.empty()) {
        begin_gpu_paint_conversion(false);
        finish_queued_paint_input();
        m_gpu_paint_queue_deactivation = std::move(continuation);
        schedule_gpu_paint_queue(); request_gpu_paint_finalization_progress();
        m_parent.set_as_dirty(); m_parent.request_extra_frame(); return true;
    }
    // A toolbar/ImGui control may have consumed the physical mouse-up. A
    // normal close must also seal that accepted GPU stroke before teardown;
    // otherwise no Draining state exists yet and close would cancel its data.
    // Forced scene/history resets never call this optional deactivation hook.
    if (!gpu_paint_finalization_active() && m_button_down != Button::None &&
        m_gpu_paint_stroke_session.active &&
        m_gpu_paint_stroke_session.persistent_hierarchy_working_requested &&
        m_gpu_paint_stroke_session.persistent_hierarchy_update_serial != 0u &&
        !m_gpu_paint_stroke_session.persistent_hierarchy_working_failed &&
        !m_gpu_paint_stroke_session.persistent_hierarchy_capacity_blocked) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_deferred_deactivation result=seal_open_stroke"
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " transaction_cancelled=0";
        });
        gizmo_event(m_button_down == Button::Right ? SLAGizmoEventType::RightUp : SLAGizmoEventType::LeftUp,
                    m_last_mouse_click, false, false, false);
    }
    // The Slice preflight can stage the display before the manager closes us.
    // Its second close must not reuse the remaining legacy producer flags:
    // the project now owns publication and needs this painter to turn Off.
    if (requests_scene_handoff && gpu_paint_scene_handoff_pending() &&
        !gpu_paint_finalization_active()) {
        PaintProfiling::log_info([](auto& log) {
            log << "phase=gpu_paint_deferred_deactivation result=scene_handoff_ready_to_close"
                << " project_publication_retained=1 local_close_skipped=1";
        });
        return false;
    }
    // A restored Page may still be newer than Model even without a new brush
    // event. Re-establish its close obligation from the current exact lease.
    if (gpu_paint_page_compatibility_close_required())
        m_gpu_paint_page_legacy_materialization_required = true;
    if (m_gpu_paint_page_legacy_materialization_required || gpu_paint_compatibility_close_required()) {
        // A Page-native close can stage the complete scene display before the
        // painter starts its legacy conversion barrier. Compatibility-only
        // obligations, and non-Page annotation targets, keep the old path.
        if (requests_scene_handoff && m_gpu_paint_page_legacy_materialization_required &&
            gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation) {
            begin_gpu_paint_scene_handoff(true);
            if (!m_gpu_paint_page_legacy_materialization_required)
                return false;
        }
        begin_gpu_paint_conversion(false);
        m_gpu_paint_queue_deactivation = std::move(continuation);
        // Seal/drain accepted input first; the completion path resumes this
        // explicit consumer boundary when the authority queue becomes idle.
        advance_gpu_paint_page_close();
        request_gpu_paint_finalization_progress();
        return true;
    }
    if (!gpu_paint_finalization_active() || m_button_down != Button::None) {
        // Only the normal-close hook may open a display handoff for a fast
        // close. History/selection resets bypass it and must not open a dialog.
        if (requests_scene_handoff && !gpu_paint_finalization_active() && !m_gpu_paint_entry_abort_pending &&
            m_gpu_paint_resources && m_gpu_paint_resources->mesh_count() != 0u &&
            m_gpu_paint_acceleration.available()) {
            m_gpu_paint_scene_handoff_requested = true;
            const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
            const auto generation = m_gpu_paint_callback_generation;
            wxGetApp().CallAfter([this, lifetime, generation] {
                // A caller that elected to stay in the painter must not leave
                // an intent behind for a later forced history reset.
                if (!lifetime.expired() && generation == m_gpu_paint_callback_generation && m_state == On)
                    m_gpu_paint_scene_handoff_requested = false;
            });
        }
        return false;
    }

    begin_gpu_paint_conversion(false);
    const bool replaced = bool(m_gpu_paint_deferred_deactivation);
    m_gpu_paint_deferred_deactivation = std::move(continuation);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_deferred_deactivation result=waiting_for_commit"
            << " stroke_id=" << m_gpu_paint_finalization_stroke_id
            << " replaced_request=" << (replaced ? 1 : 0)
            << " purpose=" << (requests_scene_handoff ? "exit_painter" :
                m_gpu_paint_deferred_deactivation.purpose() == GpuPaintDeferredActionPurpose::SaveProject ?
                "save_project" : "internal_reset")
            << " transaction_cancelled=0 ui_yielding=1";
    });
    request_gpu_paint_finalization_progress();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    return true;
}

void GLGizmoPainterBase::reset_gpu_paint_finalization()
{
    cancel_gpu_paint_brush_history();
    if (auto* resources = gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx))
        if (auto* display = resources->render_mesh_resources) {
            display->compact_commit_preparation = false;
            display->finalization_compact_wait = false;
        }
    PaintProfiling::end_gui_wait_trace(m_gpu_paint_finalization_stroke_id);
    auto cancelled_deactivation = std::move(m_gpu_paint_deferred_deactivation);
    cancelled_deactivation.cancel();
    m_gpu_paint_queue.published_undo_pending = false;
    m_gpu_paint_finalization_wait_timer.reset();
    m_gpu_paint_finalization_background_wait = false;
    m_gpu_paint_finalization_poll_interval_ms = 1;
    m_gpu_paint_finalization_schedule = {};
    m_gpu_paint_finalization_preview_requested_us = 0u;
    m_gpu_paint_finalization_preview_serial = 0u;
    m_gpu_paint_finalization_preview_refresh_requests = 0u;
    m_gpu_paint_finalization_preview_refresh_suppressed = 0u;
    m_gpu_paint_finalization_background_ticks = 0u;
    m_gpu_paint_finalization_background_gpu_ticks = 0u;
    m_gpu_paint_finalization_state = GpuPaintFinalizationState::Idle;
    m_gpu_paint_finalization_complete_frame_ack = false;
    m_gpu_paint_finalization_stroke_id = 0u;
    m_gpu_paint_finalization_expected_serial = 0u;
    m_gpu_paint_finalization_display_revision = {};
    m_gpu_paint_finalization_display_identity = {};
    m_gpu_paint_finalization_started_us = 0u;
    m_gpu_paint_finalization_drive_frames = 0u;
    m_gpu_paint_finalization_tick_queued = false;
    m_gpu_paint_finalization_tick_count = 0u;
    m_gpu_paint_finalization_prewarm_wait_logged = false;
    m_gpu_paint_finalization_page_candidate_queued = false;
    m_gpu_paint_finalization_page_authority_published = false;
    m_gpu_paint_finalization_page_no_change = false;
    m_gpu_paint_finalization_page_authority_us = 0u;
    m_gpu_paint_finalization_mesh_idx = -1;
    m_gpu_paint_finalization_camera_position = Vec3d::Zero();
    m_gpu_paint_finalization_action_name.clear();
    m_gpu_paint_finalization_commit_result = false;
    m_gpu_paint_finalization_authority_commit_us = 0u;
}

void GLGizmoPainterBase::finish_gpu_paint_visibility_feedback(bool changed)
{
    const auto& session = m_gpu_paint_stroke_session;
    if (session.skipped_circle_position)
        notify_gpu_paint_visibility_issue("visibility_occluded", session.mesh_idx,
                                         *session.skipped_circle_position, changed);
    else if (m_gpu_paint_visibility_notice)
        dismiss_gpu_paint_visibility_issue();
}

bool GLGizmoPainterBase::begin_gpu_paint_finalization(bool shift_down,
                                                       Button stroke_button)
{
    if (gpu_paint_finalization_active() ||
        !m_gpu_paint_stroke_session.active ||
        !m_gpu_paint_stroke_session.persistent_hierarchy_working_requested ||
        !m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path ||
        m_gpu_paint_stroke_session.mesh_idx < 0 ||
        m_gpu_paint_stroke_session.persistent_hierarchy_update_serial == 0u ||
        !gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()))
        return false;

    if (m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::HeightRange) {
        m_gpu_paint_stroke_session.persistent_hierarchy_height_input_frozen = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_frame_policy stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " enabled=" << page_height_frame_cache_enabled()
                << " single_volume=" << (m_triangle_selectors.size() == 1u)
                << " scene_volume_count=" << m_parent.get_volumes_count()
                << " page_native=" << m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path
                << " budget_bytes=" << (128ull << 20) << " auto_refresh_interval_ms=100";
        });
        if (auto* mesh = gpu_paint_stroke_mesh(m_gpu_paint_stroke_session.mesh_idx)) {
            (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(
                mesh->persistent_hierarchy_working,
                m_gpu_paint_stroke_session.persistent_hierarchy_latest_working_wire);
            gpu_paint_log_memory_snapshot(mesh->render_mesh_resources, mesh,
                "height_input_frozen", m_gpu_paint_stroke_session.stroke_id,
                &m_gpu_paint_stroke_session);
        }
    }

    if (m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::Brush) {
        // Physical Up has synchronously appended its deferred endpoint; queued
        // strokes arrive here only after every accepted sample was appended.
        // The existing finalization input gate prevents later pointer samples
        // from appending to this accepted wire.
        m_gpu_paint_stroke_session.persistent_hierarchy_brush_input_frozen = true;
        if (auto* mesh = gpu_paint_stroke_mesh(m_gpu_paint_stroke_session.mesh_idx)) {
            const bool sealed = m_gpu_paint_stroke_session.freeze_brush_input(
                mesh->persistent_hierarchy_working);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_brush_input_seal stroke_id="
                    << m_gpu_paint_stroke_session.stroke_id
                    << " result=" << (sealed ? "registered" : "pending_registration")
                    << " update_serial=" << m_gpu_paint_stroke_session.persistent_hierarchy_update_serial
                    << " retained_segments="
                    << m_gpu_paint_stroke_session.persistent_hierarchy_working_wire().segments.size();
            });
        }
    }

    // The accepted wire owns the operation, not the modifier state at Up.
    // In particular, releasing Shift before the mouse must not rename an erase
    // transaction or allow its endpoint to turn back into material painting.
    if (!m_gpu_paint_stroke_session.cpu_replay_samples.empty())
        shift_down = m_gpu_paint_stroke_session.cpu_replay_samples.front().state_value ==
            static_cast<uint32_t>(EnforcerBlockerType::NONE);
    wxString action_name = handle_snapshot_action_name(shift_down, stroke_button);
    if (m_gpu_paint_queue.executing && !m_gpu_paint_queue.pending.empty()) {
        const auto& intent = *m_gpu_paint_queue.pending.front();
        if (intent.operation == GpuPaintOperationKind::Fill) action_name = _L("Fill");
        else if (intent.operation == GpuPaintOperationKind::GapFill) action_name = _L("Gap fill");
        else if (intent.operation == GpuPaintOperationKind::ClearAll) action_name = _L("Reset selection");
    }
    m_gpu_paint_finalization_state = GpuPaintFinalizationState::Draining;
    m_gpu_paint_finalization_stroke_id = m_gpu_paint_stroke_session.stroke_id;
    m_gpu_paint_finalization_expected_serial =
        m_gpu_paint_stroke_session.persistent_hierarchy_update_serial;
    m_gpu_paint_finalization_started_us = PaintProfiling::timestamp_us();
    m_gpu_paint_finalization_drive_frames = 0u;
    m_gpu_paint_finalization_wait_timer.reset();
    m_gpu_paint_finalization_background_wait = true;
    m_gpu_paint_finalization_poll_interval_ms = 1;
    m_gpu_paint_finalization_schedule = {};
    m_gpu_paint_finalization_preview_requested_us = 0u;
    m_gpu_paint_finalization_preview_serial = 0u;
    m_gpu_paint_finalization_preview_refresh_requests = 0u;
    m_gpu_paint_finalization_preview_refresh_suppressed = 0u;
    m_gpu_paint_finalization_background_ticks = 0u;
    m_gpu_paint_finalization_background_gpu_ticks = 0u;
    m_gpu_paint_finalization_tick_queued = false;
    m_gpu_paint_finalization_tick_count = 0u;
    m_gpu_paint_finalization_prewarm_wait_logged = false;
    m_gpu_paint_finalization_page_candidate_queued = false;
    m_gpu_paint_finalization_page_authority_published = false;
    m_gpu_paint_finalization_page_no_change = false;
    m_gpu_paint_finalization_page_authority_us = 0u;
    m_gpu_paint_finalization_mesh_idx = m_gpu_paint_stroke_session.mesh_idx;
    m_gpu_paint_finalization_camera_position =
        wxGetApp().plater()->get_camera().get_position();
    m_gpu_paint_finalization_action_name =
        std::string(action_name.ToUTF8().data());

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_finalization"
            << " result=started"
            << " stroke_id=" << m_gpu_paint_finalization_stroke_id
            << " mesh_idx=" << m_gpu_paint_finalization_mesh_idx
            << " expected_serial="
            << m_gpu_paint_finalization_expected_serial
            << " latest_ready_serial="
            << m_gpu_paint_stroke_session
                   .persistent_hierarchy_latest_ready_serial
            << " latest_wire_pending="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_stroke_session
                       .persistent_hierarchy_latest_wire_pending)
            << " ui_yielding=1 preview_retained=1"
            << " renderer_gate_independent=1"
            << " coordinator_tick_enabled=1";
    });
    adopt_gpu_paint_queue_stroke(stroke_button);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    auto& failure_probe = PageHoverTest::queue_failure_for_test();
    if (failure_probe.point == PageHoverTest::QueueFailurePoint::BeforeCommit) {
        failure_probe.point = PageHoverTest::QueueFailurePoint::None;
        fail_gpu_paint_queue("test_before_commit", failure_probe.detail.data());
        fail_gpu_paint_queue("test_duplicate_failure"); // First failure owns one recovery and one reason.
    }
#endif
    request_gpu_paint_finalization_progress();
    return true;
}

void GLGizmoPainterBase::advance_gpu_paint_committed_display_preparation()
{
    if (m_gpu_paint_finalization_state !=
        GpuPaintFinalizationState::PreparingCommittedDisplay)
        return;

    const int mesh_idx = m_gpu_paint_finalization_mesh_idx;
    auto* resources = gpu_paint_stroke_mesh(mesh_idx);
    auto* display = resources ? resources->render_mesh_resources : nullptr;
    GpuPaintCanonicalPageBaseline current;
    const bool exact_target = m_gpu_paint_finalization_commit_result &&
        m_gpu_paint_finalization_page_authority_published &&
        !m_gpu_paint_stroke_session.active &&
        exact_installed_page_authority(display, resources,
            m_gpu_paint_finalization_display_revision.commit_revision, &current) &&
        current.revision.stroke_id == m_gpu_paint_finalization_stroke_id &&
        current.receipt && gpu_paint_committed_display_target_matches(
            m_gpu_paint_finalization_display_revision,
            m_gpu_paint_finalization_display_identity,
            m_gpu_paint_finalization_expected_serial, current.revision,
            current.semantic_identity, current.receipt->working_update_serial());
    if (!exact_target) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_display_prepare result=failed_closed"
                << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                << " mesh_idx=" << mesh_idx
                << " reason=committed_target_changed complete_frame_ack=0"
                << " model_mutated=0 successor_input_retained=1";
        });
        if (m_paint_stroke_active)
            finish_stroke_profile("committed_display_target_changed", 0u);
        reset_gpu_paint_finalization();
        if (!m_gpu_paint_queue.pending.empty())
            fail_gpu_paint_queue("committed_display_target_changed");
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }

    // The committed queue item no longer paints over its own Page. Only later
    // accepted input is packed, including input arriving during preparation.
    update_gpu_paint_queue_preview(mesh_idx);
    GpuPaintSceneCompactStatus preparation = GpuPaintSceneCompactStatus::Unsupported;
    const auto upload_before = std::make_tuple(display->root_display_uploaded_bytes,
        display->compact_mixed_uploaded_bytes, display->compact_mixed_roots_uploaded_bytes);
    const bool started = !display->compact_commit_preparation;
    if (m_gpu_paint_renderer && mesh_idx >= 0 &&
        size_t(mesh_idx) < m_triangle_selectors.size() &&
        m_triangle_selectors[size_t(mesh_idx)]) {
        const auto& selector = m_triangle_selectors[size_t(mesh_idx)];
        const bool wireframe = selector->get_wireframe_needed() &&
            wxGetApp().plater()->is_wireframe_enabled() &&
            wxGetApp().plater()->is_show_wireframe();
        if (!wireframe)
            preparation = m_gpu_paint_renderer->prepare_committed_scene_compact_display(
                *display, selector->gpu_paint_palette(), true);
    }
    if (started || preparation != GpuPaintSceneCompactStatus::Pending)
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_display_prepare"
                << " result=" << (preparation == GpuPaintSceneCompactStatus::Pending ? "pending" :
                    preparation == GpuPaintSceneCompactStatus::Ready ? "ready" : "fallback")
                << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                << " mesh_idx=" << mesh_idx
                << " elapsed_us=" << PaintProfiling::timestamp_us() - m_gpu_paint_finalization_started_us
                << " policy=after_working_cleanup_v1"
                << " frozen_predecessor_display=0 render_barrier_passed=0"
                << " full_page_sweep_deferred=" << (preparation != GpuPaintSceneCompactStatus::Unsupported)
                << " upload_tick_bytes=8388608 upload_budget_us=8000";
        });
    if (preparation == GpuPaintSceneCompactStatus::Pending) {
        display->finalization_compact_wait = true;
        m_gpu_paint_finalization_background_wait = true;
        m_gpu_paint_finalization_schedule.wait = GpuPaintProgressWait::CpuWorker;
        m_gpu_paint_finalization_schedule.immediate_requested = false;
        const auto projection = display->root_display_projection;
        const bool cpu_pending = projection && !projection->ready.load(std::memory_order_acquire) &&
            !projection->failed.load(std::memory_order_acquire) &&
            !projection->cancelled.load(std::memory_order_acquire);
        const bool uploaded = upload_before != std::make_tuple(display->root_display_uploaded_bytes,
            display->compact_mixed_uploaded_bytes, display->compact_mixed_roots_uploaded_bytes);
        m_gpu_paint_finalization_poll_interval_ms = cpu_pending ?
            gpu_paint_next_immutable_cpu_wait_interval_ms(
                started ? 8 : m_gpu_paint_finalization_poll_interval_ms, uploaded) : 16;
        request_gpu_paint_finalization_progress();
        return;
    }
    display->finalization_compact_wait = false;
    if (preparation == GpuPaintSceneCompactStatus::Unsupported)
        display->compact_commit_preparation = false;
    m_gpu_paint_finalization_background_wait = false;
    m_gpu_paint_finalization_wait_timer.reset();
    m_gpu_paint_finalization_state = GpuPaintFinalizationState::ModelUpdateQueued;
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    m_parent.schedule_extra_frame(0);
}

void GLGizmoPainterBase::advance_gpu_paint_finalization(
    int mesh_idx, const GpuPaintPersistentHierarchyGlView& working_view, bool complete_frame)
{
    if (m_gpu_paint_queue.failed && !gpu_paint_finalization_needs_durable_history(
            m_gpu_paint_finalization_state, m_gpu_paint_finalization_page_authority_published,
            m_gpu_paint_finalization_commit_result)) {
        schedule_gpu_paint_queue_recovery();
        return; // Failed speculative work must not race recovery into publication.
    }

    if (mesh_idx != m_gpu_paint_finalization_mesh_idx)
        return;

    // Timer admission failure retains the established render-driven fallback.
    // A draw cannot acknowledge this preparation state, even when complete.
    if (m_gpu_paint_finalization_state ==
        GpuPaintFinalizationState::PreparingCommittedDisplay) {
        if (!complete_frame && !m_gpu_paint_finalization_background_wait)
            advance_gpu_paint_committed_display_preparation();
        return;
    }

    if (gpu_paint_finalization_accepts_complete_frame(m_gpu_paint_finalization_state)) {
        if (!complete_frame) return;
        if (auto* resources = gpu_paint_stroke_mesh(mesh_idx))
            if (auto* display = resources->render_mesh_resources)
                display->compact_commit_preparation = false;
        // A completed current-value draw explicitly acknowledges this barrier.
        // CallAfter then runs after the paint event; Pending/failed draws and
        // coordinator callbacks cannot publish Model/undo ahead of display.
        m_gpu_paint_finalization_state =
            GpuPaintFinalizationState::ModelUpdateDispatchQueued;
        m_gpu_paint_finalization_complete_frame_ack = true;
        ++m_gpu_paint_finalization_drive_frames;
        const uint64_t stroke_id = m_gpu_paint_finalization_stroke_id;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_commit_state_machine"
                << " result=render_barrier_passed"
                << " stroke_id=" << stroke_id
                << " mesh_idx=" << mesh_idx
                << " next_state=model_update_dispatch_queued"
                << " committed_view_frame=1 complete_frame_ack=1 ui_yielding=1";
        });
        const std::weak_ptr<uint8_t> lifetime =
            m_gpu_paint_finalization_lifetime;
        wxGetApp().CallAfter([this, stroke_id, lifetime]() {
            if (!lifetime.expired())
                complete_gpu_paint_finalization(stroke_id);
        });
        return;
    }

    if (complete_frame || m_gpu_paint_finalization_state !=
        GpuPaintFinalizationState::Draining)
        return;

    if (!m_gpu_paint_finalization_background_wait)
        ++m_gpu_paint_finalization_drive_frames;
    const bool session_matches =
        m_gpu_paint_stroke_session.active &&
        m_gpu_paint_stroke_session.stroke_id ==
            m_gpu_paint_finalization_stroke_id &&
        m_gpu_paint_stroke_session.mesh_idx ==
            m_gpu_paint_finalization_mesh_idx &&
        m_gpu_paint_stroke_session.persistent_hierarchy_update_serial ==
            m_gpu_paint_finalization_expected_serial;
    if (!session_matches) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_finalization"
                << " result=aborted"
                << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                << " mesh_idx=" << m_gpu_paint_finalization_mesh_idx
                << " reason=session_changed"
                << " ui_yielding=1";
        });
        if (m_paint_stroke_active)
            finish_stroke_profile("finalization_session_changed", 0u);
        if (!m_gpu_paint_queue.pending.empty()) fail_gpu_paint_queue("finalization_session_changed");
        reset_gpu_paint_finalization();
        return;
    }

    if (m_gpu_paint_stroke_session.page_region_edit) {
        auto& session = m_gpu_paint_stroke_session;
        const auto* result = session.page_region_edit->result();
        if (result && !session.page_region_edit_logged) {
            session.page_region_edit_logged = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_region_edit result="
                    << (result->status == GpuPaintTerminalPageCandidateStatus::Rejected ? "failed" : "ready")
                    << " stroke_id=" << session.stroke_id << " members=" << result->stats.members
                    << " intervals=" << result->stats.intervals << " visited_nodes=" << result->stats.visited_nodes
                    << " new_pages=" << result->stats.new_pages << " reused_pages=" << result->stats.reused_pages
                    << " changed_roots=" << result->stats.changed_roots
                    << " worker_us=" << result->elapsed_us << " peak_bytes=" << result->peak_bytes
                    << " limit_bytes=" << result->limit_bytes << " failure_stage=" << result->failure_stage
                    << " memory_domain=" << surface_paint_host_memory_rejection_name(result->memory_rejection.kind)
                    << " memory_snapshot_valid=" << result->memory_rejection.snapshot_valid
                    << " memory_used_bytes=" << result->memory_rejection.used_bytes
                    << " memory_limit_bytes=" << result->memory_rejection.limit_bytes
                    << " memory_requested_bytes=" << result->memory_rejection.requested_bytes
                    << " reason=\"" << result->error << "\"";
            });
        }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (PageHoverTest::hold_page_region_edit_delivery_for_test()) {
            m_gpu_paint_finalization_background_wait = true;
            m_gpu_paint_finalization_poll_interval_ms = 8;
            request_gpu_paint_finalization_progress();
            return;
        }
#endif
    }
    const GpuPaintHierarchyFinalizationProgress progress =
        gpu_paint_hierarchy_finalization_progress(
            m_gpu_paint_stroke_session, working_view,
            m_gpu_paint_finalization_expected_serial);
    const bool exact_ready =
        progress == GpuPaintHierarchyFinalizationProgress::Ready;
    const bool terminal_failure =
        progress == GpuPaintHierarchyFinalizationProgress::TerminalFailure;

    GpuPaintStrokeMeshResources* stroke_resources =
        gpu_paint_stroke_mesh(mesh_idx);
    const bool retain_published_base = terminal_failure;
    if (retain_published_base) {
        // A failed stroke has never crossed Page publication. The
        // previous canonical revision therefore remains the only authority and
        // the correct transaction outcome is rollback, not TriangleSelector
        // replay. Perform the same private working cancellation used by
        // RightUp, but do not create an undo snapshot or call
        // update_model_object(): model_mutated=0 is the proof that no authority
        // transfer is required. The committed renderer image remains resident
        // and becomes visible again on the next frame.
        const uint64_t aborted_stroke_id =
            m_gpu_paint_finalization_stroke_id;
        const uint64_t aborted_base_revision =
            m_gpu_paint_stroke_session.base_commit_revision;
        const GpuPaintHierarchyFailureReason failure_reason =
            m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_finalization"
                << " result=aborted_uncommitted_stroke"
                << " stroke_id=" << aborted_stroke_id
                << " mesh_idx=" << mesh_idx
                << " reason=failed_stroke_on_published_base"
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(failure_reason)
                << " base_commit_revision=" << aborted_base_revision
                << " authority_retained=1 model_mutated=0"
                << " undo_snapshot_created=0 cpu_replay_forbidden=1";
        });
        if (m_paint_stroke_active)
            m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
        if (!m_gpu_paint_queue.pending.empty()) fail_gpu_paint_queue("exact_commit_failed");
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
        if (m_paint_stroke_active)
            finish_stroke_profile("left_up_authority_retained", 0u);
        reset_gpu_paint_finalization();
        if (!m_gpu_paint_queue.pending.empty()) fail_gpu_paint_queue("exact_commit_failed");
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }

    if (!exact_ready && !terminal_failure) {
        if (!m_gpu_paint_finalization_background_wait)
            m_gpu_paint_finalization_poll_interval_ms = 1;
        m_gpu_paint_finalization_background_wait = true;
        request_gpu_paint_finalization_progress();
        return;
    }

    if (exact_ready && stroke_resources != nullptr &&
        m_gpu_paint_stroke_pipeline != nullptr &&
        !m_gpu_paint_stroke_session.persistent_hierarchy_terminal_page_authority_ready) {
        const auto& runtime = stroke_resources->persistent_hierarchy_working;
        const auto before = gpu_paint_persistent_hierarchy_working_progress_key(runtime);
        const auto before_fences = runtime.progress_fences;
        auto& schedule = m_gpu_paint_finalization_schedule;
        const auto wait_before = schedule.wait;
        const uint64_t pages_started_us = PaintProfiling::timestamp_us();
        if (m_gpu_paint_stroke_session.page_region_edit) {
            m_gpu_paint_stroke_session.persistent_hierarchy_terminal_archive_ready = true;
        } else {
            (void)m_gpu_paint_stroke_pipeline->finalize_persistent_hierarchy_working_pages(
                *stroke_resources, m_gpu_paint_stroke_session);
        }

        // Derive and publish the stroke from the sealed terminal Page archive.
        // History retains immutable Page values; CPU compatibility is projected
        // only at a consumer boundary. Queue order still fences publication.
        if (gpu_paint_working_operation_page_authority_enabled(
                m_gpu_paint_stroke_session.working_operation) &&
            m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path &&
            m_gpu_paint_stroke_session.persistent_hierarchy_terminal_archive_ready &&
            stroke_resources->render_mesh_resources != nullptr &&
            stroke_resources->render_mesh_resources->
                paged_store_residency != nullptr &&
            stroke_resources->source_facet_count <=
                std::numeric_limits<uint32_t>::max() &&
            m_gpu_paint_stroke_session.base_commit_revision !=
                std::numeric_limits<uint64_t>::max()) {
            SurfacePaintRevision target_revision;
            target_revision.mesh_revision =
                m_gpu_paint_stroke_session.mesh_revision;
            target_revision.domain_revision =
                m_gpu_paint_stroke_session.domain_revision;
            target_revision.commit_revision =
                m_gpu_paint_stroke_session.base_commit_revision + 1u;
            target_revision.stroke_id =
                m_gpu_paint_stroke_session.stroke_id;
            auto canonical_owner = stroke_resources->render_mesh_resources->
                paged_store_residency->canonical_store_owner();
            const GpuPaintCanonicalPageBaseline canonical_baseline =
                canonical_owner != nullptr ? canonical_owner->current_page_baseline() :
                                             GpuPaintCanonicalPageBaseline {};
            GpuPaintCanonicalPageReceiptShadowReport candidate_report;
            bool candidate_queued = false;
            auto candidate_status = GpuPaintCanonicalPageReceiptShadowStatus::Unavailable;
            if (m_gpu_paint_stroke_session.page_region_edit) {
                const auto* result = m_gpu_paint_stroke_session.page_region_edit->result();
                if (result) {
                    candidate_report.working_update_serial = 1u;
                    candidate_report.target_commit_revision = target_revision.commit_revision;
                    candidate_report.prepublication_candidate = true;
                    candidate_report.target_page_receipt = result->receipt;
                    candidate_report.target_page_identity = result->receipt ? result->receipt->page_semantic_identity() :
                        m_gpu_paint_stroke_session.authority_page_baseline.semantic_identity;
                    candidate_status = result->status == GpuPaintTerminalPageCandidateStatus::Prepared ?
                        GpuPaintCanonicalPageReceiptShadowStatus::Match :
                        result->status == GpuPaintTerminalPageCandidateStatus::NoChange ?
                        GpuPaintCanonicalPageReceiptShadowStatus::NoChange :
                        GpuPaintCanonicalPageReceiptShadowStatus::Rejected;
                    candidate_report.status = candidate_status;
                }
            } else {
                candidate_queued = canonical_baseline.valid() &&
                    gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(
                        stroke_resources->persistent_hierarchy_working, target_revision,
                        static_cast<uint32_t>(stroke_resources->source_facet_count),
                        canonical_baseline.default_state, m_gpu_paint_finalization_expected_serial,
                        gpu_paint_canonical_page_authority_operation(m_gpu_paint_stroke_session.working_operation),
                        canonical_owner);
                candidate_status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(
                    stroke_resources->persistent_hierarchy_working, candidate_report);
            }
            m_gpu_paint_finalization_page_candidate_queued =
                m_gpu_paint_finalization_page_candidate_queued || candidate_queued;

            const GpuPaintCanonicalPageBaseline candidate_baseline =
                GpuPaintCanonicalPageBaseline::from_receipt(
                    candidate_report.target_page_receipt, target_revision);
            const GpuPaintCanonicalPageBaseline& frozen_predecessor =
                m_gpu_paint_stroke_session.authority_page_baseline;
            const bool candidate_no_change = candidate_status ==
                    GpuPaintCanonicalPageReceiptShadowStatus::NoChange &&
                candidate_report.prepublication_candidate &&
                candidate_report.working_update_serial ==
                    m_gpu_paint_finalization_expected_serial &&
                candidate_report.target_commit_revision ==
                    target_revision.commit_revision &&
                candidate_report.target_page_receipt == nullptr &&
                candidate_report.target_page_identity.valid() &&
                page_baseline_exact_match(
                    canonical_baseline, frozen_predecessor) &&
                candidate_report.target_page_identity ==
                    frozen_predecessor.semantic_identity;
            const bool candidate_is_authority =
                (candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::Match ||
                 candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired) &&
                candidate_report.prepublication_candidate &&
                candidate_report.working_update_serial == m_gpu_paint_finalization_expected_serial &&
                candidate_report.target_commit_revision == target_revision.commit_revision &&
                candidate_report.target_page_receipt != nullptr &&
                candidate_report.target_page_receipt->
                    predecessor_page_semantic_identity() ==
                        frozen_predecessor.semantic_identity &&
                candidate_report.target_page_identity.valid() &&
                canonical_owner != nullptr &&
                page_baseline_exact_match(
                    canonical_baseline, frozen_predecessor) &&
                candidate_baseline.valid() &&
                candidate_baseline.page_authority &&
                candidate_baseline.semantic_identity ==
                    candidate_report.target_page_identity;
            auto* multipart = m_gpu_paint_queue.executing && !m_gpu_paint_queue.pending.empty() ?
                m_gpu_paint_queue.pending.front()->multipart.get() : nullptr;
            if (candidate_no_change && multipart) {
                finish_gpu_height_part({});
                return;
            }
            if (candidate_no_change &&
                !m_gpu_paint_finalization_page_no_change) {
                GpuPaintMeshResources* page_render_resources =
                    stroke_resources->render_mesh_resources;
                if (page_render_resources == nullptr ||
                    page_render_resources->page_authority_residency_pending !=
                        nullptr) {
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_terminal_page_failed = true;
                } else {
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_terminal_page_no_change = true;
                    m_gpu_paint_finalization_page_no_change = true;
                    const uint64_t released_host_bytes =
                        gpu_paint_release_frozen_height_host_inputs(
                            m_gpu_paint_stroke_session);
                    m_gpu_paint_finalization_page_authority_us =
                        PaintProfiling::timestamp_us() -
                        m_gpu_paint_finalization_started_us;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_finalization"
                            << " result=page_authority_no_change_ready"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " mesh_idx=" << mesh_idx
                            << " predecessor_commit_revision="
                            << frozen_predecessor.revision.commit_revision
                            << " elapsed_us="
                            << m_gpu_paint_finalization_page_authority_us
                            << " released_height_host_bytes="
                            << released_host_bytes
                            << " owner_published=0 residency_replaced=0"
                            << " undo_snapshot_required=0"
                            << " journal_full_materialization=0";
                    });
                }
            }
            if (candidate_is_authority &&
                !m_gpu_paint_finalization_page_authority_published) {
                GpuPaintCanonicalStoreRetentionPreflight retention;
                std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> cold_history;
                // Only a proven brush-history budget miss enters recovery.
                // Ordinary Match candidates retain their Prepared-only check.
                if (candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired) {
                    const auto history_status = prepare_gpu_paint_brush_history(
                        canonical_owner, candidate_report.target_page_receipt, target_revision,
                        retention, cold_history);
                    if (history_status == GpuPaintCanonicalStoreColdHistoryStatus::Pending) {
                        m_gpu_paint_finalization_background_wait = true;
                        schedule.wait = GpuPaintProgressWait::CpuWorker;
                        schedule.immediate_requested = false;
                        m_gpu_paint_finalization_poll_interval_ms = kGpuPaintColdPrerequisiteRetryMs;
                        request_gpu_paint_finalization_progress();
                        return;
                    }
                    if (history_status != GpuPaintCanonicalStoreColdHistoryStatus::Ready) {
                        abort_gpu_paint_brush_history();
                        return;
                    }
                }
                GpuPaintMeshResources* page_render_resources =
                    stroke_resources->render_mesh_resources;
                GpuPaintPageResidencyTransitionStatus residency_status =
                    GpuPaintPageResidencyTransitionStatus::Rejected;
                if (page_render_resources != nullptr) {
                    residency_status = m_gpu_paint_stroke_pipeline->
                        stage_or_poll_page_authority_residency(
                            *page_render_resources, *stroke_resources,
                            candidate_baseline, target_revision,
                            page_render_resources->page_authority_residency_pending,
                            true, m_gpu_paint_stroke_session.sibling_resident_bytes);
                }

                if (multipart && residency_status == GpuPaintPageResidencyTransitionStatus::Prepared) {
                    // Retain the candidate, not a provisional publication. No
                    // owner, renderer or Undo cursor moves between members.
                    try {
                        if (multipart->index == size_t(mesh_idx) &&
                            multipart->batch.stage(canonical_owner, candidate_report.target_page_receipt, cold_history)) {
                            finish_gpu_height_part(candidate_report.target_page_receipt);
                            return;
                        }
                    } catch (...) {}
                    page_render_resources->page_authority_residency_pending.reset();
                    fail_gpu_paint_queue("height_batch_prepare_failed");
                    return;
                }

                // Page-native commits bypass the CPU Store tail that normally
                // publishes the volume/mesh identity used by Undo/Redo. Prepare
                // it before the irreversible Page publication, then swap it in
                // only after the owner and renderer residency both commit.
                std::vector<uint64_t> prepared_history_volume_ids;
                std::vector<uint64_t> prepared_history_mesh_signatures;
                bool history_identity_prepared = false;
                if (residency_status ==
                    GpuPaintPageResidencyTransitionStatus::Prepared) {
                    history_identity_prepared =
                        prepare_gpu_paint_history_identity(
                            prepared_history_volume_ids,
                            prepared_history_mesh_signatures);
                    if (!history_identity_prepared) {
                        residency_status =
                            GpuPaintPageResidencyTransitionStatus::Rejected;
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_history_identity"
                                << " result=preflight_rejected"
                                << " stroke_id="
                                << m_gpu_paint_finalization_stroke_id
                                << " volume_count="
                                << prepared_history_volume_ids.size()
                                << " owner_published=0";
                        });
                    }
                }
                bool owner_published = false;
                bool publication_committed = false;
                GpuPaintCanonicalStorePublicationToken
                    publication_transaction;
                if (residency_status ==
                    GpuPaintPageResidencyTransitionStatus::Prepared) {
                    retention = canonical_owner->preflight_page_publication(
                        candidate_report.target_page_receipt, target_revision,
                        candidate_report.target_page_identity, cold_history);
                    const bool retention_ready = retention.valid &&
                        retention.predecessor_available &&
                        retention.predecessor_fits_budget;
                    GpuPaintCanonicalStoreShadowReport publication_report;
                    if (retention_ready) {
                        (void)canonical_owner->
                            publish_terminal_page_transaction(
                                candidate_report.target_page_receipt,
                                target_revision,
                                candidate_report.target_page_identity,
                                kSurfacePaintDefaultHistoryHorizon,
                                retention, publication_transaction,
                                publication_report, cold_history);
                        const auto published = canonical_owner->current();
                        owner_published =
                            publication_transaction.armed() &&
                            publication_report.page_authority_active &&
                            !publication_report.authority_circuit_broken &&
                            published != nullptr &&
                            published->matches(
                                target_revision,
                                candidate_report.target_page_identity);
                        gpu_paint_log_canonical_store_shadow(
                            "terminal_page_atomic_publication",
                            target_revision, publication_report);
                    }
                    if (owner_published) {
                        residency_status = m_gpu_paint_stroke_pipeline->
                            stage_or_poll_page_authority_residency(
                                *page_render_resources, *stroke_resources,
                                candidate_baseline, target_revision,
                                page_render_resources->
                                    page_authority_residency_pending,
                                false);
                        if (residency_status ==
                            GpuPaintPageResidencyTransitionStatus::Ready) {
                            publication_committed = canonical_owner->
                                commit_page_publication(
                                    publication_transaction);
                            if (!publication_committed)
                                residency_status =
                                    GpuPaintPageResidencyTransitionStatus::
                                        Rejected;
                        } else {
                            residency_status =
                                GpuPaintPageResidencyTransitionStatus::
                                    Rejected;
                        }
                    } else {
                        residency_status =
                            GpuPaintPageResidencyTransitionStatus::Rejected;
                    }
                }

                if (residency_status ==
                        GpuPaintPageResidencyTransitionStatus::Ready &&
                    (!publication_committed || !history_identity_prepared))
                    residency_status =
                        GpuPaintPageResidencyTransitionStatus::Rejected;
                if (residency_status ==
                    GpuPaintPageResidencyTransitionStatus::Rejected) {
                    cancel_gpu_paint_brush_history();
                    GpuPaintCanonicalStoreShadowReport rollback_report;
                    const bool transaction_aborted =
                        !publication_transaction.armed() ||
                        canonical_owner->abort_page_publication(
                            publication_transaction, rollback_report);
                    if (page_render_resources != nullptr)
                        page_render_resources->
                            page_authority_residency_pending.reset();
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_terminal_page_failed = true;
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_working_failed = true;
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_last_state =
                            GpuPaintHierarchySampleState::Fatal;
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_failure_reason =
                            GpuPaintHierarchyFailureReason::RuntimeFailure;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_native_commit_gate"
                            << " result=atomic_publication_rejected"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " owner_was_published="
                            << PaintProfiling::bool_flag(owner_published)
                            << " transaction_committed="
                            << PaintProfiling::bool_flag(
                                   publication_committed)
                            << " transaction_aborted="
                            << PaintProfiling::bool_flag(
                                   transaction_aborted)
                            << " old_residency_retained=1"
                            << " model_mutated=0 cpu_replay_forbidden=1";
                    });
                }

                if (residency_status ==
                    GpuPaintPageResidencyTransitionStatus::Ready) {
                    publish_gpu_paint_history_identity(
                        std::move(prepared_history_volume_ids),
                        std::move(prepared_history_mesh_signatures));
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_history_identity"
                            << " result=published"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " volume_count="
                            << m_gpu_paint_history_volume_ids.size()
                            << " owner_and_residency_committed=1";
                    });
                    // Adopt at the atomic owner/residency handoff, before any
                    // render can see the new value or frozen host input retires.
                    if (m_gpu_paint_stroke_session.working_operation ==
                            GpuPaintWorkingOperation::HeightRange &&
                        page_height_frame_cache_enabled() && m_gpu_paint_renderer && page_render_resources)
                        (void)m_gpu_paint_renderer->adopt_page_height_snapshot(*page_render_resources,
                            m_gpu_paint_stroke_session.height_range_preview,
                            frozen_predecessor, candidate_baseline,
                            m_gpu_paint_stroke_session.persistent_hierarchy_update_serial);
                    m_gpu_paint_finalization_page_authority_published = true;
                    // Publication owns the cold history now. Retire the worker's
                    // original raw graph before waiting for display/model ack.
                    cancel_gpu_paint_brush_history();
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_terminal_page_authority_ready = true;
                    const uint64_t released_host_bytes =
                        gpu_paint_release_frozen_height_host_inputs(
                            m_gpu_paint_stroke_session);
                    m_gpu_paint_finalization_page_authority_us =
                        PaintProfiling::timestamp_us() -
                        m_gpu_paint_finalization_started_us;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_finalization"
                            << " result=page_authority_prepublication_ready"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " mesh_idx=" << mesh_idx
                            << " elapsed_us="
                            << m_gpu_paint_finalization_page_authority_us
                            << " released_height_host_bytes="
                            << released_host_bytes
                            << " transaction_committed=1"
                            << " journal_full_materialization=0"
                            << " compatibility_projection=deferred"
                            << " undo_publication=pending_ordered"
                            << " queued_strokes_wait_for_compatibility=0";
                    });
                }
            }
            const bool candidate_terminal_failure =
                !candidate_is_authority &&
                (candidate_status ==
                     GpuPaintCanonicalPageReceiptShadowStatus::Match ||
                 candidate_status ==
                     GpuPaintCanonicalPageReceiptShadowStatus::HistoryPreparationRequired ||
                 candidate_status ==
                     GpuPaintCanonicalPageReceiptShadowStatus::Mismatch ||
                 candidate_status ==
                     GpuPaintCanonicalPageReceiptShadowStatus::Rejected ||
                 candidate_status ==
                     GpuPaintCanonicalPageReceiptShadowStatus::Cancelled ||
                 (candidate_status ==
                      GpuPaintCanonicalPageReceiptShadowStatus::NoChange &&
                  !candidate_no_change) ||
                 (candidate_status ==
                      GpuPaintCanonicalPageReceiptShadowStatus::Unavailable &&
                  !candidate_queued));
            if (candidate_terminal_failure) {
                if (stroke_resources->render_mesh_resources != nullptr)
                    stroke_resources->render_mesh_resources->
                        page_authority_residency_pending.reset();
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_terminal_page_failed = true;
                m_gpu_paint_stroke_session.persistent_hierarchy_working_failed = true;
                m_gpu_paint_stroke_session.persistent_hierarchy_last_state =
                    GpuPaintHierarchySampleState::Fatal;
                m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason =
                    GpuPaintHierarchyFailureReason::RuntimeFailure;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_native_commit_gate"
                        << " result=failed_closed"
                        << " stroke_id="
                        << m_gpu_paint_finalization_stroke_id
                        << " mesh_idx=" << mesh_idx
                        << " candidate_status="
                        << static_cast<uint32_t>(candidate_status)
                        << " candidate_queued="
                        << PaintProfiling::bool_flag(candidate_queued)
                        << " authority_retained=1"
                        << " cpu_replay_forbidden=1"
                        << " model_mutated=0";
                });
            }
        }
        const bool page_native_commit =
            m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path;
        const bool page_native_no_change = page_native_commit &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_terminal_page_no_change;
        bool page_residency_ready =
            !page_native_commit || page_native_no_change;
        if (page_native_commit &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_terminal_page_authority_ready) {
            GpuPaintMeshResources* render_resources =
                stroke_resources->render_mesh_resources;
            const uint64_t expected_commit_revision =
                m_gpu_paint_stroke_session.base_commit_revision !=
                        std::numeric_limits<uint64_t>::max() ?
                    m_gpu_paint_stroke_session.base_commit_revision + 1u : 0u;
            page_residency_ready = expected_commit_revision != 0u &&
                exact_installed_page_authority(
                    render_resources, stroke_resources,
                    expected_commit_revision);
            if (!page_residency_ready) {
                if (render_resources != nullptr)
                    render_resources->page_authority_residency_pending.reset();
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_terminal_page_authority_ready = false;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_native_commit_gate"
                        << " result=installed_authority_mismatch"
                        << " stroke_id="
                        << m_gpu_paint_finalization_stroke_id
                        << " expected_commit_revision="
                        << expected_commit_revision
                        << " rollback_attempted=0 failed_closed=1";
                });
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_terminal_page_failed = true;
                m_gpu_paint_stroke_session.persistent_hierarchy_working_failed = true;
                m_gpu_paint_stroke_session.persistent_hierarchy_last_state =
                    GpuPaintHierarchySampleState::Fatal;
                m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason =
                    GpuPaintHierarchyFailureReason::RuntimeFailure;
            }
        }
        const bool commit_input_ready = page_native_commit &&
            (page_native_no_change ||
                (m_gpu_paint_stroke_session.
                     persistent_hierarchy_terminal_page_authority_ready &&
                 page_residency_ready));
        const bool commit_input_failed = !page_native_commit ||
            m_gpu_paint_stroke_session.persistent_hierarchy_terminal_page_failed ||
            m_gpu_paint_stroke_session.persistent_hierarchy_working_failed;
        if (commit_input_failed) {
            m_gpu_paint_finalization_background_wait = true;
            schedule.wait = GpuPaintProgressWait::Owner;
            schedule.immediate_requested = true;
            request_gpu_paint_finalization_progress();
            return;
        }
        // Final Page preparation may have submitted its own GPU checkpoint
        // after the preview loop's flush. Submit that fence before its deadline.
        if (gpu_paint_persistent_hierarchy_working_wait_kind(runtime) == GpuPaintProgressWait::GpuFence)
            ::Slic3r::GUI::paint_compute::Flush();
        if (!commit_input_ready && !commit_input_failed) {
            // finalize() may launch another private checkpoint/flatten. Keep
            // all sealed strokes on the same owner-thread continuation path.
            const auto sealed_view = gpu_paint_persistent_hierarchy_working_last_ready_view(
                stroke_resources->persistent_hierarchy_working);
            const bool page_residency_transition_pending =
                page_native_commit &&
                stroke_resources->render_mesh_resources != nullptr &&
                stroke_resources->render_mesh_resources->
                    page_authority_residency_pending != nullptr;
            const bool gpu_tail_pending =
                page_residency_transition_pending ||
                m_gpu_paint_stroke_session.persistent_hierarchy_finalize_flatten_in_flight ||
                gpu_paint_hierarchy_finalization_progress(m_gpu_paint_stroke_session,
                    sealed_view, m_gpu_paint_finalization_expected_serial) !=
                    GpuPaintHierarchyFinalizationProgress::Ready;
            const bool made_progress = before != gpu_paint_persistent_hierarchy_working_progress_key(runtime);
            const bool page_residency_pending =
                page_residency_transition_pending;
            schedule.wait = page_residency_pending ? GpuPaintProgressWait::GpuFence :
                (gpu_tail_pending ? gpu_paint_persistent_hierarchy_working_wait_kind(runtime) : GpuPaintProgressWait::CpuWorker);
            schedule.immediate_requested = gpu_paint_progress_can_continue(schedule.wait, made_progress);
            const bool frozen_height_cpu_wait =
                m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::HeightRange &&
                m_gpu_paint_stroke_session.persistent_hierarchy_height_input_frozen;
            // Other Page operations retain their existing terminal GPU cadence.
            const bool fast_wait = page_native_commit &&
                (schedule.wait != GpuPaintProgressWait::CpuWorker || frozen_height_cpu_wait);
            m_gpu_paint_finalization_poll_interval_ms = gpu_paint_next_wait_interval_ms(
                m_gpu_paint_finalization_poll_interval_ms, wait_before,
                schedule.wait, made_progress, fast_wait, page_native_commit);
            record_progress_poll(schedule, before_fences, runtime.progress_fences, wait_before,
                m_gpu_paint_finalization_stroke_id, m_gpu_paint_finalization_tick_count,
                runtime.completion_receipt_serial, 1u, made_progress,
                PaintProfiling::timestamp_us() - pages_started_us, "pages");
            m_gpu_paint_finalization_background_wait = true;
            request_gpu_paint_finalization_progress();
            return;
        }
        schedule.wait = gpu_paint_persistent_hierarchy_working_wait_kind(runtime);
        record_progress_poll(schedule, before_fences, runtime.progress_fences, wait_before,
            m_gpu_paint_finalization_stroke_id, m_gpu_paint_finalization_tick_count,
            runtime.completion_receipt_serial, 1u, commit_input_ready,
            PaintProfiling::timestamp_us() - pages_started_us,
            "page_terminal");
    }

    m_gpu_paint_finalization_background_wait = false;
    m_gpu_paint_finalization_wait_timer.reset();

    // The exact GPU value may become ready before the immutable model-level
    // compatibility prewarm. Start or opportunistically install that detached
    // work here, but never gate structural publication on it. The normal render
    // poller owns its continuation after this finalization state advances.
    if (exact_ready && mesh_idx >= 0 &&
        static_cast<size_t>(mesh_idx) <
            m_gpu_paint_stroke_resources.size()) {
        GpuPaintStrokeMeshResources& resources =
            m_gpu_paint_stroke_resources[static_cast<size_t>(mesh_idx)];
        const bool page_native_inherited_baseline =
            m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path &&
            resources.sparse_hierarchy_store.initialized &&
            resources.sparse_hierarchy_store.store.hierarchy()
                    .default_state() == SurfacePaintState::Inherited;
        const bool identity_ready =
            resources.authority_mesh_hash_valid &&
            resources.authority_mesh_hash != 0u &&
            resources.facet_topology != nullptr &&
            !page_native_inherited_baseline &&
            resources.source_facet_count <=
                std::numeric_limits<uint32_t>::max();
        if (identity_ready &&
            !gpu_paint_hierarchy_compatibility_has_prewarmed_topology(
                resources.hierarchy_compatibility,
                resources.authority_mesh_hash)) {
            GpuPaintHierarchyCompatibilityPrewarmSnapshot snapshot;
            GpuPaintHierarchyCompatibilityPrewarmStatus prewarm_status =
                gpu_paint_poll_hierarchy_compatibility_prewarm(
                    resources.hierarchy_compatibility_prewarm, snapshot);
            if (prewarm_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Idle) {
                const bool started =
                    gpu_paint_start_hierarchy_compatibility_prewarm(
                        resources.hierarchy_compatibility_prewarm,
                        resources.authority_mesh_hash_volume_id,
                        std::static_pointer_cast<
                            const SurfacePaintFacetTopology>(
                                resources.facet_topology),
                        static_cast<uint32_t>(
                            resources.source_facet_count),
                        resources.authority_mesh_hash,
                        resources.mesh_revision);
                if (started) {
                    prewarm_status =
                        gpu_paint_poll_hierarchy_compatibility_prewarm(
                            resources.hierarchy_compatibility_prewarm,
                            snapshot);
                } else {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_finalization"
                            << " result=model_prewarm_start_failed"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " mesh_idx=" << mesh_idx
                            << " retry_policy=post_commit_background"
                            << " gui_materialization=0";
                    });
                }
            }
            if (prewarm_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                if (!m_gpu_paint_finalization_prewarm_wait_logged) {
                    m_gpu_paint_finalization_prewarm_wait_logged = true;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_finalization"
                            << " result=continuing_model_prewarm"
                            << " stroke_id="
                            << m_gpu_paint_finalization_stroke_id
                            << " mesh_idx=" << mesh_idx
                            << " facet_count="
                            << resources.source_facet_count
                            << " ui_yielding=1 background=1"
                            << " commit_not_gated=1"
                            << " continuation=render_prewarm_chain";
                    });
                }
                // Exact TriangleSplittingData is a derived compatibility
                // value, not the structural commit authority. Keep its
                // detached prewarm alive and let the ordinary render poller
                // install/chain it after publication; mouse-up must not wait
                // for a model-sized topology pass.
            }
            if (prewarm_status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Ready) {
                const GpuPaintHierarchyCompatibilityStatus install_status =
                    gpu_paint_install_hierarchy_compatibility_prewarm(
                        resources.hierarchy_compatibility, snapshot);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_finalization"
                        << " result=install_model_prewarm"
                        << " stroke_id="
                        << m_gpu_paint_finalization_stroke_id
                        << " mesh_idx=" << mesh_idx
                        << " status="
                        << gpu_paint_hierarchy_compatibility_status_name(
                               install_status)
                        << " topology_us=" << snapshot.topology_us
                        << " canonical_us=" << snapshot.canonical_us
                        << " background_total_us=" << snapshot.total_us
                        << " gui_install_constant_time=1";
                });
                resources.hierarchy_compatibility_prewarm.reset();
            } else if (prewarm_status ==
                       GpuPaintHierarchyCompatibilityPrewarmStatus::Failed) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_finalization"
                        << " result=model_prewarm_failed"
                        << " stroke_id="
                        << m_gpu_paint_finalization_stroke_id
                        << " mesh_idx=" << mesh_idx
                        << " materialization_result="
                        << static_cast<uint32_t>(snapshot.result)
                        << " retry_policy=explicit_consumer_only"
                        << " gui_materialization=0";
                });
                resources.hierarchy_compatibility_prewarm.reset();
            }
        }
    }

    m_gpu_paint_finalization_state =
        GpuPaintFinalizationState::CommitQueued;
    const uint64_t stroke_id = m_gpu_paint_finalization_stroke_id;
    const uint64_t elapsed_us = PaintProfiling::timestamp_us() -
                                m_gpu_paint_finalization_started_us;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_finalization"
            << " result=commit_queued"
            << " stroke_id=" << stroke_id
            << " mesh_idx=" << mesh_idx
            << " expected_serial="
            << m_gpu_paint_finalization_expected_serial
            << " exact_ready=" << PaintProfiling::bool_flag(exact_ready)
            << " terminal_failure="
            << PaintProfiling::bool_flag(terminal_failure)
            << " failure_reason="
            << gpu_paint_hierarchy_failure_reason_name(
                   m_gpu_paint_stroke_session
                       .persistent_hierarchy_failure_reason)
            << " drive_frames=" << m_gpu_paint_finalization_drive_frames
            << " coordinator_tick_count="
            << m_gpu_paint_finalization_tick_count
            << " background_wait_ticks=" << m_gpu_paint_finalization_background_ticks
            << " background_gpu_ticks=" << m_gpu_paint_finalization_background_gpu_ticks
            << " preview_refresh_requests="
            << m_gpu_paint_finalization_preview_refresh_requests
            << " preview_refresh_suppressed="
            << m_gpu_paint_finalization_preview_refresh_suppressed
            << " progress_policy=deadline_ready_continuation_v4"
            << " progress_poll_steps=" << m_gpu_paint_finalization_schedule.poll_steps
            << " progress_immediate_callbacks=" << m_gpu_paint_finalization_schedule.immediate_callbacks
            << " progress_timer_callbacks=" << m_gpu_paint_finalization_schedule.timer_callbacks
            << " progress_budget_yields=" << m_gpu_paint_finalization_schedule.budget_yields
            << " progress_wake_delay_total_us=" << m_gpu_paint_finalization_schedule.wake_delay_total_us
            << " progress_wake_delay_max_us=" << m_gpu_paint_finalization_schedule.wake_delay_max_us
            << " progress_deadline_late_total_us=" << m_gpu_paint_finalization_schedule.deadline_late_total_us
            << " progress_deadline_late_max_us=" << m_gpu_paint_finalization_schedule.deadline_late_max_us
            << " progress_gui_queue_total_us=" << m_gpu_paint_finalization_schedule.gui_queue_total_us
            << " progress_gui_queue_max_us=" << m_gpu_paint_finalization_schedule.gui_queue_max_us
            << " progress_callback_work_us=" << m_gpu_paint_finalization_schedule.callback_work_us
            << " progress_context_work_us=" << m_gpu_paint_finalization_schedule.context_work_us
            << " progress_telemetry_work_us=" << m_gpu_paint_finalization_schedule.telemetry_work_us
            << " progress_fence_checks=" << m_gpu_paint_finalization_schedule.fence_checks
            << " progress_fence_pending=" << m_gpu_paint_finalization_schedule.fence_pending
            << " progress_fence_ready=" << m_gpu_paint_finalization_schedule.fence_ready
            << " progress_fence_failed=" << m_gpu_paint_finalization_schedule.fence_failed
            << " progress_gpu_wait_callbacks=" << m_gpu_paint_finalization_schedule.gpu_wait_callbacks
            << " progress_cpu_wait_callbacks=" << m_gpu_paint_finalization_schedule.cpu_wait_callbacks
            << " cpu_wait_policy=timer_without_draw_v1"
            << " drain_elapsed_us=" << elapsed_us
            << " page_candidate_queued="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_finalization_page_candidate_queued)
            << " page_authority_prepublication="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_finalization_page_authority_published)
            << " page_authority_prepublication_us="
            << m_gpu_paint_finalization_page_authority_us
            << " preview_retained=1"
            << " renderer_gate_independent=1";
    });

    // Authority publication may touch GL-backed renderer ownership. Queue it
    // only after the current render pass has released its GL state; the later
    // Model/undo phase has its own explicit render barrier.
    const std::weak_ptr<uint8_t> lifetime =
        m_gpu_paint_finalization_lifetime;
    wxGetApp().CallAfter([this, stroke_id, lifetime]() {
        if (!lifetime.expired())
            complete_gpu_paint_finalization(stroke_id);
    });
}

void GLGizmoPainterBase::complete_gpu_paint_finalization(uint64_t stroke_id)
{
    if (m_gpu_paint_queue.failed && !gpu_paint_finalization_needs_durable_history(
            m_gpu_paint_finalization_state, m_gpu_paint_finalization_page_authority_published,
            m_gpu_paint_finalization_commit_result)) {
        schedule_gpu_paint_queue_recovery();
        return; // Failed speculative work must not race recovery into publication.
    }

    const bool authority_phase =
        m_gpu_paint_finalization_state ==
            GpuPaintFinalizationState::CommitQueued;
    const bool model_phase =
        m_gpu_paint_finalization_state ==
            GpuPaintFinalizationState::ModelUpdateDispatchQueued;
    if ((!authority_phase && !model_phase) || stroke_id == 0u ||
        stroke_id != m_gpu_paint_finalization_stroke_id)
        return;

    const auto record_i1_installed_page = [&](const GpuPaintCanonicalPageBaseline& target, bool no_change) {
        if (!gpu_paint_i1_opted_in() || m_gpu_paint_stroke_session.working_operation != GpuPaintWorkingOperation::HeightRange) return;
        try {
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        auto* plater = wxGetApp().plater();
        const auto* resources = gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx);
        if (!object || !plater || !resources || object->volumes.size()>64u ||
            m_gpu_paint_finalization_mesh_idx<0 ||
            size_t(m_gpu_paint_finalization_mesh_idx)>=m_gpu_paint_history_volume_ids.size()) return;
        int part_index=0;
        for (const auto* volume : object->volumes) {
            if (!volume || !volume->is_model_part()) continue;
            if (part_index++!=m_gpu_paint_finalization_mesh_idx) continue;
            gpu_paint_i1_terminal_page_installed(plater->model(),*object,*volume,*resources,
                m_gpu_paint_stroke_session,m_gpu_paint_queue,target,gpu_paint_annotation_target(),
                stroke_id,m_gpu_paint_finalization_expected_serial,
                m_gpu_paint_history_project_identity,m_gpu_paint_history_object_id,
                m_gpu_paint_history_volume_ids[size_t(m_gpu_paint_finalization_mesh_idx)],
                plater->get_active_snapshot_time(),no_change,m_gpu_paint_finalization_page_authority_published);
            break;
        }
        } catch (...) {
            // Observation failure cannot change an installed paint value.
        }
    };

    if (authority_phase) {
        if (!m_gpu_paint_stroke_session.active ||
            m_gpu_paint_stroke_session.stroke_id != stroke_id) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_finalization"
                    << " result=aborted"
                    << " stroke_id=" << stroke_id
                    << " reason=session_lost_before_commit"
                    << " ui_yielding=1";
            });
            if (m_paint_stroke_active)
                finish_stroke_profile("finalization_session_lost", 0u);
            reset_gpu_paint_finalization();
            if (!m_gpu_paint_queue.pending.empty()) fail_gpu_paint_queue("session_lost_before_commit");
            m_parent.set_as_dirty();
            return;
        }

        if (!m_parent.make_current_for_postinit()) {
            m_gpu_paint_finalization_state =
                GpuPaintFinalizationState::Draining;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_finalization"
                    << " result=commit_deferred"
                    << " stroke_id=" << stroke_id
                    << " reason=gl_context_unavailable"
                    << " ui_yielding=1";
            });
            request_gpu_paint_finalization_progress();
            return;
        }

        GpuPaintStrokeMeshResources* page_stroke_resources =
            gpu_paint_stroke_mesh(m_gpu_paint_finalization_mesh_idx);
        GpuPaintMeshResources* page_render_resources =
            page_stroke_resources != nullptr ?
                page_stroke_resources->render_mesh_resources : nullptr;
        const bool page_native_no_change =
            m_gpu_paint_finalization_page_no_change &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_terminal_page_no_change;
        if (page_native_no_change) {
            const uint64_t input_hash = m_gpu_paint_stroke_session.replay_input_hash;
            const uint64_t commit_started_us =
                PaintProfiling::timestamp_us();
            const auto residency = page_render_resources != nullptr ?
                page_render_resources->paged_store_residency : nullptr;
            const auto canonical_owner = residency != nullptr ?
                residency->canonical_store_owner() : nullptr;
            const GpuPaintCanonicalPageBaseline current_baseline =
                canonical_owner != nullptr ?
                    canonical_owner->current_page_baseline() :
                    GpuPaintCanonicalPageBaseline {};
            const GpuPaintCanonicalPageBaseline installed_baseline =
                residency != nullptr ? residency->page_baseline() :
                                       GpuPaintCanonicalPageBaseline {};
            const GpuPaintCanonicalPageBaseline& frozen_predecessor =
                m_gpu_paint_stroke_session.authority_page_baseline;
            const bool predecessor_still_exact =
                page_stroke_resources != nullptr &&
                page_render_resources != nullptr &&
                residency != nullptr &&
                residency->status() ==
                    GpuPaintPagedStoreResidencyStatus::Ready &&
                page_render_resources->page_authority_residency_pending ==
                    nullptr &&
                canonical_owner != nullptr &&
                !canonical_owner->page_authority_circuit_broken() &&
                page_baseline_exact_match(
                    current_baseline, frozen_predecessor) &&
                page_baseline_exact_match(
                    installed_baseline, frozen_predecessor) &&
                frozen_predecessor.revision.commit_revision ==
                    m_gpu_paint_stroke_session.base_commit_revision &&
                frozen_predecessor.revision.mesh_revision ==
                    page_render_resources->mesh_revision &&
                frozen_predecessor.revision.domain_revision ==
                    page_render_resources->domain_revision &&
                frozen_predecessor.root_count ==
                    page_render_resources->source_facet_count &&
                page_stroke_resources->source_facet_count ==
                    page_render_resources->source_facet_count;
            if (!predecessor_still_exact) {
                m_gpu_paint_finalization_state =
                    GpuPaintFinalizationState::Draining;
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_terminal_page_failed = true;
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_working_failed = true;
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_failure_reason =
                        GpuPaintHierarchyFailureReason::RuntimeFailure;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_native_authority_commit"
                        << " result=failed_closed reason=no_change_predecessor"
                        << " stroke_id=" << stroke_id
                        << " owner_and_residency_exact=0"
                        << " revision_advanced=0 undo_snapshot_created=0"
                        << " cpu_replay_forbidden=1 model_mutated=0";
                });
                request_gpu_paint_finalization_progress();
                return;
            }

            if (m_paint_stroke_active) {
                m_stroke_profile.gpu_commit_route =
                    GpuPaintCommitRoute::PageNative;
                m_stroke_profile.gpu_domain_authoritative = false;
            }
            accumulate_gpu_preview_stroke_profile(
                m_gpu_paint_stroke_session);
            record_i1_installed_page(current_baseline,true);
            finish_gpu_paint_visibility_feedback(false);
            if (m_gpu_paint_stroke_pipeline != nullptr)
                m_gpu_paint_stroke_pipeline->end_stroke(
                    m_gpu_paint_stroke_session);
            cancel_gpu_paint_preview_stroke();

            // A no-change stroke displays its predecessor, not a new revision
            // bearing this stroke's id. Recovery must acknowledge that exact
            // predecessor before releasing the retained queue/history owner.
            m_gpu_paint_finalization_display_revision = current_baseline.revision;
            m_gpu_paint_finalization_display_identity = current_baseline.semantic_identity;
            m_gpu_paint_finalization_commit_result = true;
            if (m_gpu_paint_queue.executing != 0u)
                (void)m_gpu_paint_queue.mark_authority_committed(
                    m_gpu_paint_queue.executing);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            auto& failure_probe = PageHoverTest::queue_failure_for_test();
            if (failure_probe.point == PageHoverTest::QueueFailurePoint::AfterPublication) {
                failure_probe.point = PageHoverTest::QueueFailurePoint::None;
                fail_gpu_paint_queue("test_after_publication", failure_probe.detail.data());
            }
#endif
            m_gpu_paint_finalization_authority_commit_us =
                PaintProfiling::timestamp_us() - commit_started_us;
            m_gpu_paint_finalization_state =
                GpuPaintFinalizationState::ModelUpdateQueued;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_native_authority_commit"
                    << " result=no_change"
                    << " stroke_id=" << stroke_id
                    << " commit_revision="
                    << current_baseline.revision.commit_revision
                    << " authority_commit_us="
                    << m_gpu_paint_finalization_authority_commit_us
                    << " owner_published=0 residency_replaced=0"
                    << " revision_advanced=0 undo_snapshot_required=0"
                    << " authority_pending="
                    << m_gpu_paint_queue.authority_pending_count()
                    << " compatibility_pending="
                    << m_gpu_paint_queue.pending.size()
                    << " cpu_store=unchanged triangle_selector=unchanged"
                    << " model_annotation=unchanged working_memory_released=1";
            });
            PaintProfiling::log_info([&](auto& log) {
                const auto& archive = *current_baseline.archive;
                log << "phase=gpu_paint_stroke_growth result=no_change stroke_id=" << stroke_id
                    << " commit_revision=" << current_baseline.revision.commit_revision
                    << " stroke_input_hash=" << input_hash
                    << " archive_id=" << reinterpret_cast<uintptr_t>(&archive)
                    << " archive_revision=" << archive.revision
                    << " before_payload_bytes=" << archive.host_bytes << " after_payload_bytes=" << archive.host_bytes
                    << " after_capacity_bytes=" << archive.growth.capacity_bytes
                    << " before_logical_nodes=" << current_baseline.semantic_identity.logical_node_count
                    << " after_logical_nodes=" << current_baseline.semantic_identity.logical_node_count
                    << " page_bytes=" << sizeof(GpuPaintArchivePage)
                    << " scope=current_authority history_excluded=1";
            });
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            m_parent.schedule_extra_frame(0);
            return;
        }
        GpuPaintCanonicalPageBaseline committed_page_baseline;
        const uint64_t expected_page_commit_revision =
            m_gpu_paint_stroke_session.base_commit_revision ==
                    std::numeric_limits<uint64_t>::max() ?
                0u :
                m_gpu_paint_stroke_session.base_commit_revision + 1u;
        const bool page_native_authority =
            m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path &&
            m_gpu_paint_stroke_session.
                persistent_hierarchy_terminal_page_authority_ready &&
            m_gpu_paint_finalization_page_authority_published &&
            expected_page_commit_revision != 0u &&
            exact_installed_page_authority(
                page_render_resources, page_stroke_resources,
                expected_page_commit_revision, &committed_page_baseline) &&
            committed_page_baseline.revision.stroke_id == stroke_id &&
            committed_page_baseline.receipt &&
            committed_page_baseline.receipt->working_update_serial() ==
                m_gpu_paint_finalization_expected_serial;
        if (m_gpu_paint_stroke_session.
                persistent_hierarchy_page_native_fast_path &&
            !page_native_authority) {
            m_gpu_paint_finalization_state =
                GpuPaintFinalizationState::Draining;
            m_gpu_paint_stroke_session.
                persistent_hierarchy_terminal_page_failed = true;
            m_gpu_paint_stroke_session.
                persistent_hierarchy_working_failed = true;
            m_gpu_paint_stroke_session.
                persistent_hierarchy_failure_reason =
                    GpuPaintHierarchyFailureReason::RuntimeFailure;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_native_authority_commit"
                    << " result=failed_closed"
                    << " stroke_id=" << stroke_id
                    << " expected_commit_revision="
                    << expected_page_commit_revision
                    << " owner_and_residency_exact=0"
                    << " cpu_replay_forbidden=1 model_mutated=0";
            });
            request_gpu_paint_finalization_progress();
            return;
        }
        if (page_native_authority) {
            // Capture only scalar observations; do not retain another baseline
            // owner across working cleanup or scan any Page on the GUI thread.
            const auto& preceding = m_gpu_paint_stroke_session.authority_page_baseline;
            const uint64_t before_payload = preceding.archive ? preceding.archive->host_bytes : 0u;
            const uint64_t before_nodes = preceding.semantic_identity.logical_node_count;
            const uint64_t input_hash = m_gpu_paint_stroke_session.replay_input_hash;
            const uint64_t commit_started_us =
                PaintProfiling::timestamp_us();
            // A small source mesh can have a large painted hierarchy. Match
            // frame-cache admission using both sides of the publication so
            // cold compact preparation keeps the accepted color frame even
            // when this stroke collapses a previously deep hierarchy.
            const bool prepare_display_after_cleanup = page_render_resources &&
                (page_render_resources->source_facet_count >= 1000000u ||
                 preceding.semantic_identity.logical_node_count >= 1000000u ||
                 committed_page_baseline.semantic_identity.logical_node_count >= 1000000u) &&
                m_gpu_paint_stroke_session.working_operation != GpuPaintWorkingOperation::HeightRange;
            CpuFacetStateMirror::MeshState* mesh_state =
                m_cpu_facet_state_mirror != nullptr ?
                    m_cpu_facet_state_mirror->mesh(
                        m_gpu_paint_finalization_mesh_idx) : nullptr;
            const bool scalar_revision_ready = mesh_state != nullptr &&
                (mesh_state->commit_revision ==
                     m_gpu_paint_stroke_session.base_commit_revision ||
                 mesh_state->commit_revision ==
                     committed_page_baseline.revision.commit_revision);
            if (!scalar_revision_ready) {
                m_gpu_paint_finalization_state =
                    GpuPaintFinalizationState::Draining;
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_terminal_page_failed = true;
                m_gpu_paint_stroke_session.
                    persistent_hierarchy_working_failed = true;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_native_authority_commit"
                        << " result=failed_closed reason=mirror_revision"
                        << " stroke_id=" << stroke_id
                        << " mirror_commit_revision="
                        << (mesh_state != nullptr ?
                                mesh_state->commit_revision : 0u)
                        << " base_commit_revision="
                        << m_gpu_paint_stroke_session.base_commit_revision
                        << " target_commit_revision="
                        << committed_page_baseline.revision.commit_revision
                        << " cpu_vectors_mutated=0";
                });
                request_gpu_paint_finalization_progress();
                return;
            }

            mesh_state->commit_revision =
                committed_page_baseline.revision.commit_revision;
            mesh_state->domain_cell_states_authoritative = false;
            if (page_render_resources != nullptr)
                page_render_resources->
                    uploaded_domain_cell_states_exact = false;
            m_gpu_paint_stroke_session.
                persistent_hierarchy_latest_commit_qualified_serial =
                    m_gpu_paint_stroke_session.
                        persistent_hierarchy_update_serial;
            if (m_paint_stroke_active) {
                m_stroke_profile.gpu_commit_route =
                    GpuPaintCommitRoute::PageNative;
                m_stroke_profile.gpu_domain_authoritative = false;
            }
            accumulate_gpu_preview_stroke_profile(
                m_gpu_paint_stroke_session);
            m_gpu_paint_finalization_display_revision = committed_page_baseline.revision;
            m_gpu_paint_finalization_display_identity = committed_page_baseline.semantic_identity;
            record_i1_installed_page(committed_page_baseline,false);
            finish_gpu_paint_visibility_feedback(true);
            if (prepare_display_after_cleanup && m_gpu_paint_renderer)
                m_gpu_paint_renderer->retain_page_commit_display(*page_render_resources,
                    preceding,committed_page_baseline,stroke_id);
            if (m_gpu_paint_stroke_pipeline != nullptr)
                m_gpu_paint_stroke_pipeline->end_stroke(
                    m_gpu_paint_stroke_session);
            cancel_gpu_paint_preview_stroke();

            m_gpu_paint_finalization_commit_result = true;
            if (m_gpu_paint_queue.executing != 0u)
                (void)m_gpu_paint_queue.mark_authority_committed(
                    m_gpu_paint_queue.executing);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            auto& failure_probe = PageHoverTest::queue_failure_for_test();
            if (failure_probe.point == PageHoverTest::QueueFailurePoint::AfterPublication) {
                failure_probe.point = PageHoverTest::QueueFailurePoint::None;
                fail_gpu_paint_queue("test_after_publication", failure_probe.detail.data());
            }
#endif
            update_gpu_paint_queue_preview(m_gpu_paint_finalization_mesh_idx);
            m_gpu_paint_page_legacy_materialization_required = true;
            m_gpu_paint_finalization_authority_commit_us =
                PaintProfiling::timestamp_us() - commit_started_us;
            m_gpu_paint_finalization_state =
                prepare_display_after_cleanup ?
                    GpuPaintFinalizationState::PreparingCommittedDisplay :
                    GpuPaintFinalizationState::ModelUpdateQueued;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_native_authority_commit"
                    << " result=ready"
                    << " stroke_id=" << stroke_id
                    << " commit_revision="
                    << committed_page_baseline.revision.commit_revision
                    << " semantic_visible_hash="
                    << committed_page_baseline.semantic_identity.visible_hash
                    << " semantic_structure_hash="
                    << committed_page_baseline.semantic_identity.structure_hash
                    << " authority_commit_us="
                    << m_gpu_paint_finalization_authority_commit_us
                    << " authority_pending="
                    << m_gpu_paint_queue.authority_pending_count()
                    << " compatibility_pending="
                    << m_gpu_paint_queue.pending.size()
                    << " cpu_store=deferred triangle_selector=deferred"
                    << " model_annotation=deferred strong_reconcile=deferred"
                    << " cpu_vectors_mutated=0 working_memory_released=1";
            });
            PaintProfiling::log_info([&](auto& log) {
                const auto& archive = *committed_page_baseline.archive;
                log << "phase=gpu_paint_stroke_growth result=committed stroke_id=" << stroke_id
                    << " commit_revision=" << committed_page_baseline.revision.commit_revision
                    << " stroke_input_hash=" << input_hash
                    << " archive_id=" << reinterpret_cast<uintptr_t>(&archive)
                    << " archive_revision=" << archive.revision
                    << " before_payload_bytes=" << before_payload << " after_payload_bytes=" << archive.host_bytes
                    << " after_capacity_bytes=" << archive.growth.capacity_bytes
                    << " before_logical_nodes=" << before_nodes
                    << " after_logical_nodes=" << committed_page_baseline.semantic_identity.logical_node_count
                    << " page_bytes=" << sizeof(GpuPaintArchivePage)
                    << " scope=current_authority history_excluded=1";
            });
            if (prepare_display_after_cleanup) {
                advance_gpu_paint_committed_display_preparation();
                return;
            }
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            m_parent.schedule_extra_frame(0);
            return;
        }

        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_native_authority_commit"
                << " result=failed_closed reason=page_receipt_missing"
                << " stroke_id=" << stroke_id
                << " authority_retained=1 cpu_replay_forbidden=1 model_mutated=0";
        });
        if (m_paint_stroke_active)
            m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
        if (m_paint_stroke_active)
            finish_stroke_profile("page_receipt_missing", 0u);
        reset_gpu_paint_finalization();
        if (!m_gpu_paint_queue.pending.empty())
            fail_gpu_paint_queue("page_receipt_missing");
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }

    const bool page_native_model_deferred =
        m_gpu_paint_finalization_commit_result &&
        m_gpu_paint_finalization_page_authority_published;
    const bool page_native_no_change =
        m_gpu_paint_finalization_commit_result &&
        m_gpu_paint_finalization_page_no_change;
    const uint64_t snapshot_started_us = PaintProfiling::timestamp_us();
    const size_t snapshot_time_before =
        wxGetApp().plater()->get_active_snapshot_time();
    std::unique_ptr<Plater::TakeSnapshot> snapshot;
    if (!page_native_no_change)
        snapshot = std::make_unique<Plater::TakeSnapshot>(
            wxGetApp().plater(), m_gpu_paint_finalization_action_name,
            UndoRedo::SnapshotType::GizmoAction);
    // TakeSnapshot advances the application cursor immediately. Record that
    // cursor before update_model_object() can trigger a nested data_changed();
    // a later equal-content Undo/Redo is then directed by cursor movement.
    const size_t snapshot_time_after =
        wxGetApp().plater()->get_active_snapshot_time();
    const uint64_t painted_volume_id =
        m_gpu_paint_finalization_mesh_idx >= 0 &&
        static_cast<size_t>(m_gpu_paint_finalization_mesh_idx) <
            m_gpu_paint_history_volume_ids.size() ?
            m_gpu_paint_history_volume_ids[
                static_cast<size_t>(m_gpu_paint_finalization_mesh_idx)] :
            kSurfacePaintAuthorityInvalidVolumeId;
    if (!page_native_no_change &&
        snapshot_time_after > snapshot_time_before) {
        try {
            // take_snapshot() replaces the active entry and, after an Undo
            // branch, gives the captured pre-action state the fresh timestamp
            // immediately before snapshot_time_after. Carry its paint proof
            // before dropping the old branch.
            uint64_t preceding_paint_volume_id =
                kSurfacePaintAuthorityInvalidVolumeId;
            const auto preceding_transition =
                m_gpu_paint_history_paint_snapshot_volumes.find(
                    snapshot_time_before);
            if (preceding_transition !=
                m_gpu_paint_history_paint_snapshot_volumes.end())
                preceding_paint_volume_id = preceding_transition->second;
            m_gpu_paint_history_paint_snapshot_volumes.erase(
                m_gpu_paint_history_paint_snapshot_volumes.lower_bound(
                    snapshot_time_before),
                m_gpu_paint_history_paint_snapshot_volumes.end());
            if (preceding_paint_volume_id !=
                kSurfacePaintAuthorityInvalidVolumeId)
                m_gpu_paint_history_paint_snapshot_volumes.insert_or_assign(
                    snapshot_time_after - 1u,
                    preceding_paint_volume_id);
            if (painted_volume_id != kSurfacePaintAuthorityInvalidVolumeId)
                m_gpu_paint_history_paint_snapshot_volumes.insert_or_assign(
                    snapshot_time_after, painted_volume_id);
            while (m_gpu_paint_history_paint_snapshot_volumes.size() >
                   kSurfacePaintDefaultHistoryHorizon + 1u)
                m_gpu_paint_history_paint_snapshot_volumes.erase(
                    m_gpu_paint_history_paint_snapshot_volumes.begin());
        } catch (...) {
            // Direction metadata is an optimization/proof only. On
            // allocation failure equal-token history fails closed.
        }
    }
    if (!page_native_no_change) {
        m_gpu_paint_history_reconcile_progress = {};
        m_gpu_paint_history_snapshot_time = snapshot_time_after;
        m_gpu_paint_history_snapshot_time_valid = true;
    }
    const uint64_t snapshot_us = page_native_no_change ? 0u :
        PaintProfiling::timestamp_us() - snapshot_started_us;
    const uint64_t model_update_started_us = PaintProfiling::timestamp_us();
    if (!page_native_no_change && !page_native_model_deferred)
        update_model_object();
    const uint64_t model_update_us =
        (page_native_no_change || page_native_model_deferred) ? 0u :
        PaintProfiling::timestamp_us() - model_update_started_us;

    const uint64_t active_commit_us =
        m_gpu_paint_finalization_authority_commit_us + snapshot_us +
        model_update_us;
    if (m_paint_stroke_active)
        finish_stroke_profile(
            page_native_no_change ? "left_up_no_change" :
                                    "left_up_finalized",
            active_commit_us);
    const uint64_t total_elapsed_us =
        PaintProfiling::timestamp_us() - m_gpu_paint_finalization_started_us;
    const uint64_t coordinator_yield_us = total_elapsed_us > active_commit_us ?
        total_elapsed_us - active_commit_us : 0u;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_finalization"
            << " result="
            << (page_native_no_change ? "no_change" : "complete")
            << " stroke_id=" << stroke_id
            << " committed_or_fallback_applied="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_finalization_commit_result)
            << " semantic_no_change="
            << PaintProfiling::bool_flag(page_native_no_change)
            << " drive_frames=" << m_gpu_paint_finalization_drive_frames
            << " background_wait_ticks=" << m_gpu_paint_finalization_background_ticks
            << " background_gpu_ticks=" << m_gpu_paint_finalization_background_gpu_ticks
            << " preview_refresh_requests="
            << m_gpu_paint_finalization_preview_refresh_requests
            << " preview_refresh_suppressed="
            << m_gpu_paint_finalization_preview_refresh_suppressed
            << " progress_policy=deadline_ready_continuation_v4"
            << " progress_poll_steps=" << m_gpu_paint_finalization_schedule.poll_steps
            << " progress_immediate_callbacks=" << m_gpu_paint_finalization_schedule.immediate_callbacks
            << " progress_timer_callbacks=" << m_gpu_paint_finalization_schedule.timer_callbacks
            << " progress_budget_yields=" << m_gpu_paint_finalization_schedule.budget_yields
            << " progress_wake_delay_total_us=" << m_gpu_paint_finalization_schedule.wake_delay_total_us
            << " progress_wake_delay_max_us=" << m_gpu_paint_finalization_schedule.wake_delay_max_us
            << " progress_deadline_late_total_us=" << m_gpu_paint_finalization_schedule.deadline_late_total_us
            << " progress_deadline_late_max_us=" << m_gpu_paint_finalization_schedule.deadline_late_max_us
            << " progress_gui_queue_total_us=" << m_gpu_paint_finalization_schedule.gui_queue_total_us
            << " progress_gui_queue_max_us=" << m_gpu_paint_finalization_schedule.gui_queue_max_us
            << " progress_callback_work_us=" << m_gpu_paint_finalization_schedule.callback_work_us
            << " progress_context_work_us=" << m_gpu_paint_finalization_schedule.context_work_us
            << " progress_telemetry_work_us=" << m_gpu_paint_finalization_schedule.telemetry_work_us
            << " progress_fence_checks=" << m_gpu_paint_finalization_schedule.fence_checks
            << " progress_fence_pending=" << m_gpu_paint_finalization_schedule.fence_pending
            << " progress_fence_ready=" << m_gpu_paint_finalization_schedule.fence_ready
            << " progress_fence_failed=" << m_gpu_paint_finalization_schedule.fence_failed
            << " progress_gpu_wait_callbacks=" << m_gpu_paint_finalization_schedule.gpu_wait_callbacks
            << " progress_cpu_wait_callbacks=" << m_gpu_paint_finalization_schedule.cpu_wait_callbacks
            << " cpu_wait_policy=timer_without_draw_v1"
            << " authority_commit_us="
            << m_gpu_paint_finalization_authority_commit_us
            << " snapshot_us=" << snapshot_us
            << " snapshot_time_before=" << snapshot_time_before
            << " snapshot_time_after=" << snapshot_time_after
            << " history_volume_id=" << painted_volume_id
            << " history_transition_count="
            << m_gpu_paint_history_paint_snapshot_volumes.size()
            << " model_update_us=" << model_update_us
            << " model_update_deferred="
            << PaintProfiling::bool_flag(page_native_model_deferred)
            << " legacy_materialization_barrier_required="
            << PaintProfiling::bool_flag(
                   m_gpu_paint_page_legacy_materialization_required)
            << " active_commit_us=" << active_commit_us
            << " total_elapsed_us=" << total_elapsed_us
            << " coordinator_yield_us=" << coordinator_yield_us
            << " coordinator_phases=4"
            << " gui_publication_phases=2"
            << " committed_view_render_barrier=" << m_gpu_paint_finalization_complete_frame_ack
            << " ui_yielding=1";
    });
    // Move the request out before reset invalidates callbacks on cancellation.
    // Only a durable paint result may resume normal exit. Keep one event-loop
    // boundary so the leaving-gizmo snapshot follows the completed paint undo
    // unit instead of nesting inside its TakeSnapshot/Model callback.
    auto deactivation = std::move(m_gpu_paint_deferred_deactivation);
    const bool deferred_undo = m_gpu_paint_queue.published_undo_pending;
    const bool undo_snapshot_ready = page_native_no_change || snapshot_time_after > snapshot_time_before;
    const bool complete_frame_ack = m_gpu_paint_finalization_complete_frame_ack;
    const bool committed = m_gpu_paint_finalization_commit_result;
    const int preparation_mesh_index = m_gpu_paint_finalization_mesh_idx;
    const uint64_t callback_generation = m_gpu_paint_callback_generation;
    const ObjectID object_id = m_old_mo_id;
    const size_t committed_snapshot_time = wxGetApp().plater()->get_active_snapshot_time();
    reset_gpu_paint_finalization();
    if (m_gpu_paint_queue.executing) {
        if (!committed) { fail_gpu_paint_queue("commit_rejected"); return; }
        const auto queue_id = m_gpu_paint_queue.executing;
        m_gpu_paint_queue.complete(queue_id);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result="
                << (page_native_no_change ? "no_change" : "committed")
                << " queue_id=" << queue_id << " stroke_id=" << stroke_id
                << " pending=" << m_gpu_paint_queue.pending.size();
        });
    }
    if (m_gpu_paint_queue.failed) {
        if (deactivation) m_gpu_paint_queue_deactivation = std::move(deactivation);
        schedule_gpu_paint_queue_recovery();
        return; // Recovery releases the barrier after successful history has retired.
    }
    if (!m_gpu_paint_queue.pending.empty()) {
        if (!committed) { fail_gpu_paint_queue("baseline_commit_rejected"); return; }
        if (deactivation) m_gpu_paint_queue_deactivation = std::move(deactivation);
        schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame(); return;
    }
    if (committed) {
        wxGetApp().plater()->get_notification_manager()->clear_paint_operation_feedback();
    }
    if (committed && deferred_undo) {
        m_gpu_paint_queue.published_undo_pending = true;
        if (deactivation)
            m_gpu_paint_queue_deactivation = std::move(deactivation);
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        wxGetApp().CallAfter([this, lifetime, stroke_id, callback_generation,
                             object_id, committed_snapshot_time, undo_snapshot_ready, complete_frame_ack]() {
            if (lifetime.expired() || callback_generation != m_gpu_paint_callback_generation ||
                m_paint_stroke_id != stroke_id || !m_gpu_paint_queue.published_undo_pending)
                return;
            auto* plater = wxGetApp().plater();
            const int object_idx = m_parent.get_selection().get_object_idx();
            const bool target_matches = complete_frame_ack && undo_snapshot_ready &&
                m_state == On && !gpu_paint_finalization_active() &&
                m_gpu_paint_queue.pending.empty() && plater != nullptr &&
                plater->get_active_snapshot_time() == committed_snapshot_time &&
                object_idx >= 0 && size_t(object_idx) < plater->model().objects.size() &&
                plater->model().objects[size_t(object_idx)]->id() == object_id;
            m_gpu_paint_queue.published_undo_pending = false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_queue result="
                    << (target_matches ? "undo_resuming_after_display" : "deferred_undo_target_changed")
                    << " stroke_id=" << stroke_id
                    << " complete_frame_ack=" << complete_frame_ack
                    << " snapshot_ready=" << undo_snapshot_ready;
            });
            if (target_matches) {
                plater->undo();
                if (!lifetime.expired() && callback_generation == m_gpu_paint_callback_generation &&
                    m_state == On && m_old_mo_id == object_id)
                    resume_gpu_paint_queue_after_region();
            }
        });
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }
    if (committed && !deactivation)
        schedule_gpu_paint_page_preparation(preparation_mesh_index);
    if (committed && complete_frame_ack && !deactivation && !m_gpu_paint_queue_deactivation)
        schedule_gpu_paint_idle_cold_history(preparation_mesh_index);
    if (m_gpu_paint_page_legacy_materialization_required) {
        if (deactivation)
            m_gpu_paint_queue_deactivation = std::move(deactivation);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_deferred_deactivation"
                << " result=retained_after_page_commit"
                << " stroke_id=" << stroke_id
                << " page_owner_retained=1 stage2_barrier_required=1";
        });
        if (m_gpu_paint_queue_deactivation) advance_gpu_paint_page_close();
    } else if (!deactivation) {
        deactivation = std::move(m_gpu_paint_queue_deactivation);
    }
    if (!m_gpu_paint_page_legacy_materialization_required &&
        committed && deactivation) {
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        wxGetApp().CallAfter([this, lifetime, stroke_id, callback_generation, object_id,
                             committed_snapshot_time, deactivation = std::move(deactivation)]() {
            if (lifetime.expired())
                return;
            auto* plater = wxGetApp().plater();
            const int object_idx = m_parent.get_selection().get_object_idx();
            if (m_state != On || gpu_paint_finalization_active() ||
                m_paint_stroke_id != stroke_id || callback_generation != m_gpu_paint_callback_generation ||
                plater == nullptr || plater->get_active_snapshot_time() != committed_snapshot_time ||
                object_idx < 0 || size_t(object_idx) >= plater->model().objects.size() ||
                plater->model().objects[size_t(object_idx)]->id() != object_id)
                return;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_deferred_deactivation result=resuming_after_commit"
                    << " stroke_id=" << stroke_id << " model_and_undo_published=1";
            });
            if (!defer_deactivation(deactivation)) {
                complete_gpu_paint_deferred_action(deactivation);
                if (!lifetime.expired() && m_state == On && gpu_paint_scene_handoff_pending()) {
                    // Keep the modeless conversion dialog alive while the
                    // Page scene handoff waits for publication.
                    PaintProfiling::log_info([](auto& log) {
                        log << "phase=gpu_paint_conversion result=scene_handoff_retained"
                            << " reason=publication_barrier";
                    });
                }
            }
        });
    }
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

} // namespace Slic3r::GUI








