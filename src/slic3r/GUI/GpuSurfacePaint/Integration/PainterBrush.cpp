// GPU brush-preview bridge. The generic gizmo event handler owns CPU selector
// fallback; this unit owns only GPU admission, sampling, dispatch and cleanup.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Geometry/Domain.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/HierarchyRollout.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

namespace {

GpuPaintBrushProjection brush_projection(TriangleSelector::CursorType cursor, const Transform3d& transform)
{
    const auto& camera = wxGetApp().plater()->get_camera();
    if (cursor == TriangleSelector::CIRCLE && camera.get_type() == Camera::EType::Ortho)
        return GpuPaintBrushProjection::orthographic(transform, camera.get_dir_forward());
    return {};
}

bool is_automatic_gpu_brush_failure(
    GpuPaintStrokeSupportReason reason)
{
    // Internal preparation failures select a complete CPU stroke only before
    // GPU input. Pending Page conversion keeps its intent for a later retry.
    switch (reason) {
    case GpuPaintStrokeSupportReason::GpuFirstDisplayMissingMeshResources:
    case GpuPaintStrokeSupportReason::GpuFirstDisplayMixedSourceFacetFallback:
    case GpuPaintStrokeSupportReason::GpuFirstDisplayRendererNotReady:
    case GpuPaintStrokeSupportReason::PipelineUnavailable:
    case GpuPaintStrokeSupportReason::MeshNotReady:
        return true;
    default:
        return false;
    }
}

} // namespace

bool GLGizmoPainterBase::queue_gpu_paint_brush_before_begin(
    int mesh_idx, const TriangleMesh& source_mesh, const Vec2d& mouse,
    const std::vector<ProjectedMousePosition>& positions, const Vec3f& camera,
    const Transform3d& transform, const TriangleSelector::ClippingPlane& clipping,
    EnforcerBlockerType target, bool cpu_only)
{
    if (m_gpu_paint_stroke_session.active || positions.empty() ||
        m_gpu_paint_queue.capturing || m_gpu_paint_queue.failed)
        return false;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (!object || !render || object->id() != m_old_mo_id) return false;
    const ModelVolume* volume = nullptr;
    int index = 0;
    for (const auto* candidate : object->volumes)
        if (candidate->is_model_part() && index++ == mesh_idx) { volume = candidate; break; }
    if (!volume) return false;
    GpuPaintQueuedStroke frozen;
    frozen.object_id = object->id().id; frozen.volume_id = volume->id().id;
    frozen.mesh_idx = mesh_idx; frozen.mesh_revision = render->mesh_revision;
    frozen.transform = transform; frozen.camera = camera; frozen.clipping = clipping;
    frozen.projection = brush_projection(m_cursor_type, transform);
    frozen.overhang_angle = overhang_filter_angle(-1.f);
    frozen.cursor = m_cursor_type; frozen.target = uint32_t(target);
    frozen.radius = m_cursor_type == TriangleSelector::HEIGHT_RANGE ? m_cursor_height : m_cursor_radius;
    frozen.precision = surface_paint_default_precision_contract();
    if (frozen.cursor == TriangleSelector::HEIGHT_RANGE)
        frozen.precision.epsilon_abs = 0.1f;
    frozen.cpu_only = cpu_only; frozen.triangle_splitting = m_triangle_splitting_enabled;
    frozen.right_button = m_button_down == Button::Right;
    bool accepted = false;
    try {
        for (size_t i = 0; i < positions.size(); ++i) {
            const auto& hit = positions[i];
            GpuPaintStrokeBrushSample sample;
            sample.clipping = frozen.clipping;
            sample.overhang_angle = frozen.overhang_angle;
            sample.cursor_type = frozen.cursor; sample.radius = frozen.radius;
            sample.state_value = frozen.target; sample.p0 = hit.mesh_hit;
            sample.facet_hint = int(hit.facet_idx); sample.seed_cell_id = sample.facet_hint;
            sample.dir = frozen.projection.direction(sample.p0, camera);
            gpu_paint_compute_facet_barycentric(source_mesh, hit.facet_idx,
                sample.p0, sample.hit_barycentric);
            if (i && frozen.cursor != TriangleSelector::HEIGHT_RANGE) {
                sample.mode = GpuPaintStrokeBrushMode::Capsule;
                sample.p1 = positions[i - 1u].mesh_hit;
            }
            if (!(i == 0u ? m_gpu_paint_queue.begin(frozen, sample) : m_gpu_paint_queue.append(sample))) {
                if (accepted) fail_gpu_paint_queue("input_queue_admission_rejected");
                break;
            }
            accepted = true;
            if (gpu_paint_i1_opted_in() && sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
                const auto& actual = *m_gpu_paint_queue.pending.back();
                const auto accepted_context = capture_gpu_paint_accepted_height_context(mesh_idx, source_mesh,
                    actual.transform, actual.clipping, GpuPaintAcceptedHeightOrigin::QueuedBeforeBegin);
                gpu_paint_i1_queue_accepted(actual.id, actual.samples.size(), sample, actual.precision, accepted_context);
            }
        }
    } catch (const std::bad_alloc&) {
        if (accepted) fail_gpu_paint_queue("input_owner_allocation");
    }
    if (!accepted) return false;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_begin result=input_retained"
            << " mesh_idx=" << mesh_idx << " cpu_selected=" << cpu_only
            << " gpu_transaction_started=0";
    });
    m_gpu_paint_queue_last_mouse = mouse;
    m_button_down = Button::None;
    m_gpu_paint_deferred_mouse_pending = false;
    if (m_paint_stroke_active) finish_stroke_profile("page_begin_queued", 0u);
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame();
    return true;
}

void GLGizmoPainterBase::finish_gpu_paint_drag_upstream_profile(
    GpuPaintDragUpstreamProfileContext& profile,
    int                                 mesh_idx,
    bool                                preview_updated)
{
    if (!profile.enabled || profile.finished)
        return;
    profile.finished = true;

    const uint64_t finished_us = PaintProfiling::timestamp_us();
    const uint64_t handler_us = finished_us >= profile.event_started_us ?
        finished_us - profile.event_started_us : 0;
    const uint64_t raycast_calls = m_stroke_profile.raycast_calls >=
            profile.raycast_calls_before ?
        m_stroke_profile.raycast_calls - profile.raycast_calls_before : 0;
    const uint64_t raycast_us = m_stroke_profile.raycast_total_us >=
            profile.raycast_total_before_us ?
        m_stroke_profile.raycast_total_us -
            profile.raycast_total_before_us : 0;

    ++m_stroke_profile.upstream_completed_event_count;
    m_stroke_profile.upstream_setup_total_us += profile.setup_us;
    m_stroke_profile.upstream_setup_max_us = std::max(
        m_stroke_profile.upstream_setup_max_us, profile.setup_us);
    m_stroke_profile.upstream_projection_total_us += profile.projection_us;
    m_stroke_profile.upstream_projection_max_us = std::max(
        m_stroke_profile.upstream_projection_max_us, profile.projection_us);
    m_stroke_profile.upstream_projection_input_position_count +=
        profile.projection_input_position_count;
    m_stroke_profile.upstream_projection_raycast_position_count +=
        profile.projection_raycast_position_count;
    m_stroke_profile.upstream_projection_output_position_count +=
        profile.projection_output_position_count;
    m_stroke_profile.upstream_projection_closest_facet_count +=
        profile.projection_closest_facet_count;
    m_stroke_profile.upstream_support_total_us += profile.timing.support_us;
    m_stroke_profile.upstream_support_max_us = std::max(
        m_stroke_profile.upstream_support_max_us,
        profile.timing.support_us);
    m_stroke_profile.upstream_begin_total_us += profile.timing.begin_us;
    m_stroke_profile.upstream_begin_max_us = std::max(
        m_stroke_profile.upstream_begin_max_us, profile.timing.begin_us);
    m_stroke_profile.upstream_cursor_sample_total_us +=
        profile.timing.cursor_sample_us;
    m_stroke_profile.upstream_cursor_sample_max_us = std::max(
        m_stroke_profile.upstream_cursor_sample_max_us,
        profile.timing.cursor_sample_us);
    m_stroke_profile.upstream_append_total_us += profile.timing.append_us;
    m_stroke_profile.upstream_append_max_us = std::max(
        m_stroke_profile.upstream_append_max_us, profile.timing.append_us);
    m_stroke_profile.upstream_dirty_total_us += profile.timing.dirty_us;
    m_stroke_profile.upstream_dirty_max_us = std::max(
        m_stroke_profile.upstream_dirty_max_us, profile.timing.dirty_us);
    m_stroke_profile.upstream_handler_total_us += handler_us;
    m_stroke_profile.upstream_handler_max_us = std::max(
        m_stroke_profile.upstream_handler_max_us, handler_us);

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_drag_upstream"
            << " stroke_id=" << m_stroke_profile.stroke_id
            << " drag_event_index=" <<
                m_stroke_profile.upstream_drag_event_count
            << " mesh_idx=" << mesh_idx
            << " preview_updated=" << (preview_updated ? 1 : 0)
            << " event_gap_us=" << profile.event_gap_us
            << " setup_us=" << profile.setup_us
            << " projection_us=" << profile.projection_us
            << " projection_input_positions=" <<
                profile.projection_input_position_count
            << " projection_raycast_positions=" <<
                profile.projection_raycast_position_count
            << " projection_output_positions=" <<
                profile.projection_output_position_count
            << " projection_closest_facet_calls=" <<
                profile.projection_closest_facet_count
            << " raycast_calls=" << raycast_calls
            << " raycast_us=" << raycast_us
            << " support_us=" << profile.timing.support_us
            << " begin_us=" << profile.timing.begin_us
            << " cursor_sample_us=" << profile.timing.cursor_sample_us
            << " append_us=" << profile.timing.append_us
            << " dirty_us=" << profile.timing.dirty_us
            << " sample_count=" << profile.timing.sample_count
            << " handler_us=" << handler_us;
    });
}

GpuPaintBrushPreviewResult GLGizmoPainterBase::dispatch_gpu_paint_brush_preview(
    int                                              mesh_idx,
    const TriangleMesh&                              source_mesh,
    const Vec2d&                                     mouse_position,
    const std::vector<ProjectedMousePosition>&       projected_mouse_positions,
    const Vec3f&                                     camera_pos,
    const Transform3d&                               trafo_matrix,
    const TriangleSelector::ClippingPlane&           clp,
    EnforcerBlockerType                              new_state,
    bool                                             shift_down,
    GpuPaintDragUpstreamProfileContext&              profile)
{
    GpuPaintBrushPreviewResult result;
    if (m_gpu_paint_queue.published_undo_pending) { result.handled = true; return result; }
    if (m_gpu_paint_legacy_import_deferred_for_history &&
        !m_gpu_paint_stroke_session.active &&
        m_parent.make_current_for_postinit())
        resume_gpu_paint_legacy_import_for_edit();
    if (m_gpu_paint_entry_conversion_active) { result.handled = true; return result; }
    const uint64_t support_started_us = PaintProfiling::timestamp_us();
    const bool continuing_gpu_preview = can_continue_gpu_paint_preview_stroke(
        mesh_idx, m_button_down, shift_down);
    const GpuPaintStrokeSupportReason gpu_preview_support_reason =
        continuing_gpu_preview ? GpuPaintStrokeSupportReason::Supported :
        evaluate_gpu_stroke_preview_support(
            mesh_idx, m_button_down, shift_down);
    const uint64_t support_finished_us = PaintProfiling::timestamp_us();
    if (profile.enabled && support_finished_us >= support_started_us)
        profile.timing.support_us += support_finished_us - support_started_us;

    if (!m_paint_stroke_active) {
        begin_stroke_profile();
        m_stroke_profile.gpu_supported_scope =
            gpu_preview_support_reason == GpuPaintStrokeSupportReason::Supported;
        m_stroke_profile.gpu_supported_scope_reason = gpu_preview_support_reason;
    }

    const bool failed_authority_session = m_gpu_paint_stroke_session.active &&
        (m_gpu_paint_stroke_session.persistent_hierarchy_working_failed ||
         m_gpu_paint_stroke_session.persistent_hierarchy_last_state ==
             GpuPaintHierarchySampleState::Fatal ||
         (m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason !=
              GpuPaintHierarchyFailureReason::None &&
          m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason !=
              GpuPaintHierarchyFailureReason::SourcePending));
    if (failed_authority_session) {
        // Keep the failed session alive until LeftUp. Its working Pages are
        // private, while the preceding baseline remains the published value. Cancelling here would return
        // handled=false to the generic gizmo code and immediately admit
        // TriangleSelector fallback/demotion before any model mutation exists.
        // Swallowing later drag samples is O(1); finalization rolls the private
        // stroke back and restores the already-resident committed image.
        if (!m_gpu_paint_stroke_session
                 .persistent_hierarchy_authority_fallback_suppressed) {
            m_gpu_paint_stroke_session
                .persistent_hierarchy_authority_fallback_suppressed = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_preview_legacy_fallback_gate"
                    << " mesh_idx=" << mesh_idx
                    << " stroke_id="
                    << m_gpu_paint_stroke_session.stroke_id
                    << " result=suppressed"
                    << " reason=failed_authority_working_stroke"
                    << " hierarchy_failure_reason="
                    << gpu_paint_hierarchy_failure_reason_name(
                           m_gpu_paint_stroke_session
                               .persistent_hierarchy_failure_reason)
                    << " base_commit_revision="
                    << m_gpu_paint_stroke_session.base_commit_revision
                    << " authority_retained=1 model_mutated=0";
            });
        }
        m_last_mouse_click = mouse_position;
        m_gpu_paint_deferred_mouse_pending = false;
        finish_gpu_paint_drag_upstream_profile(profile, mesh_idx, false);
        result.handled = true;
        return result;
    }

    if (gpu_preview_support_reason != GpuPaintStrokeSupportReason::Supported) {
        if (m_gpu_paint_stroke_session.active) {
            // A scope change or a hit on another volume cannot switch the
            // current GPU transaction to CPU halfway through a gesture.
            m_last_mouse_click = mouse_position;
            m_gpu_paint_deferred_mouse_pending = false;
            finish_gpu_paint_drag_upstream_profile(profile, mesh_idx, false);
            result.handled = true;
            return result;
        }
        if (is_automatic_gpu_brush_failure(gpu_preview_support_reason)) {
            const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
            const bool pending = render && render->paged_store_residency &&
                render->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending;
            finish_gpu_paint_drag_upstream_profile(profile, mesh_idx, false);
            result.handled = queue_gpu_paint_brush_before_begin(mesh_idx, source_mesh,
                mouse_position, projected_mouse_positions, camera_pos, trafo_matrix,
                clp, new_state, !pending);
        }
        return result;
    }

    // The retired contour is outside the stroke's residency owner. Keep this
    // input queued until its final draw retires, instead of undercounting peak GPU memory.
    if (m_gpu_page_gap_session) m_gpu_page_gap_session->deactivate();
    if (m_gpu_page_fill_session) m_gpu_page_fill_session->cancel();
    const bool gap_retired = !m_gpu_page_gap_session ||
        m_gpu_page_gap_session->poll_retirement() == PageFill::ContourRetirement::Ready;
    const bool contour_retired = !m_gpu_page_fill_session ||
        m_gpu_page_fill_session->poll_contour_retirement() == PageFill::ContourRetirement::Ready;
    if (!gap_retired || !contour_retired) {
        finish_gpu_paint_drag_upstream_profile(profile, mesh_idx, false);
        const bool retained = queue_gpu_paint_brush_before_begin(mesh_idx, source_mesh,
            mouse_position, projected_mouse_positions, camera_pos, trafo_matrix,
            clp, new_state, false);
        if (!retained) {
            reject_gpu_paint_legacy_edit_gesture();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_begin result=rejected reason=contour_retirement_input_admission"
                    << " authority_retained=1 cpu_fallback=0";
            });
        }
        result.handled = true;
        return result;
    }

    const uint64_t begin_started_us = PaintProfiling::timestamp_us();
    const bool gpu_preview_ready = begin_gpu_paint_preview_stroke(
        mesh_idx, m_button_down, shift_down, true);
    const uint64_t begin_finished_us = PaintProfiling::timestamp_us();
    if (profile.enabled && begin_finished_us >= begin_started_us)
        profile.timing.begin_us += begin_finished_us - begin_started_us;

    if (gpu_preview_ready) {
        // The current working wire is a union of coverage for one target.
        // Keep that target stable through Up (including forced endpoint input).
        // Mixed paint/erase inside a gesture requires ordered multi-state work,
        // not a modifier change that invalidates an already accepted wire.
        if (!m_gpu_paint_stroke_session.cpu_replay_samples.empty())
            new_state = static_cast<EnforcerBlockerType>(
                m_gpu_paint_stroke_session.cpu_replay_samples.front().state_value);
        const bool hierarchy_authority =
            m_gpu_paint_stroke_session.resolved_path.rollout_stage ==
                GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
            m_gpu_paint_stroke_session.resolved_path.commit ==
                CommitBackend::StructuralStore;
        const auto projection = brush_projection(m_cursor_type, trafo_matrix);
        if (projected_mouse_positions.size() == 1) {
            const uint64_t cursor_sample_started_us =
                PaintProfiling::timestamp_us();
            const ProjectedMousePosition& first_position =
                projected_mouse_positions.front();
            const bool height = m_cursor_type == TriangleSelector::HEIGHT_RANGE;
            std::unique_ptr<TriangleSelector::Cursor> preview_cursor = height ?
                TriangleSelector::SinglePointCursor::cursor_factory(
                    float((trafo_matrix * first_position.mesh_hit.cast<double>()).z()),
                    camera_pos, m_cursor_height, trafo_matrix, clp) :
                TriangleSelector::SinglePointCursor::cursor_factory(
                    first_position.mesh_hit, projection.cursor_source(first_position.mesh_hit, camera_pos), m_cursor_radius,
                    m_cursor_type, trafo_matrix, clp);
            std::vector<int> candidate_chunks;
            std::vector<int> resolved_candidate_chunks;
            if (!hierarchy_authority) {
                const float radius_local = paint_bvh_query_radius_local(
                    trafo_matrix, m_cursor_radius);
                collect_candidate_chunks_for_sphere(
                    mesh_idx, first_position.mesh_hit, radius_local,
                    candidate_chunks);
            }

            const GpuPaintMeshResources* render_mesh =
                m_gpu_paint_resources != nullptr ?
                m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
            GpuPaintStrokeBrushSample sample;
            sample.clipping = clp;
            sample.overhang_angle = m_gpu_paint_stroke_session.overhang_angle;
            sample.mode = GpuPaintStrokeBrushMode::Sphere;
            sample.cursor_type = m_cursor_type;
            sample.p0 = first_position.mesh_hit;
            sample.dir = projection.direction(sample.p0, camera_pos);
            sample.radius = height ? m_cursor_height : m_cursor_radius;
            sample.facet_hint = static_cast<int>(first_position.facet_idx);
            if (!height && render_mesh != nullptr && gpu_paint_compute_facet_barycentric(
                    source_mesh, first_position.facet_idx,
                    first_position.mesh_hit, sample.hit_barycentric)) {
                sample.seed_cell_id =
                    gpu_paint_domain_mode_uses_implicit_source_facets(
                        render_mesh->domain_mode) ?
                    static_cast<int>(first_position.facet_idx) :
                    gpu_paint_map_seed_cell_id(
                        render_mesh->domain_facet_descs,
                        render_mesh->domain_cell_descs,
                        first_position.facet_idx, sample.hit_barycentric);
            }
            sample.state_value = static_cast<uint32_t>(new_state);
            const uint64_t cursor_sample_finished_us =
                PaintProfiling::timestamp_us();
            if (profile.enabled &&
                cursor_sample_finished_us >= cursor_sample_started_us)
                profile.timing.cursor_sample_us +=
                    cursor_sample_finished_us - cursor_sample_started_us;

            const uint64_t append_started_us = PaintProfiling::timestamp_us();
            const GpuPaintStrokeDispatchResult dispatch_result =
                append_gpu_paint_preview_sample(
                    mesh_idx, sample, *preview_cursor,
                    hierarchy_authority ? nullptr : &candidate_chunks,
                    hierarchy_authority ? nullptr : &resolved_candidate_chunks);
            const uint64_t append_finished_us = PaintProfiling::timestamp_us();
            if (dispatch_result.sample_accepted && gpu_paint_i1_opted_in() && sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
                const auto accepted_context = capture_gpu_paint_accepted_height_context(mesh_idx, source_mesh,
                    trafo_matrix, clp, GpuPaintAcceptedHeightOrigin::Direct);
                gpu_paint_i1_accepted(m_gpu_paint_stroke_session, sample, dispatch_result.sample_reused, &accepted_context);
            }
            if (profile.enabled && append_finished_us >= append_started_us) {
                profile.timing.append_us +=
                    append_finished_us - append_started_us;
                ++profile.timing.sample_count;
            }

            const bool dispatch_accepted = hierarchy_authority ?
                dispatch_result.sample_accepted : dispatch_result.preview_updated;
            if (dispatch_accepted) {
                if (!hierarchy_authority)
                    record_candidate_chunks(
                        mesh_idx, resolved_candidate_chunks, false);
                const uint64_t dirty_started_us = PaintProfiling::timestamp_us();
                if (dispatch_result.redraw_requested)
                    m_parent.set_as_dirty();
                if (hierarchy_authority &&
                    !dispatch_result.preview_updated)
                    request_gpu_paint_working_preview_progress();
                m_last_mouse_click = mouse_position;
                m_gpu_paint_deferred_mouse_pending = false;
                const uint64_t dirty_finished_us =
                    PaintProfiling::timestamp_us();
                if (profile.enabled && dirty_finished_us >= dirty_started_us)
                    profile.timing.dirty_us +=
                        dirty_finished_us - dirty_started_us;
                finish_gpu_paint_drag_upstream_profile(
                    profile, mesh_idx, dispatch_result.preview_updated);
                result.handled = true;
                return result;
            }
        } else {
            bool preview_failed = false;
            bool preview_applied = false;
            bool preview_visible_updated = false;
            bool redraw_requested = false;
            for (auto first_position_it = projected_mouse_positions.cbegin();
                 first_position_it != projected_mouse_positions.cend() - 1;
                 ++first_position_it) {
                const uint64_t cursor_sample_started_us =
                    PaintProfiling::timestamp_us();
                const auto second_position_it = first_position_it + 1;
                std::unique_ptr<TriangleSelector::Cursor> preview_cursor =
                    TriangleSelector::DoublePointCursor::cursor_factory(
                        first_position_it->mesh_hit,
                        second_position_it->mesh_hit, projection.cursor_source(first_position_it->mesh_hit, camera_pos),
                        m_cursor_radius, m_cursor_type, trafo_matrix, clp);
                std::vector<int> candidate_chunks;
                std::vector<int> resolved_candidate_chunks;
                if (!hierarchy_authority) {
                    const float radius_local = paint_bvh_query_radius_local(
                        trafo_matrix, m_cursor_radius);
                    collect_candidate_chunks_for_capsule(
                        mesh_idx, first_position_it->mesh_hit,
                        second_position_it->mesh_hit, radius_local,
                        candidate_chunks);
                }

                const GpuPaintMeshResources* render_mesh =
                    m_gpu_paint_resources != nullptr ?
                    m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
                GpuPaintStrokeBrushSample sample;
                sample.clipping = clp;
                sample.overhang_angle = m_gpu_paint_stroke_session.overhang_angle;
                sample.mode = GpuPaintStrokeBrushMode::Capsule;
                sample.cursor_type = m_cursor_type;
                sample.p0 = first_position_it->mesh_hit;
                sample.p1 = second_position_it->mesh_hit;
                sample.dir = projection.direction(sample.p0, camera_pos);
                sample.radius = m_cursor_radius;
                sample.facet_hint =
                    static_cast<int>(first_position_it->facet_idx);
                if (render_mesh != nullptr &&
                    gpu_paint_compute_facet_barycentric(
                        source_mesh, first_position_it->facet_idx,
                        first_position_it->mesh_hit,
                        sample.hit_barycentric)) {
                    sample.seed_cell_id =
                        gpu_paint_domain_mode_uses_implicit_source_facets(
                            render_mesh->domain_mode) ?
                        static_cast<int>(first_position_it->facet_idx) :
                        gpu_paint_map_seed_cell_id(
                            render_mesh->domain_facet_descs,
                            render_mesh->domain_cell_descs,
                            first_position_it->facet_idx,
                            sample.hit_barycentric);
                }
                sample.state_value = static_cast<uint32_t>(new_state);

                const uint64_t cursor_sample_finished_us =
                    PaintProfiling::timestamp_us();
                if (profile.enabled &&
                    cursor_sample_finished_us >= cursor_sample_started_us)
                    profile.timing.cursor_sample_us +=
                        cursor_sample_finished_us - cursor_sample_started_us;

                const uint64_t append_started_us =
                    PaintProfiling::timestamp_us();
                const GpuPaintStrokeDispatchResult dispatch_result =
                    append_gpu_paint_preview_sample(
                        mesh_idx, sample, *preview_cursor,
                        hierarchy_authority ? nullptr : &candidate_chunks,
                        hierarchy_authority ? nullptr :
                            &resolved_candidate_chunks,
                        hierarchy_authority &&
                            second_position_it + 1 !=
                                projected_mouse_positions.cend());
                const uint64_t append_finished_us =
                    PaintProfiling::timestamp_us();
                if (dispatch_result.sample_accepted && gpu_paint_i1_opted_in() && sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
                    const auto accepted_context = capture_gpu_paint_accepted_height_context(mesh_idx, source_mesh,
                        trafo_matrix, clp, GpuPaintAcceptedHeightOrigin::Direct);
                    gpu_paint_i1_accepted(m_gpu_paint_stroke_session, sample, dispatch_result.sample_reused, &accepted_context);
                }
                if (profile.enabled && append_finished_us >= append_started_us) {
                    profile.timing.append_us +=
                        append_finished_us - append_started_us;
                    ++profile.timing.sample_count;
                }

                const bool dispatch_accepted = hierarchy_authority ?
                    dispatch_result.sample_accepted :
                    dispatch_result.preview_updated;
                if (!dispatch_accepted) {
                    preview_failed = true;
                    break;
                }
                if (!hierarchy_authority)
                    record_candidate_chunks(
                        mesh_idx, resolved_candidate_chunks, false);
                preview_applied = true;
                preview_visible_updated |= dispatch_result.preview_updated;
                redraw_requested |= dispatch_result.redraw_requested;
            }

            if (preview_applied && !preview_failed) {
                const uint64_t dirty_started_us = PaintProfiling::timestamp_us();
                if (redraw_requested)
                    m_parent.set_as_dirty();
                if (hierarchy_authority && !preview_visible_updated)
                    request_gpu_paint_working_preview_progress();
                m_last_mouse_click = mouse_position;
                m_gpu_paint_deferred_mouse_pending = false;
                const uint64_t dirty_finished_us =
                    PaintProfiling::timestamp_us();
                if (profile.enabled && dirty_finished_us >= dirty_started_us)
                    profile.timing.dirty_us +=
                        dirty_finished_us - dirty_started_us;
                finish_gpu_paint_drag_upstream_profile(
                    profile, mesh_idx, preview_visible_updated);
                result.handled = true;
                return result;
            }
        }
    }

    finish_gpu_paint_drag_upstream_profile(profile, mesh_idx, false);
    const bool retain_published_authority = m_gpu_paint_stroke_session.active;
    if (retain_published_authority) {
        // The first rejected sample may be the event that discovers the
        // terminal failure, so cover it here as well as the fast latch at the
        // beginning of later drag events. Do not cancel the session: LeftUp
        // owns rollback and can then prove that no Model/undo publication took
        // place.
        m_gpu_paint_stroke_session
            .persistent_hierarchy_authority_fallback_suppressed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_preview_legacy_fallback_gate"
                << " mesh_idx=" << mesh_idx
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " result=suppressed"
                << " reason=authority_dispatch_rejected"
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(
                       m_gpu_paint_stroke_session
                           .persistent_hierarchy_failure_reason)
                << " base_commit_revision="
                << m_gpu_paint_stroke_session.base_commit_revision
                << " authority_retained=1 model_mutated=0";
        });
        m_last_mouse_click = mouse_position;
        m_gpu_paint_deferred_mouse_pending = false;
        result.handled = true;
        return result;
    }
    if (!gpu_preview_ready && !m_gpu_paint_stroke_session.active) {
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        const bool pending = render && render->paged_store_residency &&
            render->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending;
        result.handled = queue_gpu_paint_brush_before_begin(mesh_idx, source_mesh,
            mouse_position, projected_mouse_positions, camera_pos, trafo_matrix,
            clp, new_state, !pending);
        return result;
    }
    if (m_gpu_paint_stroke_session.active) {
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
    }
    return result;
}

} // namespace Slic3r::GUI
