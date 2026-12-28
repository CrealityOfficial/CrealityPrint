#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/Hooks.hpp"
#endif
#include "../GLCompatState.hpp"
#include "GLGizmoPainterBase.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/QueuedInputPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Geometry/BrushVisibility.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoSeam.hpp"
#include "slic3r/GUI/AnalyticsDataUploadManager.hpp"

#include <glad/gl.h>

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/TestHelper.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/EntryPreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <new>
#include <limits>
#include <optional>
#include <imgui/imgui_internal.h>

namespace Slic3r::GUI {

std::shared_ptr<GLModel> GLGizmoPainterBase::s_sphere = nullptr;

std::vector<ColorRGBA> TriangleSelectorGUI::gpu_paint_palette() const
{
    return { GLVolume::NEUTRAL_COLOR };
}

GLGizmoPainterBase::GLGizmoPainterBase(GLCanvas3D& parent, const std::string& icon_filename, unsigned int sprite_id)
    : GLGizmoBase(parent, icon_filename, sprite_id)
{
    m_height_range_input_all_size.setZero();
    m_vertical_only = false;
    m_horizontal_only = false;
    m_gpu_paint_config.gpu_first_enabled = true;
    m_gpu_paint_stroke_config.gpu_stroke_enabled = true;
    // P4-W4 samples the strict process-level rollout stage once per gizmo
    // lifetime. The resolved path is still copied at LeftDown, so neither an
    // environment change nor later UI mutation can switch a live stroke.
}

GLGizmoPainterBase::~GLGizmoPainterBase()
{
    // Follow the canvas's existing GL teardown contract for selector/program/
    // GLModel owners. An uninitialized canvas can have no context or GL names.
    m_parent.make_current_for_postinit();
    if (m_gpu_page_gap_session) m_gpu_page_gap_session->release();
    if (m_gpu_page_fill_session) m_gpu_page_fill_session->release();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    PageHoverTest::release(this);
#endif

    finish_gpu_paint_conversion();
    gpu_paint_finish_compact_transfer(m_parent, true);
    gpu_paint_finish_compact_transfer(m_parent, false);
    reset_gpu_paint_finalization();
    m_gpu_paint_finalization_lifetime.reset();
    cancel_gpu_paint_preview_stroke();
    release_gpu_paint_stroke_resources();
    release_gpu_paint_mesh_resources();
    m_triangle_selectors.clear();
    if (s_sphere != nullptr)
        s_sphere.reset();
}

Transform3d GLGizmoPainterBase::get_painter_volume_transform(const Selection& selection,
                                                             const ModelObject& object,
                                                             const ModelVolume& volume) const
{
    const int instance_idx = selection.get_instance_idx();
    const ModelInstance* instance = object.instances[instance_idx];
    if (m_parent.get_canvas_type() != GLCanvas3D::CanvasAssembleView)
        return instance->get_transformation().get_matrix() * volume.get_matrix();

    int volume_idx = -1;
    for (size_t i = 0; i < object.volumes.size(); ++i) {
        if (object.volumes[i] == &volume) {
            volume_idx = static_cast<int>(i);
            break;
        }
    }

    const int object_idx = selection.get_object_idx();
    if (object_idx >= 0 && volume_idx >= 0) {
        if (const GLVolume* gl_volume = selection.get_volume(
                static_cast<unsigned int>(object_idx), static_cast<unsigned int>(volume_idx),
                static_cast<unsigned int>(instance_idx)); gl_volume != nullptr)
            return gl_volume->world_matrix();
    }

    Transform3d transform = instance->get_assemble_transformation().get_matrix() *
                            volume.get_assemble_transformation().get_matrix();
    transform.translate(volume.get_assemble_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
                        instance->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
    return transform;
}

Transform3d GLGizmoPainterBase::get_painter_volume_transform_no_offset(const Selection& selection,
                                                                       const ModelObject& object,
                                                                       const ModelVolume& volume) const
{
    const int instance_idx = selection.get_instance_idx();
    const ModelInstance* instance = object.instances[instance_idx];
    if (m_parent.get_canvas_type() != GLCanvas3D::CanvasAssembleView)
        return instance->get_transformation().get_matrix_no_offset() * volume.get_matrix_no_offset();

    int volume_idx = -1;
    for (size_t i = 0; i < object.volumes.size(); ++i) {
        if (object.volumes[i] == &volume) {
            volume_idx = static_cast<int>(i);
            break;
        }
    }

    const int object_idx = selection.get_object_idx();
    if (object_idx >= 0 && volume_idx >= 0) {
        if (const GLVolume* gl_volume = selection.get_volume(
                static_cast<unsigned int>(object_idx), static_cast<unsigned int>(volume_idx),
                static_cast<unsigned int>(instance_idx)); gl_volume != nullptr)
            return gl_volume->get_instance_transformation().get_matrix_no_offset() *
                   gl_volume->get_volume_transformation().get_matrix_no_offset();
    }

    return instance->get_assemble_transformation().get_matrix_no_offset() *
           volume.get_assemble_transformation().get_matrix_no_offset();
}

void GLGizmoPainterBase::data_changed(bool is_serializing)
{
    invalidate_raycast_cache();
    if (m_state != On)
        return;

    const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const Selection &  selection = m_parent.get_selection();
    if (m_gpu_paint_visibility_notice && (!mo || mo->id() != m_old_mo_id || is_serializing ||
        !selection.is_from_single_instance() || selection.get_instance_idx() != m_gpu_paint_visibility_instance))
        dismiss_gpu_paint_visibility_issue();
    if (mo && selection.is_from_single_instance()
     && (m_schedule_update || mo->id() != m_old_mo_id || mo->volumes.size() != m_old_volumes_size))
    {
        // Model reload can destroy selectors with retained fill SSBOs. Keep
        // Undo/Redo's serialization intent until this owner can run with GL.
        const bool pending_serialization =
            is_serializing || m_gpu_paint_context_retry_serializing;
        if (!m_parent.make_current_for_postinit()) {
            m_gpu_paint_context_retry_serializing = pending_serialization;
            m_schedule_update = true;
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            return;
        }
        is_serializing = pending_serialization;
        m_gpu_paint_context_retry_serializing = false;
        const bool history_retry_was_pending =
            m_gpu_paint_history_reconcile_retry_pending;
        bool new_history_navigation = is_serializing;
        if (is_serializing) {
            const size_t serialization_snapshot_time =
                wxGetApp().plater()->get_active_snapshot_time();
            const int8_t serialization_direction =
                m_gpu_paint_history_snapshot_time_valid &&
                        serialization_snapshot_time <
                            m_gpu_paint_history_snapshot_time ? -1 :
                m_gpu_paint_history_snapshot_time_valid &&
                        serialization_snapshot_time >
                            m_gpu_paint_history_snapshot_time ? 1 : 0;
            const Model* history_model = mo->get_model();
            const bool duplicate_history_transition =
                history_retry_was_pending &&
                m_gpu_paint_history_reconcile_progress.transition_valid &&
                m_gpu_paint_history_reconcile_progress.source_snapshot_time ==
                    m_gpu_paint_history_snapshot_time &&
                m_gpu_paint_history_reconcile_progress
                        .observed_snapshot_time ==
                    serialization_snapshot_time &&
                m_gpu_paint_history_reconcile_progress.direction ==
                    serialization_direction &&
                history_model != nullptr &&
                m_gpu_paint_history_reconcile_progress.project_identity ==
                    history_model->id().id &&
                m_gpu_paint_history_reconcile_progress.object_id ==
                    mo->id().id;
            new_history_navigation = !duplicate_history_transition;
            // Undo/Redo has already installed a different Model snapshot.
            // Never let a candidate prepared for the superseded Store publish
            // through update_from_model_object() before history reconciliation
            // observes that snapshot. Running workers are only asked to
            // cancel; their State remains pollable until the keyed lane is
            // actually released.
            for (GpuPaintStrokeMeshResources& stroke :
                 m_gpu_paint_stroke_resources) {
                stroke.hierarchy_compatibility_pending.reset();
                stroke.hierarchy_compatibility_auto_publish_suppressed = false;
                if (stroke.hierarchy_compatibility_history_materialization
                        .valid()) {
                    GpuPaintHierarchyCompatibilityMaterializationSnapshot
                        history_observation;
                    const GpuPaintHierarchyCompatibilityPrewarmStatus
                        history_status =
                            gpu_paint_poll_hierarchy_compatibility_materialization(
                                stroke
                                    .hierarchy_compatibility_history_materialization,
                                history_observation);
                    if (duplicate_history_transition) {
                        // This callback names the exact request already owned
                        // by the detached history worker. Preserve all request
                        // metadata (including the one-shot learned-budget bit)
                        // so reconcile can poll or consume this generation.
                        if (history_status ==
                            GpuPaintHierarchyCompatibilityPrewarmStatus::Running)
                            m_gpu_paint_history_reconcile_retry_pending = true;
                    } else if (history_status ==
                        GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                        stroke.hierarchy_compatibility_history_materialization
                            .request_cancel();
                        m_gpu_paint_history_reconcile_retry_pending = true;
                    } else {
                        stroke.hierarchy_compatibility_history_materialization
                            .reset();
                    }
                    if (!duplicate_history_transition) {
                        if (history_status !=
                            GpuPaintHierarchyCompatibilityPrewarmStatus::Running)
                            stroke.hierarchy_compatibility_history_store.reset();
                        stroke.hierarchy_compatibility_history_annotation_timestamp = 0u;
                        stroke.hierarchy_compatibility_history_annotation_token = 0u;
                        stroke.hierarchy_compatibility_history_next_position = 0u;
                        stroke.hierarchy_compatibility_history_inflight_position =
                            std::numeric_limits<uint8_t>::max();
                        stroke.hierarchy_compatibility_history_budget_retry_used =
                            false;
                    }
                }
                if (!stroke.hierarchy_compatibility_materialization.valid())
                    continue;
                GpuPaintHierarchyCompatibilityMaterializationSnapshot
                    observation;
                const GpuPaintHierarchyCompatibilityPrewarmStatus status =
                    gpu_paint_poll_hierarchy_compatibility_materialization(
                        stroke.hierarchy_compatibility_materialization,
                        observation);
                if (status ==
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                    stroke.hierarchy_compatibility_materialization
                        .request_cancel();
                    m_gpu_paint_history_reconcile_retry_pending = true;
                } else {
                    stroke.hierarchy_compatibility_materialization.reset();
                }
            }
        }
        // Page-native history consumes the application cursor
        // before update_from_model_object() rebuilds every TriangleSelector.
        // A pending renderer residency is handled by the scheduled heartbeat.
        const bool page_history_navigation_handled =
            (is_serializing || history_retry_was_pending ||
             m_gpu_paint_history_reconcile_progress.terminal_proof_rejected) &&
            try_reconcile_gpu_paint_page_history_navigation();
        //BBS: add logic to distinguish the first_time_update and later_update
        // Each new Undo/Redo notification must deserialize the latest Model
        // snapshot even if an older retry is still waiting for cancellation.
        // Owner-thread retry callbacks use is_serializing=false and therefore
        // continue to skip this expensive work after the newest snapshot has
        // already been loaded once.
        if (!page_history_navigation_handled &&
            (is_serializing || !history_retry_was_pending)) {
            m_gpu_paint_entry_max_states.clear();
            m_seed_fill_last_mesh_id = -1;
            m_cpu_paint_stream_parts = 0;
            if (!gpu_paint_acceleration_enabled() && !cpu_paint_entry_admitted(*mo, false, &m_cpu_paint_stream_parts)) {
                abort_gpu_paint_entry(true);
                return;
            }
            try {
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                if (PageHoverTest::fail_cpu_selector_allocation)
                    throw std::bad_alloc();
#endif
                update_from_model_object(!m_schedule_update);
            } catch (const std::bad_alloc&) {
                // Never expose a partially constructed selector to the editor.
                abort_gpu_paint_entry(true);
                return;
            }
            // Preserve the rejection callback generation; resource rebuild
            // would retire it and clear the entry-abort flag.
            if (m_gpu_paint_entry_abort_pending) return;
            if (m_cpu_paint_stream_parts && m_triangle_selectors.size() != m_cpu_paint_stream_parts) {
                abort_gpu_paint_entry(true);
                return;
            }
            if (m_gpu_paint_entry_transaction && !m_gpu_paint_entry_conversion_active)
                finish_gpu_paint_entry_transaction(true);
        }
        // Page navigation retains exact immutable history. Other Model
        // changes rebuild painting resources from the restored annotation
        // and invalidate any private work from the preceding geometry.
        const bool history_reconciled =
            page_history_navigation_handled ||
            reconcile_gpu_paint_history_after_model_reload(
                new_history_navigation);
        if (!history_reconciled) {
            update_gpu_paint_conversion(1u, 4u, _L("Preparing painting geometry..."));
            rebuild_paint_bvh();
            update_gpu_paint_conversion(2u, 4u, _L("Preparing GPU painting data..."));
            rebuild_gpu_paint_mesh_resources();
            // A history snapshot already carries the exact legacy paint.
            // Leave it sliceable until another edit needs GPU authority.
            rebuild_gpu_paint_stroke_resources(is_serializing);
            // The retained cursor belonged to the discarded Store history.
            // Rebase it to the Model snapshot from which the new resources
            // were just built, so a later Undo/Redo cannot inherit direction.
            m_gpu_paint_history_paint_snapshot_volumes.clear();
            m_gpu_paint_history_reconcile_progress = {};
            m_gpu_paint_history_snapshot_time =
                wxGetApp().plater()->get_active_snapshot_time();
            m_gpu_paint_history_snapshot_time_valid = true;
            restore_gpu_paint_legacy_conversion_history_directions();
        }

        size_t total_source_facets = 0;
        size_t total_chunks = 0;
        for (const ModelVolume* mv : mo->volumes) {
            if (! mv->is_model_part())
                continue;

            total_source_facets += mv->mesh().facets_count();
        }

        if (m_paint_bvh != nullptr) {
            for (const MeshChunkTree& tree : m_paint_bvh->trees())
                total_chunks += tree.chunks().size();
        }

        if (m_gpu_paint_config.gpu_first_enabled && total_source_facets <= 2000000 && total_chunks <= 8192) {
            for (auto& selector : m_triangle_selectors) {
                if (selector == nullptr || selector->has_deferred_state() || selector->source_geometry_deferred())
                    continue;

                selector->request_update_render_data(true);
                selector->ensure_render_data_ready_for_cpu_fallback();
            }
        }

        m_old_mo_id = mo->id();
        m_old_volumes_size = mo->volumes.size();
        // A cancelled detached producer releases its lane asynchronously.
        // Keep the normal update_data/render heartbeat alive until History
        // clears this flag after a successful owner-thread retry.
        m_schedule_update =
            m_gpu_paint_history_reconcile_retry_pending;
        if (m_schedule_update) {
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
        }
        m_gpu_paint_resources_dirty = false;
        if (m_gpu_paint_entry_conversion_active)
            // The normal conversion wakeup starts any deferred native import
            // after this serialization callback has returned.
            advance_gpu_paint_conversion(!is_serializing);
    }
}

GLGizmoPainterBase::ClippingPlaneDataWrapper GLGizmoPainterBase::get_clipping_plane_data() const
{
    ClippingPlaneDataWrapper clp_data_out{{0.f, 0.f, 1.f, FLT_MAX}, {-FLT_MAX, FLT_MAX}};
    // Take care of the clipping plane. The normal of the clipping plane is
    // saved with opposite sign than we need to pass to OpenGL (FIXME)
    if (bool clipping_plane_active = m_c->object_clipper()->get_position() != 0.; clipping_plane_active) {
        const ClippingPlane *clp = m_c->object_clipper()->get_clipping_plane();
        for (size_t i = 0; i < 3; ++i)
            clp_data_out.clp_dataf[i] = -1.f * float(clp->get_data()[i]);
        clp_data_out.clp_dataf[3] = float(clp->get_data()[3]);
    }

    // z_range is calculated in the same way as in GLCanvas3D::_render_objects(GLVolumeCollection::ERenderType type)
    if (m_c->get_canvas()->get_use_clipping_planes()) {
        const std::array<ClippingPlane, 2> &clps = m_c->get_canvas()->get_clipping_planes();
        clp_data_out.z_range                     = {float(-clps[0].get_data()[3]), float(clps[1].get_data()[3])};
    }

    return clp_data_out;
}

void GLGizmoPainterBase::render_triangles(const Selection& selection) const
{
    auto* shader = wxGetApp().get_shader("gouraud");
    if (! shader)
        return;
    shader->start_using();
    shader->set_uniform("slope.actived", false);
    shader->set_uniform("print_volume.type", 0);
    shader->set_uniform("clipping_plane", this->get_clipping_plane_data().clp_dataf);
    ScopeGuard guard([shader]() { if (shader) shader->stop_using(); });

    const ModelObject *mo      = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (mo == nullptr)
        return;
    int                mesh_id = -1;
    for (const ModelVolume* mv : mo->volumes) {
        if (! mv->is_model_part())
            continue;

        ++mesh_id;
        
        const Transform3d trafo_matrix = get_painter_volume_transform(selection, *mo, *mv);

        bool is_left_handed = trafo_matrix.matrix().determinant() < 0.;
        if (is_left_handed)
            glsafe(::glFrontFace(GL_CW));

        const Camera& camera = wxGetApp().plater()->get_camera();
        const Transform3d& view_matrix = camera.get_view_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * trafo_matrix);
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * trafo_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);

        // For printers with multiple extruders, it is necessary to pass trafo_matrix
        // to the shader input variable print_box.volume_world_matrix before
        // rendering the painted triangles. When this matrix is not set, the
        // wrong transformation matrix is used for "Clipping of view".
        shader->set_uniform("volume_world_matrix", trafo_matrix);

        render_selector_mesh(mesh_id, trafo_matrix);
        if (is_left_handed)
            glsafe(::glFrontFace(GL_CCW));
    }
}

void GLGizmoPainterBase::render_cursor()
{
    render_gpu_paint_visibility_marker();
    // First check that the mouse pointer is on an object.
    const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;

	if (mo == nullptr)
	{
		return;
	}

    const Selection& selection = m_parent.get_selection();
    const Camera& camera = wxGetApp().plater()->get_camera();

    // Precalculate transformations of individual meshes.
    std::vector<Transform3d> trafo_matrices;
    for (const ModelVolume* mv : mo->volumes) {
        if (mv->is_model_part())
        {
            trafo_matrices.emplace_back(get_painter_volume_transform(selection, *mo, *mv));
        }
    }
    
    const Vec2d mouse = m_parent.get_local_mouse_position();
    const bool height_range = m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::HEIGHT_RANGE;
    if (!height_range)
        m_is_cursor_in_imgui = false;
    if (height_range && m_show_height_range_by_imgui && m_rr.mesh_id >= 0 && gpu_height_range_available(true)) {
        // Admit the existing editor rectangle before raycasting off the model.
        // Otherwise the editor would vanish while the pointer approaches it.
        if (mouse.x() >= m_height_start_pos[0] && mouse.y() >= m_height_start_pos[1] &&
            mouse.x() <= m_height_start_pos[0] + m_height_range_input_all_size[0] &&
            mouse.y() <= m_height_start_pos[1] + m_height_range_input_all_size[1])
            m_is_cursor_in_imgui = true;
    }
    if (is_mouse_hit_in_imgui(mouse)) {
        invalidate_raycast_cache();
        m_rr.mesh_id = -1;
        return;
    }
    if (!m_is_cursor_in_imgui) {
        // Match the point used for axis-constrained strokes, keeping UI hit testing at the real pointer.
        const bool circle = m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CIRCLE;
        update_raycast_cache(circle ? m_gpu_paint_brush_input_constraint.project(mouse) : mouse, camera, trafo_matrices);
    } else {
        invalidate_raycast_cache();
        m_rr.mouse_position = mouse;
    }
    if (m_rr.mesh_id < 0 || size_t(m_rr.mesh_id) >= trafo_matrices.size()) {
        m_is_cursor_in_imgui = false;
        m_x_for_height_input = -1;
        return;
    }

    if (m_tool_type == ToolType::BRUSH) {
        if (m_cursor_type == TriangleSelector::SPHERE)
            render_cursor_sphere(trafo_matrices[m_rr.mesh_id]);
        else if (m_cursor_type == TriangleSelector::CIRCLE) {
            const Vec3d world_hit = trafo_matrices[m_rr.mesh_id] * m_rr.hit.cast<double>();
            render_cursor_circle(world_hit);
            // Indicate a back-facing seed before the press. Never change the
            // tool or the selection in response to hover.
            if (gpu_paint_acceleration_enabled() && !wants_busy_cursor() && ImGui::GetCurrentContext()) {
                int mesh_idx = 0;
                for (const auto* volume : mo->volumes) {
                    if (!volume->is_model_part() || mesh_idx++ != m_rr.mesh_id)
                        continue;
                    const auto& its = volume->mesh().its;
                    if (m_rr.facet >= its.indices.size())
                        break;
                    const auto& transform = trafo_matrices[m_rr.mesh_id];
                    const Vec3f normal = gpu_paint_seed_normal(its_triangle_vertices(its, m_rr.facet), transform.linear(),
                                                               transform.linear().determinant() < 0.);
                    Vec3d ray = camera.get_dir_forward();
                    if (camera.get_type() != Camera::EType::Ortho)
                        ray = (world_hit - camera.get_position()).normalized();
                    if (gpu_paint_seed_visibility(normal, ray.cast<float>()) == GpuPaintSeedVisibility::BackOrGrazing) {
                        const float scale = std::max(1.f, m_parent.get_scale());
                        const ImVec2 center(float(m_rr.mouse_position.x()), float(m_rr.mouse_position.y()));
                        const float r = 7.f * scale;
                        auto* draw = ImGui::GetBackgroundDrawList();
                        draw->AddCircleFilled(center, r + scale, IM_COL32(25, 25, 25, 215));
                        draw->AddCircle(center, r, IM_COL32(255, 200, 50, 255), 24, 2.f * scale);
                        draw->AddLine(ImVec2(center.x - .7f * r, center.y + .7f * r), ImVec2(center.x + .7f * r, center.y - .7f * r),
                                      IM_COL32(255, 200, 50, 255), 2.f * scale);
                    }
                    break;
                }
            }
        }
        else if (m_cursor_type == TriangleSelector::HEIGHT_RANGE)
            render_cursor_height_range(trafo_matrices[m_rr.mesh_id]);
    }
}

void GLGizmoPainterBase::render_cursor_circle(const Vec3d& world_hit)
{
    const Camera& camera = wxGetApp().plater()->get_camera();
    const auto& [viewport_x, viewport_y, viewport_width, viewport_height] = camera.get_viewport();
    if (viewport_width <= 0 || viewport_height <= 0)
        return;

    // The scene viewport extends beneath the right sidebar. Convert from
    // canvas mouse pixels to clip space using that viewport's full size.
    const Vec2d& mouse = m_rr.mouse_position;
    const double mouse_gl_y = m_parent.get_canvas_size().get_height() - mouse.y();
    // Zoom is calibrated at the camera target. Project the world-space brush
    // radius at the actual hit depth instead (clip.w is 1 in orthographic view).
    const auto& projection = camera.get_projection_matrix().matrix();
    const Vec4d clip = projection * (camera.get_view_matrix() * world_hit).homogeneous();
    if (!clip.allFinite() || clip.w() <= 0.0)
        return;
    const double radius = m_cursor_radius * std::abs(projection(1, 1)) * (0.5 * viewport_height) / clip.w();
    if (!std::isfinite(radius) || radius <= 0.0)
        return;

    Transform3d circle_transform = Transform3d::Identity();
    circle_transform.translate(Vec3d(2.0 * (mouse.x() - viewport_x) / viewport_width - 1.0,
                                    2.0 * (mouse_gl_y - viewport_y) / viewport_height - 1.0, 0.0));
    circle_transform.scale(Vec3d(2.0 * radius / viewport_width, 2.0 * radius / viewport_height, 1.0));

    glsafe(::glLineWidth(1.5f));
    glsafe(::glDisable(GL_DEPTH_TEST));
#if ENABLE_RENDERDOC_CAPTURE
#else
    glsafe(gl_compat_push_attrib(GL_ENABLE_BIT));
    if (!gl_uses_core_profile()) glsafe(::glLineStipple(4, 0xAAAA));
    if (!gl_uses_core_profile()) glsafe(::glEnable(GL_LINE_STIPPLE));
#endif // ENABLE_RENDERDOC_CAPTURE

    if (!m_circle.is_initialized()) {
        GLModel::Geometry init_data;
        if (gl_uses_core_profile()) {
            // Keep cached geometry in unit-circle space, like the compatibility path.
            static constexpr unsigned int dashes = 32u;
            init_data.format = {GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P2};
            init_data.reserve_vertices(dashes * 2u); init_data.reserve_indices(dashes * 2u);
            for (unsigned int i = 0; i < dashes * 2u; ++i) {
                const double angle = (double(i / 2u) + (i % 2u ? 0.5 : 0.0)) * 2.0 * PI / dashes;
                init_data.add_vertex(Vec2f(std::cos(angle), -std::sin(angle)));
                init_data.add_index(i);
            }
        } else {
        static const unsigned int StepsCount = 32;
        static const float StepSize = 2.0f * float(PI) / float(StepsCount);
        init_data.format = { GLModel::Geometry::EPrimitiveType::LineLoop, GLModel::Geometry::EVertexLayout::P2 };
        init_data.reserve_vertices(StepsCount);
        init_data.reserve_indices(StepsCount);

        for (unsigned int i = 0; i < StepsCount; ++i) {
            const float angle = i * StepSize;
            init_data.add_vertex(Vec2f(std::cos(angle), -std::sin(angle)));
            init_data.add_index(i);
        }

        }

        m_circle.init_from(std::move(init_data));
    }

    // BBS
    ColorRGBA render_color = this->get_cursor_hover_color();
    if (m_button_down == Button::Left)
        render_color = this->get_cursor_sphere_left_button_color();
    else if (m_button_down == Button::Right)
        render_color = this->get_cursor_sphere_right_button_color();

    m_circle.set_color(render_color);

    GLShaderProgram* shader = GUI::wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        shader->set_uniform("view_model_matrix", circle_transform);
        shader->set_uniform("projection_matrix", Transform3d::Identity());
        m_circle.render();
        shader->stop_using();
    }

#if ENABLE_RENDERDOC_CAPTURE
#else
    glsafe(gl_compat_pop_attrib());
#endif // ENABLE_RENDERDOC_CAPTURE

    glsafe(::glEnable(GL_DEPTH_TEST));
}


void GLGizmoPainterBase::render_cursor_sphere(const Transform3d& trafo) const
{
    if (s_sphere == nullptr) {
        s_sphere = std::make_shared<GLModel>();
        s_sphere->init_from(its_make_sphere(1.0, double(PI) / 12.0));
    }

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    const Transform3d complete_scaling_matrix_inverse = Geometry::Transformation(trafo).get_scaling_factor_matrix().inverse();

    // BBS
    ColorRGBA render_color = this->get_cursor_hover_color();
    if (m_button_down == Button::Left)
        render_color = this->get_cursor_sphere_left_button_color();
    else if (m_button_down == Button::Right)
        render_color = this->get_cursor_sphere_right_button_color();

    shader->start_using();

    const Camera& camera = wxGetApp().plater()->get_camera();
    Transform3d view_model_matrix = camera.get_view_matrix() * trafo *
        Geometry::assemble_transform(m_rr.hit.cast<double>()) * complete_scaling_matrix_inverse *
        Geometry::assemble_transform(Vec3d::Zero(), Vec3d::Zero(), m_cursor_radius * Vec3d::Ones());

    shader->set_uniform("view_model_matrix", view_model_matrix);
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    const bool is_left_handed = Geometry::Transformation(view_model_matrix).is_left_handed();
    if (is_left_handed)
        glsafe(::glFrontFace(GL_CW));

    assert(s_sphere != nullptr);
    s_sphere->set_color(render_color);
    s_sphere->render();

    if (is_left_handed)
        glsafe(::glFrontFace(GL_CCW));

    shader->stop_using();
}

// BBS
void GLGizmoPainterBase::render_cursor_height_range(const Transform3d& trafo) const
{
    if (gpu_height_range_available(true)) {
        const auto box = bounding_box();
        const Vec3d world = trafo * m_rr.hit.cast<double>();
        if (!m_is_cursor_in_imgui) {
            m_cursor_z = std::clamp(float(world.z()), float(box.min.z()), float(box.max.z()));
            m_height_start_z_in_imgui = m_cursor_z;
            // Project an anchor instead of finding it by slicing every mesh.
            const Camera& camera = wxGetApp().plater()->get_camera();
            // The editor stays at the projected left edge of the height plane,
            // independent of horizontal pointer motion. Four bbox projections
            // replace the former contour-vertex scan.
            m_height_start_pos = _3d_to_mouse(Vec3d(box.min.x(), box.min.y(), m_cursor_z), camera);
            for (int corner = 1; corner < 4; ++corner) {
                const Vec2i32 screen = _3d_to_mouse(Vec3d(
                    (corner & 1) ? box.max.x() : box.min.x(),
                    (corner & 2) ? box.max.y() : box.min.y(), m_cursor_z), camera);
                if (screen.x() < m_height_start_pos.x())
                    m_height_start_pos = screen;
            }
            if (m_lock_x_for_height_bottom) {
                if (m_x_for_height_input == -1)
                    m_x_for_height_input = m_rr.mouse_position.x();
                m_height_start_pos[0] = int(m_x_for_height_input);
                m_height_start_pos[1] = int(m_rr.mouse_position.y());
            } else {
                m_height_start_pos[0] -= 10;
            }
            m_height_start_pos[1] -= 10;
            const auto viewport = camera.get_viewport();
            for (int axis = 0; axis < 2; ++axis)
                m_height_start_pos[axis] = std::clamp(m_height_start_pos[axis], 0,
                    std::max(0, int(viewport[axis + 2] - m_height_range_input_all_size[axis])));
        }
        m_gpu_height_preview_active = true;
        if (m_show_height_range_by_imgui)
            render_height_range_by_imgui(trafo);
        m_gpu_height_preview_active = m_rr.mesh_id >= 0;
        return;
    }
    GLShaderProgram *shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    shader->start_using();

    const BoundingBoxf3 box = bounding_box();
    Vec3d hit_world = trafo * Vec3d(m_rr.hit(0), m_rr.hit(1), m_rr.hit(2));
    float max_z = (float)box.max.z();
    float min_z = (float)box.min.z();
    if (m_is_cursor_in_imgui == false) {
        m_cursor_z                = std::clamp((float) hit_world.z(), min_z, max_z);
        m_height_start_z_in_imgui = m_cursor_z;
    }

    //float cursor_z = std::clamp((float)hit_world.z(), min_z, max_z);
    std::array<float, 2> zs = {m_cursor_z, std::clamp(m_cursor_z + m_cursor_height, min_z, max_z)};

    const Selection& selection = m_parent.get_selection();
    const ModelObject* model_object = wxGetApp().model().objects[selection.get_object_idx()];

    int volumes_count = model_object->volumes.size();
    if (m_cut_contours.size() != volumes_count * 2) {
        m_cut_contours.resize(volumes_count * 2);
    }
    m_volumes_index = 0;
    for (const ModelVolume* mv : model_object->volumes) {
        if (mv->type() != ModelVolumeType::MODEL_PART)
            continue;
        TriangleMesh vol_mesh = mv->mesh();
        vol_mesh.transform(get_painter_volume_transform(selection, *model_object, *mv));

        for (int i = 0; i < zs.size(); i++) {
            update_contours(m_volumes_index, vol_mesh, zs[i], max_z, min_z, m_is_cursor_in_imgui ? false : (i == 0 ? true : false));

            const Camera& camera = wxGetApp().plater()->get_camera();
            Transform3d view_model_matrix = camera.get_view_matrix()  * Geometry::assemble_transform(m_cut_contours[m_volumes_index].shift);

            shader->set_uniform("view_model_matrix", view_model_matrix);
            shader->set_uniform("projection_matrix", camera.get_projection_matrix());
            glsafe(::glLineWidth(2.0f));
            m_cut_contours[m_volumes_index].contours.render();
            m_volumes_index++;
        }

    }

    shader->stop_using();

    if (m_show_height_range_by_imgui) {
        render_height_range_by_imgui(trafo);
    }
}

void GLGizmoPainterBase::render_height_range_by_imgui(const Transform3d& trafo) const
{
    const float  view_scale = wxGetApp().plater()->get_current_canvas3D()->get_scale();
    const float  btn_height = 24.0f * view_scale;
    const ImVec2 button_size(btn_height, btn_height);

    float buf_size = ImGui::CalcTextSize("-100.00").x + ImGui::GetStyle().FramePadding.x;
    m_height_range_input_all_size[0] = buf_size + ImGui::CalcTextSize(_L("Bottom:").c_str()).x * 2 + ImGui::GetStyle().FramePadding.x;
    m_height_range_input_all_size[1] = ImGui::CalcTextSize(_L("Bottom:").c_str()).y * 2;
    const BoundingBoxf3 box       = bounding_box();
    Vec3d               hit_world = trafo * Vec3d(m_rr.hit(0), m_rr.hit(1), m_rr.hit(2));
    float               max_z     = (float) box.max.z();
    float               min_z     = (float) box.min.z();

    if (m_is_cursor_in_imgui == false) {
        m_cursor_z                = std::clamp((float) hit_world.z(), min_z, max_z);
        m_height_start_z_in_imgui = m_cursor_z;
    }
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetStyle().WindowPadding.x, 8.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, (btn_height - ImGui::GetTextLineHeight())/2.0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 5.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, m_is_dark_mode ? ImVec4(0.0, 0.0, 0.0, 0.4) :
                                                              ImVec4(255 / 255.0, 255 / 255.0, 255 / 255.0, 0.7));
    ImGui::PushStyleColor(ImGuiCol_Text, m_is_dark_mode ? ImVec4(1.0, 1.0, 1.0, 1.0) : ImVec4(38 / 255.0, 46 / 255.0, 48 / 255.0, 0.7));

    ImGui::SetNextWindowFocus();
    imgui.set_next_window_pos(m_height_start_pos[0], m_height_start_pos[1], ImGuiCond_Always, 0.0f, 0.0f);

    imgui.begin(wxString("cursor_height_range"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::AlignTextToFramePadding();
    
    ImGui::TextUnformatted(_u8L("Bottom:").c_str());
    ImGui::SameLine();
    ImGui::PushItemWidth(buf_size);

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, m_is_dark_mode ? ImVec4(27 / 255.0, 27 / 255.0, 28 / 255.0, 0.5) :
                                                             ImVec4(255 / 255.0, 255 / 255.0, 255 / 255.0, 0.7));
    bool changed = ImGui::BBLInputDouble("mm##m_height_start_z_in_imgui", &m_height_start_z_in_imgui, 0.0f, 0.0f, "%.2f");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(1); // for ImGuiCol_FrameBg

    ImGui::SameLine();

    ImGui::PushStyleColor(ImGuiCol_Button, m_is_dark_mode ? ImVec4(27 / 255.0, 27 / 255.0, 28 / 255.0, 0.5) :
                                                            ImVec4(255 / 255.0, 255 / 255.0, 255 / 255.0, 0.7));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGuiWrapper::COL_CREALITY);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGuiWrapper::COL_CREALITY);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0, 1.0, 1.0, 1.0));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0);

    ImGuiWindow* window     = ImGui::GetCurrentWindow();
    ImVec2       pos     = window->DC.CursorPos;
    ImVec2       pos2    = ImVec2(pos.x + button_size.x, pos.y + button_size.y);
    bool hovered = ImGui::IsMouseHoveringRect(pos, pos2);

    wchar_t btn_icon = hovered ? ImGui::ConfirmHoverDarkIcon : ImGui::ConfirmDarkIcon;
    imgui.disabled_begin(!gpu_paint_input_activity().can_begin());
    bool btn_clicked = ImGui::Button(into_u8(btn_icon).c_str(), button_size);
    imgui.disabled_end();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);

    auto          imgui_size    = ImGui::GetWindowSize();
    // The localized label width alone omits the unit and confirmation
    // button. Keep the original hit when entering any part of this editor.
    if (m_gpu_height_preview_active)
        m_height_range_input_all_size = Vec2f(imgui_size.x, imgui_size.y);
    //const Camera& camera        = wxGetApp().plater()->get_camera();
    //auto          screen_height = Vec4i(camera.get_viewport().data())(3);
    if (m_rr.mouse_position[0] >= m_height_start_pos[0] && m_rr.mouse_position[0] <= m_height_start_pos[0] + imgui_size[0] &&
        m_rr.mouse_position[1] >= m_height_start_pos[1] && m_rr.mouse_position[1] <= m_height_start_pos[1] + imgui_size[1]) {
        m_is_cursor_in_imgui = true;
        m_cursor_z           = m_height_start_z_in_imgui;
    } else {
        m_is_cursor_in_imgui = false;
        ImGui::SetNextWindowFocus();
    }
    if (btn_clicked && gpu_paint_input_activity().can_begin()) {
        if (m_cursor_z >= min_z && m_cursor_z + m_cursor_height <= max_z) {
            m_is_set_height_start_z_by_imgui = true;
            const_cast<GLGizmoPainterBase&>(*this).gizmo_event(SLAGizmoEventType::LeftDown, Vec2d(0, 0), false, false, false);
            const_cast<GLGizmoPainterBase&>(*this).gizmo_event(SLAGizmoEventType::LeftUp, Vec2d(0, 0), false, false, false);
            
            m_is_set_height_start_z_by_imgui = false;
        }
        invalidate_raycast_cache();
        m_rr.mesh_id = -1; // exit
    }

    imgui.set_requires_extra_frame();
    imgui.end();
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(2);

    #if 0
    if (m_cursor_z <= min_z || m_cursor_z + m_cursor_height >= max_z) {
        return;
    }
    std::array<float, 2> zs = {m_cursor_z, std::clamp(m_cursor_z + m_cursor_height, min_z, max_z)};

    const Selection&     selection    = m_parent.get_selection();
    const ModelObject*   model_object = wxGetApp().model().objects[selection.get_object_idx()];
    const ModelInstance* mi           = model_object->instances[selection.get_instance_idx()];
    for (const ModelVolume* mv : model_object->volumes) {
        TriangleMesh vol_mesh = mv->mesh();
        if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
            Transform3d temp = mi->get_assemble_transformation().get_matrix() * mv->get_matrix();
            temp.translate(mv->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
                           mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
            vol_mesh.transform(temp);
        } else {
            vol_mesh.transform(mi->get_transformation().get_matrix() * mv->get_matrix());
        }

        for (int i = 0; i < zs.size(); i++) {
            update_contours(vol_mesh, zs[i], max_z, min_z, m_is_cursor_in_imgui ? false : (i == 0 ? true : false));

            glsafe(::glPushMatrix());
            glsafe(::glTranslated(m_cut_contours.shift.x(), m_cut_contours.shift.y(), m_cut_contours.shift.z()));
            glsafe(::glLineWidth(2.0f));
            m_cut_contours.contours.render();
            glsafe(::glPopMatrix());
        }
    }
    #endif
}


Vec2i GLGizmoPainterBase::_3d_to_mouse(Vec3d pos_in_3d, const Camera& camera) const
{
    Matrix4d modelview  = camera.get_view_matrix().matrix();
    Matrix4d projection = camera.get_projection_matrix().matrix();
    Vec4i32    viewport(camera.get_viewport().data());
    auto     screen_width  = viewport(2);
    auto     screen_height = viewport(3);
    Vec4d    origin_ndc    = projection * modelview * Vec4d(pos_in_3d[0], pos_in_3d[1], pos_in_3d[2], 1.0);
    Vec4d    standard_ndc  = origin_ndc / origin_ndc.w();
    Vec2i    screen;
    screen[0] = screen_width * (standard_ndc[0] + 1.0) / 2.0;
    screen[1] = screen_height - screen_height * (standard_ndc[1] + 1.0) / 2.0;
    return screen;
}

struct ScreenPosSort
{
    Vec2i pos_screen;
    Vec3d pos_3d;
};

BoundingBoxf3 GLGizmoPainterBase::bounding_box() const
{
    BoundingBoxf3 ret;
    const Selection& selection = m_parent.get_selection();
    const Selection::IndicesList& idxs = selection.get_volume_idxs();
    for (unsigned int i : idxs) {
        const GLVolume* volume = selection.get_volume(i);
        if (!volume->is_modifier)
            ret.merge(volume->transformed_convex_hull_bounding_box());
    }
    return ret;
}

void GLGizmoPainterBase::update_contours(int i, const TriangleMesh &vol_mesh, float cursor_z, float max_z, float min_z, bool update_height_start_pos) const
{
    const Selection& selection = m_parent.get_selection();
    const GLVolume* first_glvolume = selection.get_volume(*selection.get_volume_idxs().begin());
    const BoundingBoxf3& box = first_glvolume->transformed_convex_hull_bounding_box();

    const ModelObject* model_object = wxGetApp().model().objects[selection.get_object_idx()];
    const int instance_idx = selection.get_instance_idx();

    if (min_z < cursor_z && cursor_z < max_z) {
        if (m_cut_contours[i].cut_z != cursor_z || m_cut_contours[i].object_id != model_object->id() || m_cut_contours[i].instance_idx != instance_idx) {
                m_cut_contours[i].cut_z = cursor_z;

                m_cut_contours[i].mesh = vol_mesh;

                m_cut_contours[i].position = box.center();
                m_cut_contours[i].shift = Vec3d::Zero();
                m_cut_contours[i].object_id = model_object->id();
                m_cut_contours[i].instance_idx = instance_idx;
                m_cut_contours[i].contours.reset();

                MeshSlicingParams slicing_params;
                slicing_params.trafo = Transform3d::Identity().matrix();
                const Polygons polys = slice_mesh(m_cut_contours[i].mesh.its, cursor_z, slicing_params);
                if (!polys.empty()) {
                    if (update_height_start_pos) {
                        const Camera &camera     = wxGetApp().plater()->get_camera();
                        std::vector<ScreenPosSort> screen_pos_sorts;
                        for (size_t i = 0; i < polys.size(); i++) {
                            for (size_t j = 0; j < polys[i].points.size(); j++) {
                                Vec2d pt       = unscale(polys[i].points[j]).cast<double>();
                                Vec3d pos_3d(pt[0], pt[1], cursor_z);
                                Vec2i cur_screen_pos = _3d_to_mouse(pos_3d, camera);
                                if (cur_screen_pos[0] >= m_rr.mouse_position[0]) {
                                    ScreenPosSort cur{cur_screen_pos, pos_3d};
                                    screen_pos_sorts.emplace_back(cur);
                                }
                            }
                        }
                        std::sort(screen_pos_sorts.begin(), screen_pos_sorts.end(), [=](const ScreenPosSort &s1, const ScreenPosSort &s2) {
                                  int threshold_x = 20;
                                  int threshold_y = 20;
                                  if (abs(s1.pos_screen.x() - s2.pos_screen.x()) < threshold_x && abs(s1.pos_screen.y() - s2.pos_screen.y()) > threshold_y) {
                                    return abs(s1.pos_screen.y() - m_rr.mouse_position[1]) < abs(s2.pos_screen.y() - m_rr.mouse_position[1]);
                                  } else {
                                      return s1.pos_screen.x() > s2.pos_screen.x();
                                  }
                        });
                        if(screen_pos_sorts.size() >= 1){
                            m_height_start_pos = screen_pos_sorts[0].pos_screen;
                            // make mouse to cover in a part of imgui
                            if (m_lock_x_for_height_bottom) {
                                if (m_x_for_height_input == -1) {
                                    m_x_for_height_input = m_rr.mouse_position.x();
                                }
                                m_height_start_pos[0] = m_x_for_height_input;
                                m_height_start_pos[1] = m_rr.mouse_position[1];
                            } else {
                                m_height_start_pos[0] -= 10;
                            }
                            m_height_start_pos[1] -= 10;
                            const Camera &camera   = wxGetApp().plater()->get_camera();
                            auto          viewport = camera.get_viewport();
                            if (m_height_start_pos[0] + m_height_range_input_all_size[0] >= viewport[2]) {
                                m_height_start_pos[0] = viewport[2] - m_height_range_input_all_size[0];
                            }
                            if (m_height_start_pos[1] + m_height_range_input_all_size[1] >= viewport[3]) {
                                m_height_start_pos[1] = viewport[3] - m_height_range_input_all_size[1];
                            }
                        }
                    }
                    m_cut_contours[i].contours.init_from(polys, static_cast<float>(cursor_z));
                    m_cut_contours[i].contours.set_color({ 1.0f, 1.0f, 1.0f, 1.0f });
                }
            }
            else if (box.center() != m_cut_contours[i].position) {
                m_cut_contours[i].shift = box.center() - m_cut_contours[i].position;
            }
        }
        else
            m_cut_contours[i].contours.reset();
}

bool GLGizmoPainterBase::is_mesh_point_clipped(const Vec3d& point, const Transform3d& trafo) const
{
    if (m_c->object_clipper()->get_position() == 0.)
        return false;

    auto sel_info = m_c->selection_info();
    Vec3d transformed_point =  trafo * point;
    transformed_point(2) += sel_info->get_sla_shift();
    return m_c->object_clipper()->get_clipping_plane()->is_point_clipped(transformed_point);
}

// Interpolate points between the previous and current mouse positions, which are then projected onto the object.
// Returned projected mouse positions are grouped by mesh_idx. It may contain multiple std::vector<GLGizmoPainterBase::ProjectedMousePosition>
// with the same mesh_idx, but all items in std::vector<GLGizmoPainterBase::ProjectedMousePosition> always have the same mesh_idx.
std::vector<std::vector<GLGizmoPainterBase::ProjectedMousePosition>> GLGizmoPainterBase::get_projected_mouse_positions(
    const Vec2d &mouse_position,
    const double resolution,
    const std::vector<Transform3d> &trafo_matrices,
    ProjectedMousePositionsProfile* profile) const
{
    if (profile != nullptr)
        *profile = ProjectedMousePositionsProfile();

    // Triangle's queued capture and the legacy Pointer path use this same
    // interpolation before raycasting and the existing world simplifier.
    const bool retain_circle_hits = m_tool_type == ToolType::BRUSH &&
        m_cursor_type == TriangleSelector::CIRCLE && gpu_paint_acceleration_enabled();
    // A stationary pointer after a view change still needs a fresh hit on
    // input. Keep repeated idle cursor frames on the normal cache path.
    if (retain_circle_hits)
        invalidate_raycast_cache();
    const auto mouse_positions = gpu_paint_projected_mouse_seed_positions(
        mouse_position, m_last_mouse_click, resolution);

    if (profile != nullptr)
        profile->input_position_count = mouse_positions.size();

    const Camera                       &camera = wxGetApp().plater()->get_camera();
    std::vector<ProjectedMousePosition> mesh_hit_points;
    mesh_hit_points.reserve(mouse_positions.size());

    // In mesh_hit_points only the last item could have mesh_id == -1, any other items mustn't.
    for (const Vec2d &mp : mouse_positions) {
        update_raycast_cache(mp, camera, trafo_matrices);
        if (profile != nullptr)
            ++profile->raycast_position_count;
        mesh_hit_points.push_back({m_rr.hit, m_rr.mesh_id, m_rr.facet});
        if (m_rr.mesh_id == -1)
            break;
    }

    // Divide mesh_hit_points into groups with the same mesh_idx. It may contain multiple groups with the same mesh_idx.
    std::vector<std::vector<ProjectedMousePosition>> mesh_hit_points_by_mesh;
    for (size_t prev_mesh_hit_point = 0, curr_mesh_hit_point = 0; curr_mesh_hit_point < mesh_hit_points.size(); ++curr_mesh_hit_point) {
        size_t next_mesh_hit_point = curr_mesh_hit_point + 1;
        if (next_mesh_hit_point >= mesh_hit_points.size() || mesh_hit_points[curr_mesh_hit_point].mesh_idx != mesh_hit_points[next_mesh_hit_point].mesh_idx) {
            mesh_hit_points_by_mesh.emplace_back();
            mesh_hit_points_by_mesh.back().insert(mesh_hit_points_by_mesh.back().end(), mesh_hit_points.begin() + int(prev_mesh_hit_point), mesh_hit_points.begin() + int(next_mesh_hit_point));
            prev_mesh_hit_point = next_mesh_hit_point;
        }
    }

    auto on_same_facet = [](std::vector<ProjectedMousePosition> &hit_points) -> bool {
        for (const ProjectedMousePosition &mesh_hit_point : hit_points)
            if (mesh_hit_point.facet_idx != hit_points.front().facet_idx)
                return false;
        return true;
    };

    struct Plane
    {
        Vec3d origin;
        Vec3d first_axis;
        Vec3d second_axis;
    };
    auto find_plane = [](std::vector<ProjectedMousePosition> &hit_points) -> std::optional<Plane> {
        assert(hit_points.size() >= 3);
        for (size_t third_idx = 2; third_idx < hit_points.size(); ++third_idx) {
            const Vec3d &first_point  = hit_points[third_idx - 2].mesh_hit.cast<double>();
            const Vec3d &second_point = hit_points[third_idx - 1].mesh_hit.cast<double>();
            const Vec3d &third_point  = hit_points[third_idx].mesh_hit.cast<double>();

            const Vec3d  first_vec    = first_point - second_point;
            const Vec3d  second_vec   = third_point - second_point;

            // If three points aren't collinear, then there exists only one plane going through all points.
            if (first_vec.cross(second_vec).squaredNorm() > sqr(EPSILON)) {
                const Vec3d first_axis_vec_n = first_vec.normalized();
                // Make second_vec perpendicular to first_axis_vec_n using Gram-Schmidt orthogonalization process
                const Vec3d second_axis_vec_n = (second_vec - (first_vec.dot(second_vec) / first_vec.dot(first_vec)) * first_vec).normalized();
                return Plane{second_point, first_axis_vec_n, second_axis_vec_n};
            }
        }

        return std::nullopt;
    };

    for(std::vector<ProjectedMousePosition> &hit_points : mesh_hit_points_by_mesh) {
        assert(!hit_points.empty());
        if (hit_points.back().mesh_idx == -1)
            break;

        if (hit_points.size() <= 2)
            continue;

        if (on_same_facet(hit_points)) {
            hit_points = {hit_points.front(), hit_points.back()};
        } else if (std::optional<Plane> plane = find_plane(hit_points); plane) {
            const double tolerance = scale_(m_cursor_radius) / 10.;
            const auto project = [&plane](const ProjectedMousePosition& hit) {
                const Vec3d delta = hit.mesh_hit.cast<double>() - plane->origin;
                return Point(scale_(plane->first_axis.dot(delta)), scale_(plane->second_axis.dot(delta)));
            };
            if (retain_circle_hits) {
                // Simplify the hits themselves. Reconstructing a rounded position
                // and finding its closest face can jump across a crease or thin wall.
                auto end = douglas_peucker<double>(hit_points.begin(), hit_points.end(),
                                                   hit_points.begin(), tolerance, project);
                hit_points.erase(end, hit_points.end());
                continue;
            }

            Polyline polyline;
            polyline.points.reserve(hit_points.size());
            for (const auto& hit : hit_points)
                polyline.points.push_back(project(hit));
            polyline.simplify(tolerance);

            const int                           mesh_idx = hit_points.front().mesh_idx;
            std::vector<ProjectedMousePosition> new_hit_points;
            new_hit_points.reserve(polyline.points.size());
            // Project 2D simplified hit_points beck to 3D.
            for (const Point &point : polyline.points) {
                const double x_cord        = unscale<double>(point.x());
                const double y_cord        = unscale<double>(point.y());
                const Vec3d  new_hit_point = plane->origin + x_cord * plane->first_axis + y_cord * plane->second_axis;
                const int    facet_idx     = m_c->raycaster()->raycasters()[mesh_idx]->get_closest_facet(new_hit_point.cast<float>());
                if (profile != nullptr)
                    ++profile->closest_facet_count;
                new_hit_points.push_back({new_hit_point.cast<float>(), mesh_idx, size_t(facet_idx)});
            }

            hit_points = new_hit_points;
        } else {
            hit_points = {hit_points.front(), hit_points.back()};
        }
    }

    if (profile != nullptr) {
        for (const std::vector<ProjectedMousePosition>& hit_points : mesh_hit_points_by_mesh)
            profile->output_position_count += hit_points.size();
    }

    return mesh_hit_points_by_mesh;
}

// BBS
std::vector<GLGizmoPainterBase::ProjectedHeightRange> GLGizmoPainterBase::get_projected_height_range(
    const Vec2d& mouse_position,
    double resolution,
    const std::vector<const ModelVolume*>& part_volumes,
    const std::vector<Transform3d>& trafo_matrices) const
{
    std::vector<GLGizmoPainterBase::ProjectedHeightRange> hit_triangles_by_mesh;
    float z_bot_world;
    
    if (m_is_set_height_start_z_by_imgui == false) {
        const Camera& camera = wxGetApp().plater()->get_camera();
        // In mesh_hit_points only the last item could have mesh_id == -1, any other items mustn't.
        update_raycast_cache(mouse_position, camera, trafo_matrices);
        if (m_rr.mesh_id == -1)
            return hit_triangles_by_mesh;
        ProjectedMousePosition mesh_hit_point = {m_rr.hit, m_rr.mesh_id, m_rr.facet};
        z_bot_world                           = (trafo_matrices[m_rr.mesh_id] * Vec3d(m_rr.hit(0), m_rr.hit(1), m_rr.hit(2))).z();
    } else {
        z_bot_world = m_height_start_z_in_imgui;
    }
    float z_top_world = z_bot_world+ m_cursor_height;
    hit_triangles_by_mesh.push_back({ z_bot_world, m_rr.mesh_id, size_t(m_rr.facet) });

    const Selection& selection = m_parent.get_selection();
    const ModelObject* mo = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (mo == nullptr)
        return hit_triangles_by_mesh;
    const ModelInstance* mi = mo->instances[selection.get_instance_idx()];
    const Transform3d   instance_trafo = m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
        mi->get_assemble_transformation().get_matrix() :
        mi->get_transformation().get_matrix();
    const Transform3d   instance_trafo_not_translate = m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
        mi->get_assemble_transformation().get_matrix_no_offset() :
        mi->get_transformation().get_matrix_no_offset();

    for (int mesh_idx = 0; mesh_idx < part_volumes.size(); mesh_idx++) {
        if (mesh_idx == m_rr.mesh_id)
            continue;

        const Transform3d& trafo = trafo_matrices[mesh_idx];
        const indexed_triangle_set& its = part_volumes[mesh_idx]->mesh().its;

        int first_hit_facet_idx = -1;
        for (int facet_idx = 0; facet_idx < its.indices.size(); facet_idx++) {
            stl_vertex v0 = its.vertices[its.indices[facet_idx].x()];
            stl_vertex v1 = its.vertices[its.indices[facet_idx].y()];
            stl_vertex v2 = its.vertices[its.indices[facet_idx].z()];

            float v0_z = (trafo * Vec3d(v0(0), v0(1), v0(2))).z();
            float v1_z = (trafo * Vec3d(v1(0), v1(1), v1(2))).z();
            float v2_z = (trafo * Vec3d(v2(0), v2(1), v2(2))).z();
            bool outside_range = (v0_z < z_bot_world&& v1_z < z_bot_world&& v2_z < z_bot_world) ||
                                 (v0_z > z_top_world && v1_z > z_top_world && v2_z > z_top_world);
            if (!outside_range) {
                first_hit_facet_idx = facet_idx;
                break;
            }
        }

        if (first_hit_facet_idx != -1) {
            hit_triangles_by_mesh.push_back({ z_bot_world, mesh_idx, (size_t)first_hit_facet_idx });
        }
    }

    return hit_triangles_by_mesh;
}

// Following function is called from GLCanvas3D to inform the gizmo about a mouse/keyboard event.
// The gizmo has an opportunity to react - if it does, it should return true so that the Canvas3D is
// aware that the event was reacted to and stops trying to make different sense of it. If the gizmo
// concludes that the event was not intended for it, it should return false.
bool GLGizmoPainterBase::gizmo_event(SLAGizmoEventType action, const Vec2d& mouse_position, bool shift_down, bool alt_down, bool control_down)
{
    if (filter_gpu_paint_input(action)) return true;
    if (m_gpu_paint_entry_abort_pending) return true;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    // Relinquish the experimental cache pins before a real painting command
    // can acquire the production working-cache owner on this GL thread.
    if (PageHoverTest::enabled() && (action == SLAGizmoEventType::LeftDown ||
        action == SLAGizmoEventType::RightDown || action == SLAGizmoEventType::Dragging)) {
        if (!m_parent.make_current_for_postinit()) return false;
        PageHoverTest::cancel(this);
    }
#endif
    if (m_gpu_page_fill_session && (action == SLAGizmoEventType::LeftDown ||
        action == SLAGizmoEventType::RightDown || action == SLAGizmoEventType::Dragging)) {
        if (!m_parent.make_current_for_postinit()) return false;
        m_gpu_page_fill_session->cancel();
    }
    const uint64_t gizmo_event_started_us = PaintProfiling::timestamp_us();
    const GpuPaintConversionProgress conversion_progress = gpu_paint_conversion_progress();
    if ((gpu_paint_finalization_active() || m_gpu_paint_history_reconcile_retry_pending ||
         (conversion_progress.active && conversion_progress.entering)) &&
        (action == SLAGizmoEventType::LeftDown ||
         action == SLAGizmoEventType::RightDown ||
         action == SLAGizmoEventType::Dragging))
        return true;

    Vec2d _mouse_position = mouse_position;
    if (action == SLAGizmoEventType::MouseWheelUp
     || action == SLAGizmoEventType::MouseWheelDown) {
        if (control_down) {
            //BBS
            if (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE) {
                m_cursor_height = action == SLAGizmoEventType::MouseWheelDown ? std::max(m_cursor_height - this->get_cursor_height_step(), this->get_cursor_height_min()) :
                                                                                std::min(m_cursor_height + this->get_cursor_height_step(), this->get_cursor_height_max());
                m_parent.set_as_dirty();
                return true;
            }

            if (m_tool_type == ToolType::BRUSH && (m_cursor_type == TriangleSelector::CursorType::SPHERE || m_cursor_type == TriangleSelector::CursorType::CIRCLE)) {
                m_cursor_radius = action == SLAGizmoEventType::MouseWheelDown ? std::max(m_cursor_radius - this->get_cursor_radius_step(), this->get_cursor_radius_min()) :
                                                                                std::min(m_cursor_radius + this->get_cursor_radius_step(), this->get_cursor_radius_max());
                m_parent.set_as_dirty();
                return true;
            }

            if (m_tool_type == ToolType::BUCKET_FILL || m_tool_type == ToolType::SMART_FILL) {
                // Same-color fill has no angle threshold. Keep its negative
                // sentinel stable when the angle-adjustment shortcut is used.
                if (m_tool_type == ToolType::BUCKET_FILL && m_smart_fill_angle < 0.f)
                    return true;
                m_smart_fill_angle = action == SLAGizmoEventType::MouseWheelDown ? std::max(m_smart_fill_angle - SmartFillAngleStep, SmartFillAngleMin)
                                                                                : std::min(m_smart_fill_angle + SmartFillAngleStep, SmartFillAngleMax);
                m_parent.set_as_dirty();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
                if (m_tool_type == ToolType::BUCKET_FILL && PageHoverTest::cpu_page_predicates_enabled()) {
                    if (!m_parent.make_current_for_postinit()) return false;
                    // Real wheel numeric stepping precedes asynchronous test selection.
                    PageHoverTest::cancel(this);
                    m_parent.request_extra_frame();
                    return true;
                }
#endif
                if (gpu_page_region_tool_available(m_rr.mesh_id)) {
                    if (!m_parent.make_current_for_postinit()) return false;
                    if (m_gpu_page_fill_session) m_gpu_page_fill_session->cancel();
                    m_parent.request_extra_frame();
                    return true;
                }
                if (m_rr.mesh_id != -1) {
                    if (!prepare_exact_legacy_selector_from_authority(
                            m_rr.mesh_id, "unsupported_fill_wheel_preview",
                            false))
                        return false;
                    const Selection     &selection                 = m_parent.get_selection();
                    const ModelObject   *mo                        = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
                    if (mo == nullptr)
                        return false;
                    const ModelVolume* hit_volume = mo->volumes[m_rr.mesh_id];
                    const Transform3d trafo_matrix_not_translate =
                        get_painter_volume_transform_no_offset(selection, *mo, *hit_volume);
                    const Transform3d trafo_matrix =
                        get_painter_volume_transform(selection, *mo, *hit_volume);
                    const auto clp = this->get_clipping_plane_in_volume_coordinates(trafo_matrix);
                    m_triangle_selectors[m_rr.mesh_id]->discard_gpu_fill_exact_snapshot();
                    if (m_tool_type != ToolType::BUCKET_FILL)
                        m_triangle_selectors[m_rr.mesh_id]->discard_gpu_fill_preview();
                    if (m_tool_type == ToolType::BUCKET_FILL)
                        m_triangle_selectors[m_rr.mesh_id]->update_bucket_fill_selection(
                            m_rr.hit, int(m_rr.facet), clp, m_smart_fill_angle, true, true, true);
                    else
                        m_triangle_selectors[m_rr.mesh_id]->seed_fill_select_triangles(
                            m_rr.hit, int(m_rr.facet), trafo_matrix_not_translate, clp, m_smart_fill_angle,
                            overhang_filter_angle(), true);
                    if (m_triangle_selectors[m_rr.mesh_id]->gpu_fill_preview_pending()) {
                        m_seed_fill_last_mesh_id = -1;
                        m_parent.request_extra_frame();
                    } else {
                        m_triangle_selectors[m_rr.mesh_id]->request_update_render_data();
                        m_seed_fill_last_mesh_id = m_rr.mesh_id;
                    }
                }
                return true;
            }

            if (m_tool_type == ToolType::GAP_FILL) {
                TriangleSelectorPatch::gap_area = action == SLAGizmoEventType::MouseWheelDown ?
                    std::max(TriangleSelectorPatch::gap_area - TriangleSelectorPatch::GapAreaStep, TriangleSelectorPatch::GapAreaMin) :
                    std::min(TriangleSelectorPatch::gap_area + TriangleSelectorPatch::GapAreaStep, TriangleSelectorPatch::GapAreaMax);
                m_parent.set_as_dirty();
                return true;
            }
        }
        else if (alt_down) {
            // BBS
            double pos = m_c->object_clipper()->get_position();
            pos = action == SLAGizmoEventType::MouseWheelDown
                      ? std::max(0., pos - 0.01)
                      : std::min(1., pos + 0.01);
            m_c->object_clipper()->set_position_by_ratio(pos, true);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            if (m_tool_type == ToolType::BUCKET_FILL && PageHoverTest::cpu_page_predicates_enabled()) {
                if (!m_parent.make_current_for_postinit()) return false;
                PageHoverTest::cancel(this);
                m_parent.set_as_dirty();
                m_parent.request_extra_frame();
            }
#endif
            if (gpu_page_region_tool_available(m_rr.mesh_id)) {
                if (!m_parent.make_current_for_postinit()) return false;
                if (m_gpu_page_fill_session) m_gpu_page_fill_session->cancel();
                m_parent.set_as_dirty();
                m_parent.request_extra_frame();
            }
            return true;
        }
    }

    if (action == SLAGizmoEventType::ResetClippingPlane) {
        reset_section_view();
        return true;
    }

    if (action == SLAGizmoEventType::LeftDown
     || action == SLAGizmoEventType::RightDown
    || (action == SLAGizmoEventType::Dragging && m_button_down != Button::None)) {

        if (m_triangle_selectors.empty())
            return false;

        EnforcerBlockerType new_state = EnforcerBlockerType::NONE;
        // BBS
        if (action == SLAGizmoEventType::Dragging) {
            if (m_button_down == Button::Right && this->get_right_button_state_type() == EnforcerBlockerType(-1))
                return false;
        }
        else {
            if (action == SLAGizmoEventType::RightDown && this->get_right_button_state_type() == EnforcerBlockerType(-1))
                return false;
        }

        if (! shift_down) {
            if (action == SLAGizmoEventType::Dragging)
                new_state = m_button_down == Button::Left ? this->get_left_button_state_type() : this->get_right_button_state_type();
            else
                new_state = action == SLAGizmoEventType::LeftDown ? this->get_left_button_state_type() : this->get_right_button_state_type();
        }

        // A tool switch and the next pointer-down may arrive before a render
        // frame. Restore the completed Legacy edit before support admission
        // and before setting m_button_down or borrowing runtime resources.
        if ((action == SLAGizmoEventType::LeftDown || action == SLAGizmoEventType::RightDown) &&
            m_gpu_paint_phase1_reseed_pending) {
            ensure_gpu_paint_mesh_resources();
            ensure_gpu_paint_stroke_resources();
        }

        const Camera        &camera                      = wxGetApp().plater()->get_camera();
        const Selection     &selection                   = m_parent.get_selection();
        const ModelObject   *mo                          = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        if (mo == nullptr)
            return false;
        std::vector<const ModelVolume*> part_volumes;

        // Precalculate transformations of individual meshes.
        std::vector<Transform3d> trafo_matrices;
        std::vector<Transform3d> trafo_matrices_not_translate;
        for (const ModelVolume *mv : mo->volumes)
            if (mv->is_model_part()) {
                trafo_matrices.emplace_back(get_painter_volume_transform(selection, *mo, *mv));
                trafo_matrices_not_translate.emplace_back(get_painter_volume_transform_no_offset(selection, *mo, *mv));
                part_volumes.push_back(mv);
            }

        // BBS
        if (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::HEIGHT_RANGE)
        {
            if (gpu_multipart_height_enabled()) {
                // Pointer gestures are captured in on_mouse. Numeric height
                // confirmation goes straight to gizmo_event, without a raycast.
                if (m_is_set_height_start_z_by_imgui && action == SLAGizmoEventType::LeftDown) {
                    wxMouseEvent down(wxEVT_LEFT_DOWN);
                    if (handle_gpu_paint_queue_mouse(down)) finish_queued_paint_input();
                }
                return true;
            }
            if (gpu_height_range_available()) {
                GpuPaintDragUpstreamProfileContext profile;
                profile.enabled = action == SLAGizmoEventType::Dragging && m_paint_stroke_active;
                profile.event_started_us = gizmo_event_started_us;
                profile.raycast_calls_before = m_stroke_profile.raycast_calls;
                profile.raycast_total_before_us = m_stroke_profile.raycast_total_us;
                if (profile.enabled) {
                    ++m_paint_drag_event_count;
                    ++m_stroke_profile.upstream_drag_event_count;
                }
                // Height input does not need the legacy per-volume full facet
                // scan, connected-region traversal, or TriangleSelector split.
                if (!m_is_set_height_start_z_by_imgui)
                    update_raycast_cache(_mouse_position, camera, trafo_matrices);
                if (m_rr.mesh_id < 0 || size_t(m_rr.mesh_id) >= part_volumes.size())
                    return m_button_down != Button::None;
                const int mesh_idx = m_rr.mesh_id;
                if (m_button_down == Button::None)
                    m_button_down = action == SLAGizmoEventType::LeftDown ? Button::Left : Button::Right;
                const auto& trafo = trafo_matrices[mesh_idx];
                Vec3d hit_world = trafo * m_rr.hit.cast<double>();
                if (m_is_set_height_start_z_by_imgui)
                    hit_world.z() = m_height_start_z_in_imgui;
                const Vec3f lower_point = (trafo.inverse() * hit_world).cast<float>();
                const Vec3f camera_pos = (trafo.inverse() * camera.get_position()).cast<float>();
                const auto& clp = get_clipping_plane_in_volume_coordinates(trafo);
                const std::vector<ProjectedMousePosition> positions {
                    {lower_point, mesh_idx, size_t(m_rr.facet)} };
                if (dispatch_gpu_paint_brush_preview(mesh_idx, part_volumes[mesh_idx]->mesh(),
                        _mouse_position, positions, camera_pos, trafo, clp,
                        new_state, shift_down, profile).handled)
                    return true;
                // Failed admission reaches the existing exact compatibility
                // handoff below before any legacy selector edit is allowed.
            }
            std::vector<ProjectedHeightRange> projected_height_range_by_mesh = get_projected_height_range(_mouse_position, 1., part_volumes, trafo_matrices);
            m_last_mouse_click = Vec2d::Zero();

            for (int i = 0; i < projected_height_range_by_mesh.size(); i++) {
                const ProjectedHeightRange& phr = projected_height_range_by_mesh[i];
                int mesh_idx = phr.mesh_idx;

                if (mesh_idx != -1 &&
                    !prepare_exact_legacy_selector_from_authority(
                        mesh_idx, "unsupported_height_range", true)) {
                    reject_gpu_paint_legacy_edit_gesture();
                    return true;
                }

                // The mouse button click detection is enabled when there is a valid hit.
                // Missing the object entirely
                // shall not capture the mouse.
                const bool dragging_while_painting = (action == SLAGizmoEventType::Dragging && m_button_down != Button::None);
                if (mesh_idx != -1 && m_button_down == Button::None)
                    m_button_down = ((action == SLAGizmoEventType::LeftDown) ? Button::Left : Button::Right);

                const Transform3d& trafo_matrix = trafo_matrices[mesh_idx];
                const Transform3d& trafo_matrix_not_translate = trafo_matrices_not_translate[mesh_idx];

                // Calculate direction from camera to the hit (in mesh coords):
                Vec3f camera_pos = (trafo_matrix.inverse() * camera.get_position()).cast<float>();
                const TriangleSelector::ClippingPlane& clp = this->get_clipping_plane_in_volume_coordinates(trafo_matrix);

                std::unique_ptr<TriangleSelector::Cursor> cursor = TriangleSelector::SinglePointCursor::cursor_factory(phr.z_world,
                    camera_pos, m_cursor_height, trafo_matrix, clp);
                m_triangle_selectors[mesh_idx]->select_patch(int(phr.first_facet_idx), std::move(cursor), new_state, trafo_matrix_not_translate,
                    m_triangle_splitting_enabled, overhang_filter_angle(),
                    m_gpu_paint_phase1_reseed_pending);

                m_triangle_selectors[mesh_idx]->request_update_render_data(true);
                m_last_mouse_click = _mouse_position;
            }

            return true;
        }

        if(m_tool_type == ToolType::OBJECT_FILL && m_cursor_type == TriangleSelector::CursorType::POINTER) {
            ModelObject *mo = m_c->selection_info()->model_object();
            if(!mo) return true;
            int mesh_id = m_rr.mesh_id;
            int idx = -1;
            ModelVolume *hit_volume = nullptr;
            for (ModelVolume *mv : mo->volumes) {
                if (!mv->is_model_part())
                    continue;
                ++idx;
                if (idx == mesh_id) { 
                    hit_volume = mv; 
                    break; 
                }
            }
            if(!hit_volume) return true;

            if(new_state > EnforcerBlockerType::NONE) {
                int extruder_idx = int(new_state); // 0-based
                if(hit_volume->config.has("extruder")) {
                    hit_volume->config.set("extruder",extruder_idx);
                }
                else
                {
                    hit_volume->config.set_key_value("extruder", new ConfigOptionInt(extruder_idx));
                }

                wxGetApp().plater()->update();
            }

            return true;
        }

        if (action == SLAGizmoEventType::Dragging && m_tool_type == ToolType::BRUSH)
            _mouse_position = m_gpu_paint_brush_input_constraint.project(_mouse_position);

        const bool hierarchy_authority_sampling =
            gpu_paint_requested_hierarchy_rollout_stage() ==
            GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        // Keep small/on-screen brushes at the legacy one-pixel accuracy. Large
        // brushes tolerate a wider chord while the six-pixel ceiling preserves
        // facet/normal transitions and the existing radius/10 world simplifier.
        const double projection_resolution_px = gpu_paint_pointer_projection_resolution(
            hierarchy_authority_sampling, m_cursor_radius, camera.get_zoom());
        
        const bool profile_gpu_drag_upstream =
            action == SLAGizmoEventType::Dragging &&
            m_button_down != Button::None &&
            m_paint_stroke_active &&
            m_tool_type == ToolType::BRUSH &&
            (m_cursor_type == TriangleSelector::CursorType::CIRCLE ||
             m_cursor_type == TriangleSelector::CursorType::SPHERE);
        uint64_t upstream_event_gap_us = 0;
        if (profile_gpu_drag_upstream) {
            ++m_stroke_profile.upstream_drag_event_count;
            if (m_stroke_profile.upstream_last_drag_event_ts_us != 0 &&
                gizmo_event_started_us >= m_stroke_profile.upstream_last_drag_event_ts_us) {
                upstream_event_gap_us =
                    gizmo_event_started_us - m_stroke_profile.upstream_last_drag_event_ts_us;
                ++m_stroke_profile.upstream_event_gap_count;
                m_stroke_profile.upstream_event_gap_total_us += upstream_event_gap_us;
                m_stroke_profile.upstream_event_gap_max_us = std::max(
                    m_stroke_profile.upstream_event_gap_max_us, upstream_event_gap_us);
            }
            m_stroke_profile.upstream_last_drag_event_ts_us = gizmo_event_started_us;
        }

        if (profile_gpu_drag_upstream && hierarchy_authority_sampling &&
            !m_force_gpu_paint_endpoint_sample &&
            m_last_mouse_click != Vec2d::Zero()) {
            if (m_gpu_paint_deferred_mouse_pending) {
                const Vec2d first_leg =
                    m_gpu_paint_deferred_mouse_position - m_last_mouse_click;
                const Vec2d second_leg =
                    _mouse_position - m_gpu_paint_deferred_mouse_position;
                const double cross = first_leg.x() * second_leg.y() -
                                     first_leg.y() * second_leg.x();
                const double lateral_error = first_leg.norm() > EPSILON ?
                    std::abs(cross) / first_leg.norm() : second_leg.norm();
                const bool straight_monotonic =
                    first_leg.dot(second_leg) >= 0.0 &&
                    lateral_error <= 0.25;
                if (!straight_monotonic) {
                    const Vec2d turning_point =
                        m_gpu_paint_deferred_mouse_position;
                    m_force_gpu_paint_endpoint_sample = true;
                    gizmo_event(SLAGizmoEventType::Dragging, turning_point,
                                shift_down, alt_down, control_down);
                    m_force_gpu_paint_endpoint_sample = false;
                }
            }
            if ((_mouse_position - m_last_mouse_click).norm() <
                projection_resolution_px) {
                m_gpu_paint_deferred_mouse_position = _mouse_position;
                m_gpu_paint_deferred_mouse_pending = true;
                ++m_stroke_profile.upstream_adaptive_deferred_event_count;
                m_stroke_profile.upstream_adaptive_spacing_max_px = std::max(
                    m_stroke_profile.upstream_adaptive_spacing_max_px,
                    projection_resolution_px);
                ++m_paint_drag_event_count;
                return true;
            }
        }

        ProjectedMousePositionsProfile projection_profile;
        const uint64_t raycast_calls_before = m_stroke_profile.raycast_calls;
        const uint64_t raycast_total_before_us = m_stroke_profile.raycast_total_us;
        const uint64_t projection_started_us = PaintProfiling::timestamp_us();
        const uint64_t upstream_setup_us = profile_gpu_drag_upstream && projection_started_us >= gizmo_event_started_us ?
            projection_started_us - gizmo_event_started_us : 0;
        std::vector<std::vector<ProjectedMousePosition>> projected_mouse_positions_by_mesh =
            get_projected_mouse_positions(
                _mouse_position,
                projection_resolution_px,
                trafo_matrices,
                profile_gpu_drag_upstream ? &projection_profile : nullptr);
        const uint64_t projection_finished_us = PaintProfiling::timestamp_us();
        const uint64_t upstream_projection_us = profile_gpu_drag_upstream && projection_finished_us >= projection_started_us ?
            projection_finished_us - projection_started_us : 0;
        if (action == SLAGizmoEventType::Dragging && m_button_down != Button::None && m_paint_stroke_active)
            ++m_paint_drag_event_count;

        GpuPaintDragUpstreamProfileContext gpu_drag_profile;
        gpu_drag_profile.enabled = profile_gpu_drag_upstream;
        gpu_drag_profile.event_started_us = gizmo_event_started_us;
        gpu_drag_profile.raycast_calls_before = raycast_calls_before;
        gpu_drag_profile.raycast_total_before_us = raycast_total_before_us;
        gpu_drag_profile.event_gap_us = upstream_event_gap_us;
        gpu_drag_profile.setup_us = upstream_setup_us;
        gpu_drag_profile.projection_us = upstream_projection_us;
        gpu_drag_profile.projection_input_position_count = projection_profile.input_position_count;
        gpu_drag_profile.projection_raycast_position_count = projection_profile.raycast_position_count;
        gpu_drag_profile.projection_output_position_count = projection_profile.output_position_count;
        gpu_drag_profile.projection_closest_facet_count = projection_profile.closest_facet_count;

        m_last_mouse_click = Vec2d::Zero(); // only actual hits should be saved

        for (const std::vector<ProjectedMousePosition> &projected_mouse_positions : projected_mouse_positions_by_mesh) {
            assert(!projected_mouse_positions.empty());
            const int  mesh_idx                = projected_mouse_positions.front().mesh_idx;
            const bool dragging_while_painting = (action == SLAGizmoEventType::Dragging && m_button_down != Button::None);

            // Background navigation has no paint hit. Reject legacy edits only
            // after projection, before taking capture or changing any selector.
            const bool legacy_region_tool = m_tool_type == ToolType::SMART_FILL || m_tool_type == ToolType::BUCKET_FILL ||
                (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER);
            if (mesh_idx != -1 && legacy_region_tool && !gpu_paint_legacy_edit_allowed("legacy_region_input")) {
                reject_gpu_paint_legacy_edit_gesture();
                wxGetApp().plater()->get_notification_manager()->push_paint_issue(
                    NotificationType::GpuPaintOperationStatus,
                    _u8L("This stroke could not be applied. Save a copy of your project, then reopen the painting tool and try again."));
                return true;
            }

            // The mouse button click detection is enabled when there is a valid hit.
            // Missing the object entirely
            // shall not capture the mouse.
            if (mesh_idx != -1 && m_button_down == Button::None) {
                m_button_down = action == SLAGizmoEventType::LeftDown ? Button::Left : Button::Right;
                if (m_tool_type == ToolType::BRUSH &&
                    (m_cursor_type == TriangleSelector::CIRCLE || m_cursor_type == TriangleSelector::SPHERE ||
                     m_cursor_type == TriangleSelector::POINTER))
                    m_gpu_paint_brush_input_constraint.begin(_mouse_position, m_vertical_only, m_horizontal_only);
            }

            // In case we have no valid hit, we can return. The event will be stopped when
            // dragging while painting (to prevent scene rotations and moving the object)
            if (mesh_idx == -1) {
                finish_gpu_paint_drag_upstream_profile(gpu_drag_profile, mesh_idx, false);
                return dragging_while_painting;
            }

            const Transform3d &trafo_matrix               = trafo_matrices[mesh_idx];
            const Transform3d &trafo_matrix_not_translate = trafo_matrices_not_translate[mesh_idx];

            // Calculate direction from camera to the hit (in mesh coords):
            Vec3f camera_pos = (trafo_matrix.inverse() * camera.get_position()).cast<float>();

            assert(mesh_idx < int(m_triangle_selectors.size()));
            const TriangleSelector::ClippingPlane &clp = this->get_clipping_plane_in_volume_coordinates(trafo_matrix);
            if (m_tool_type == ToolType::SMART_FILL || m_tool_type == ToolType::BUCKET_FILL || (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::POINTER)) {
                if (!prepare_exact_legacy_selector_from_authority(
                        mesh_idx, "unsupported_fill_tool", true)) {
                    reject_gpu_paint_legacy_edit_gesture();
                    return true;
                }
                for(const ProjectedMousePosition &projected_mouse_position : projected_mouse_positions) {
                    assert(projected_mouse_position.mesh_idx == mesh_idx);
                    const Vec3f mesh_hit = projected_mouse_position.mesh_hit;
                    const int facet_idx = int(projected_mouse_position.facet_idx);
                    m_triangle_selectors[mesh_idx]->seed_fill_apply_on_triangles(new_state);
                    if (m_tool_type == ToolType::SMART_FILL)
                        m_triangle_selectors[mesh_idx]->seed_fill_select_triangles(mesh_hit, facet_idx, trafo_matrix_not_translate, clp, m_smart_fill_angle,
                                                                                       overhang_filter_angle(), true);
                    else if (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::POINTER)
                        // BBS: add infill_angle parameter
                        m_triangle_selectors[mesh_idx]->bucket_fill_select_triangles(mesh_hit, facet_idx, clp, -1.f, false, true);
                    else if (m_tool_type == ToolType::BUCKET_FILL)
                        // BBS: add infill_angle parameter
                        m_triangle_selectors[mesh_idx]->bucket_fill_select_triangles(mesh_hit, facet_idx, clp, m_smart_fill_angle, true, true);

                    accumulate_selector_stroke_profile(mesh_idx);
                    m_seed_fill_last_mesh_id = -1;
                }
            } else if (m_tool_type == ToolType::BRUSH) {
                assert(m_cursor_type == TriangleSelector::CursorType::CIRCLE || m_cursor_type == TriangleSelector::CursorType::SPHERE);

                const GpuPaintBrushPreviewResult gpu_preview_result =
                    dispatch_gpu_paint_brush_preview(
                        mesh_idx,
                        part_volumes[mesh_idx]->mesh(),
                        _mouse_position,
                        projected_mouse_positions,
                        camera_pos,
                        trafo_matrix,
                        clp,
                        new_state,
                        shift_down,
                        gpu_drag_profile);
                if (gpu_preview_result.handled)
                    continue;

                if (!prepare_exact_legacy_selector_from_authority(
                        mesh_idx, "gpu_preview_legacy_fallback", true)) {
                    reject_gpu_paint_legacy_edit_gesture();
                    return true;
                }

                GpuPaintBrushProjection projection;
                if (m_cursor_type == TriangleSelector::CIRCLE && gpu_paint_acceleration_enabled() &&
                    camera.get_type() == Camera::EType::Ortho)
                    projection = GpuPaintBrushProjection::orthographic(trafo_matrix, camera.get_dir_forward());
                if (projected_mouse_positions.size() == 1) {
                    const auto& first_position = projected_mouse_positions.front();
                    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(first_position.mesh_hit,
                        projection.cursor_source(first_position.mesh_hit, camera_pos), m_cursor_radius, m_cursor_type, trafo_matrix, clp);
                    m_triangle_selectors[mesh_idx]->select_patch(int(first_position.facet_idx), std::move(cursor), new_state, trafo_matrix_not_translate,
                                                                 m_triangle_splitting_enabled, overhang_filter_angle());
                    accumulate_selector_stroke_profile(mesh_idx);
                } else {
                    for (auto first_position_it = projected_mouse_positions.cbegin(); first_position_it != projected_mouse_positions.cend() - 1; ++first_position_it) {
                        auto second_position_it = first_position_it + 1;
                        std::unique_ptr<TriangleSelector::Cursor> cursor = TriangleSelector::DoublePointCursor::cursor_factory(
                            first_position_it->mesh_hit, second_position_it->mesh_hit,
                            projection.cursor_source(first_position_it->mesh_hit, camera_pos), m_cursor_radius, m_cursor_type, trafo_matrix, clp);
                        m_triangle_selectors[mesh_idx]->select_patch(int(first_position_it->facet_idx), std::move(cursor), new_state, trafo_matrix_not_translate, m_triangle_splitting_enabled,
                            overhang_filter_angle());
                        accumulate_selector_stroke_profile(mesh_idx);
                    }
                }
            }

            {
                std::vector<int> dirty_chunks;
                std::vector<int> dirty_source_facets;
                const bool has_render_change = consume_selector_changed_chunks(mesh_idx, true, dirty_chunks, &dirty_source_facets);
                if (! dirty_source_facets.empty()) {
                    sync_cpu_facet_state_mirror_dirty(mesh_idx, dirty_source_facets);
                    sync_gpu_paint_state_dirty(mesh_idx, dirty_source_facets);
                }
                request_selector_render_update(mesh_idx, dirty_chunks, dirty_source_facets, true, has_render_change);
            }

            m_last_mouse_click = _mouse_position;
            // An accepted CPU sample supersedes the deferred endpoint, just as
            // GPU dispatch does. Replaying it later fills curved strokes with chords.
            m_gpu_paint_deferred_mouse_pending = false;
        }

        return true;
    }

    if (action == SLAGizmoEventType::Moving && (m_tool_type == ToolType::SMART_FILL || m_tool_type == ToolType::BUCKET_FILL || (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::POINTER))) {
        if (m_triangle_selectors.empty())
            return false;

        // Triangle hover and drag must select at the same constrained point.
        // With no accepted stroke the constraint leaves free hover unchanged.
        if (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER)
            _mouse_position = m_gpu_paint_brush_input_constraint.project(_mouse_position);

        const Camera        &camera                       = wxGetApp().plater()->get_camera();
        const Selection     &selection                    = m_parent.get_selection();
        const ModelObject   *mo                           = m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        if (mo == nullptr)
            return false;

        // Precalculate transformations of individual meshes.
        std::vector<Transform3d> trafo_matrices;
        std::vector<Transform3d> trafo_matrices_not_translate;
        for (const ModelVolume *mv : mo->volumes)
            if (mv->is_model_part()) {
                trafo_matrices.emplace_back(get_painter_volume_transform(selection, *mo, *mv));
                trafo_matrices_not_translate.emplace_back(get_painter_volume_transform_no_offset(selection, *mo, *mv));
            }

        // Now "click" into all the prepared points and spill paint around them.
        update_raycast_cache(_mouse_position, camera, trafo_matrices);

        auto seed_fill_unselect_all = [this]() {
            for (auto &triangle_selector : m_triangle_selectors) {
                triangle_selector->seed_fill_unselect_all_triangles();
                triangle_selector->request_update_render_data();
            }
        };

#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (PageHoverTest::enabled() && m_tool_type == ToolType::BUCKET_FILL &&
            (m_smart_fill_angle < 0.f || PageHoverTest::cpu_page_predicates_enabled())) {
            if (!m_parent.make_current_for_postinit()) return false;
            PageHoverTest::move(this, m_rr.mesh_id, uint32_t(m_rr.facet), m_rr.hit);
            if (PageHoverTest::pending()) { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
            return true;
        }
#endif
        bool page_region_available = gpu_page_region_tool_available(m_rr.mesh_id);
        // Only initialize the actual hit. The contour renderer visits every
        // part, including untouched parts without a resident Page.
        if (page_region_available && m_rr.mesh_id >= 0 &&
            m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER) {
            if (!m_parent.make_current_for_postinit()) return false;
            page_region_available = prepare_gpu_page_triangle_source(m_rr.mesh_id) !=
                GpuPaintPageResidencyTransitionStatus::Rejected;
        }
        if (page_region_available) {
            if (!m_parent.make_current_for_postinit()) return false;
            if (m_seed_fill_last_mesh_id != -1) {
                seed_fill_unselect_all();
                m_seed_fill_last_mesh_id = -1;
            }
            if (auto* session = ensure_gpu_page_fill_session()) {
                session->move(m_rr.mesh_id, uint32_t(m_rr.facet), m_rr.hit);
                if (session->pending()) { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
            }
            return true;
        }
        if (m_rr.mesh_id == -1) {
            // Clear once on leaving the mesh; repeated misses retain empty contours.
            if (m_seed_fill_last_mesh_id != -1)
                seed_fill_unselect_all();
            m_seed_fill_last_mesh_id = -1;

            // In case we have no valid hit, we can return.
            return false;
        }

        // The mouse moved from one object's volume to another one. So it is needed to unselect all triangles selected by seed fill.
        if (m_seed_fill_last_mesh_id != -1 && m_rr.mesh_id != m_seed_fill_last_mesh_id)
            seed_fill_unselect_all();

        const Transform3d &trafo_matrix = trafo_matrices[m_rr.mesh_id];
        const Transform3d &trafo_matrix_not_translate = trafo_matrices_not_translate[m_rr.mesh_id];

        assert(m_rr.mesh_id < int(m_triangle_selectors.size()));
        const auto* hover_stroke = gpu_paint_stroke_mesh(m_rr.mesh_id);
        const auto* hover_render = m_gpu_paint_resources != nullptr ?
            m_gpu_paint_resources->mesh(m_rr.mesh_id) : nullptr;
        const auto hover_residency = hover_render != nullptr ?
            (hover_render->paged_store_residency != nullptr ?
                hover_render->paged_store_residency :
                hover_render->page_authority_residency_pending) : nullptr;
        const auto hover_owner = hover_residency != nullptr ?
            hover_residency->canonical_store_owner() : nullptr;
        if (hover_owner != nullptr) {
            const auto page = hover_owner->current_page_baseline();
            const bool page_source = page.valid() &&
                (page.page_authority ||
                 (page.receipt != nullptr && page.receipt->provenance() ==
                      GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection));
            const bool store_exact = page.valid() && hover_stroke != nullptr &&
                hover_stroke->sparse_hierarchy_store.initialized &&
                hover_stroke->sparse_hierarchy_store.store.revision() == page.revision &&
                (!page.compatibility_identity_available ||
                 hover_stroke->sparse_hierarchy_store.store.identity() == page.compatibility_identity);
            bool deferred = false;
            if (page_source && !store_exact &&
                !ensure_gpu_paint_region_store_projection(m_rr.mesh_id, &deferred)) {
                m_seed_fill_last_mesh_id = -1;
                if (deferred) {
                    m_parent.set_as_dirty();
                    m_parent.request_extra_frame();
                }
                return false;
            }
        }
        if (!prepare_exact_legacy_selector_from_authority(
                m_rr.mesh_id, "unsupported_fill_preview", false)) {
            m_seed_fill_last_mesh_id = -1;
            return false;
        }
        m_triangle_selectors[m_rr.mesh_id]->discard_gpu_fill_exact_snapshot();
        if (m_tool_type != ToolType::BUCKET_FILL)
            m_triangle_selectors[m_rr.mesh_id]->discard_gpu_fill_preview();
        const TriangleSelector::ClippingPlane &clp = this->get_clipping_plane_in_volume_coordinates(trafo_matrix);
        bool selection_changed = true;
        if (m_tool_type == ToolType::SMART_FILL)
            m_triangle_selectors[m_rr.mesh_id]->seed_fill_select_triangles(m_rr.hit, int(m_rr.facet), trafo_matrix_not_translate, clp, m_smart_fill_angle,
                                                                           overhang_filter_angle());
        else if (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CursorType::POINTER)
            selection_changed = m_triangle_selectors[m_rr.mesh_id]->update_bucket_fill_selection(m_rr.hit, int(m_rr.facet), clp, -1.f, false);
        else if (m_tool_type == ToolType::BUCKET_FILL)
            selection_changed = m_triangle_selectors[m_rr.mesh_id]->update_bucket_fill_selection(m_rr.hit, int(m_rr.facet), clp, m_smart_fill_angle, true, false, true);
        if (m_triangle_selectors[m_rr.mesh_id]->gpu_fill_preview_pending()) {
            // A stationary cursor must continue polling the private preparation.
            // Do not mark the mesh ready or expose its previous contour.
            m_seed_fill_last_mesh_id = -1;
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            return false;
        }
        if (selection_changed)
            m_triangle_selectors[m_rr.mesh_id]->request_update_render_data();
        m_seed_fill_last_mesh_id = m_rr.mesh_id;
        return true;
    }

    if ((action == SLAGizmoEventType::LeftUp || action == SLAGizmoEventType::RightUp)
      && m_button_down != Button::None) {
        // Only the button that began the accepted stroke can complete it.
        // An unrelated release must retain its capture and private working data.
        if (!gpu_paint_pointer_release_matches(m_button_down == Button::Right,
                action == SLAGizmoEventType::LeftUp, action == SLAGizmoEventType::RightUp))
            return true;
        if (m_gpu_paint_stroke_session.active &&
            m_gpu_paint_deferred_mouse_pending &&
            gpu_paint_requested_hierarchy_rollout_stage() ==
                GpuPaintHierarchyRolloutStage::HierarchyAuthority) {
            const Vec2d endpoint = m_gpu_paint_deferred_mouse_position;
            m_force_gpu_paint_endpoint_sample = true;
            gizmo_event(SLAGizmoEventType::Dragging, endpoint, shift_down,
                        alt_down, control_down);
            m_force_gpu_paint_endpoint_sample = false;
        }
        const int completed_gpu_paint_mesh_idx =
            m_gpu_paint_stroke_session.active ?
                m_gpu_paint_stroke_session.mesh_idx : -1;
        const bool gpu_stroke_was_active = m_gpu_paint_stroke_session.active;
        bool async_finalization_started = false;
        if (m_gpu_paint_stroke_session.active) {
            async_finalization_started =
                begin_gpu_paint_finalization(shift_down, m_button_down);
            if (!async_finalization_started) {
                if (m_gpu_paint_stroke_session.skipped_circle_position &&
                    m_gpu_paint_stroke_session.cpu_replay_samples.empty() &&
                    !m_gpu_paint_stroke_session.persistent_hierarchy_working_failed)
                    finish_gpu_paint_visibility_feedback(false);
                // An accepted GPU stroke can only publish its verified Page receipt.
                // Failure to seal discards private work without CPU replay or history.
                m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
                accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
                cancel_gpu_paint_preview_stroke();
            }
        }

        const auto commit_started = std::chrono::steady_clock::now();
        if (!async_finalization_started && !gpu_stroke_was_active) {
            // A matching release publishes the CPU stroke as one undo unit,
            // including right-button blockers and erase operations.
            wxString action_name = this->handle_snapshot_action_name(shift_down, m_button_down);
            const size_t snapshot_time_before =
                wxGetApp().plater()->get_active_snapshot_time();
            Plater::TakeSnapshot snapshot(wxGetApp().plater(), std::string(action_name.ToUTF8().data()), UndoRedo::SnapshotType::GizmoAction);
            // Preserve direction even when adjacent history states serialize
            // to identical paint content. A suppressed nested TakeSnapshot
            // does not advance the cursor and therefore is not a transition.
            const size_t snapshot_time_after =
                wxGetApp().plater()->get_active_snapshot_time();
            const uint64_t painted_volume_id =
                completed_gpu_paint_mesh_idx >= 0 &&
                static_cast<size_t>(completed_gpu_paint_mesh_idx) <
                    m_gpu_paint_history_volume_ids.size() ?
                    m_gpu_paint_history_volume_ids[
                        static_cast<size_t>(completed_gpu_paint_mesh_idx)] :
                    kSurfacePaintAuthorityInvalidVolumeId;
            if (snapshot_time_after > snapshot_time_before) {
                try {
                    // take_snapshot() replaces the active entry and, after an
                    // Undo branch, gives the captured pre-action state the
                    // fresh timestamp immediately before snapshot_time_after.
                    // Carry a proof for that state before dropping the old
                    // branch, then record this volume's new paint transition.
                    uint64_t preceding_paint_volume_id =
                        kSurfacePaintAuthorityInvalidVolumeId;
                    const auto preceding_transition =
                        m_gpu_paint_history_paint_snapshot_volumes.find(
                            snapshot_time_before);
                    if (preceding_transition !=
                        m_gpu_paint_history_paint_snapshot_volumes.end())
                        preceding_paint_volume_id =
                            preceding_transition->second;
                    m_gpu_paint_history_paint_snapshot_volumes.erase(
                        m_gpu_paint_history_paint_snapshot_volumes.lower_bound(
                            snapshot_time_before),
                        m_gpu_paint_history_paint_snapshot_volumes.end());
                    if (preceding_paint_volume_id !=
                        kSurfacePaintAuthorityInvalidVolumeId)
                        m_gpu_paint_history_paint_snapshot_volumes
                            .insert_or_assign(snapshot_time_after - 1u,
                                              preceding_paint_volume_id);
                    if (painted_volume_id !=
                        kSurfacePaintAuthorityInvalidVolumeId)
                        m_gpu_paint_history_paint_snapshot_volumes
                            .insert_or_assign(snapshot_time_after,
                                              painted_volume_id);
                    while (m_gpu_paint_history_paint_snapshot_volumes.size() >
                           kSurfacePaintDefaultHistoryHorizon + 1u)
                        m_gpu_paint_history_paint_snapshot_volumes.erase(
                            m_gpu_paint_history_paint_snapshot_volumes.begin());
                } catch (...) {
                    // Direction metadata is an optimization/proof only. On
                    // allocation failure equal-token history fails closed.
                }
            }
            m_gpu_paint_history_reconcile_progress = {};
            m_gpu_paint_history_snapshot_time = snapshot_time_after;
            m_gpu_paint_history_snapshot_time_valid = true;
            update_model_object();
        // Preserve the release branch project-modification tracking after a
        // completed paint action creates its model snapshot.
        if (dynamic_cast<GLGizmoSeam*>(this)) {
            AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
                .mark_modified(AnalyticsDataUploadManager::ModelModifyType::ZSEAM_PAINT);
        } else {
            AnalyticsDataUploadManager::ProjectModificationTracker::getInstance()
                .mark_modified(AnalyticsDataUploadManager::ModelModifyType::SUPPORT_PAINT);
        }
        }
        const uint64_t commit_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - commit_started).count());
        if (m_paint_stroke_active && !async_finalization_started)
            finish_stroke_profile(action == SLAGizmoEventType::LeftUp ? "left_up" : "right_up", commit_us);

        m_gpu_paint_brush_input_constraint.reset();
        m_button_down = Button::None;
        m_last_mouse_click = Vec2d::Zero();
        m_gpu_paint_deferred_mouse_position = Vec2d::Zero();
        m_gpu_paint_deferred_mouse_pending = false;
        m_force_gpu_paint_endpoint_sample = false;
        return true;
    }

    return false;
}

bool GLGizmoPainterBase::on_mouse(const wxMouseEvent &mouse_event)
{
    if ((mouse_event.Dragging() || mouse_event.GetWheelRotation() != 0) &&
        m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::CIRCLE && gpu_paint_acceleration_enabled())
        invalidate_raycast_cache();
    // Reject new gestures before either specialized queue handler can allocate.
    if (filter_gpu_paint_input(mouse_event)) {
        // Canvas retains navigation through Up even if this operation completes.
        if (gpu_paint_input_activity().busy() &&
            (mouse_event.LeftDown() || mouse_event.LeftDClick() ||
             mouse_event.RightDown() || mouse_event.RightDClick() || mouse_event.Dragging()))
            return false;
        return true;
    }
    const auto input_activity = gpu_paint_input_activity();
    if (input_activity.busy() && input_activity.capturing_buttons == 0u) {
        m_gpu_paint_cursor_hover_motion_active = false;
        return false; // Camera navigation and owner-thread progress remain live.
    }
    // Camera/brush input gets first use of CPU and memory bandwidth. Hover
    // alone does not starve optional work. Check before specialized handlers.
    if (mouse_event.Dragging() || mouse_event.GetWheelRotation() != 0 ||
        mouse_event.LeftDown() || mouse_event.RightDown() || mouse_event.MiddleDown() ||
        mouse_event.LeftUp() || mouse_event.RightUp() || mouse_event.MiddleUp())
        m_gpu_paint_background_work->pause_for_ms(250u);
    if (m_gpu_paint_entry_conversion_active || m_gpu_paint_entry_abort_pending) return true;
    if (m_gpu_paint_history_reconcile_retry_pending) return false;
    // MMU disables right-button paint. Keep its Down/double-click/Up on the
    // navigation route before native capture, legacy rejection or redo changes.
    // An accepted left gesture still owns its capture through the matching Up.
    if (gpu_paint_pointer_navigation_only(
            mouse_event.RightDown() || mouse_event.RightDClick() || mouse_event.RightUp(),
            int(get_right_button_state_type()), m_gpu_region_pointer_capture ||
                m_gpu_paint_queue.capturing != 0u || m_button_down != Button::None))
        return false;
    if (handle_gpu_region_mouse(mouse_event)) return true;
    if (m_gpu_page_fill_session && (mouse_event.LeftDown() || mouse_event.LeftDClick() ||
        mouse_event.RightDown() || mouse_event.RightDClick() || mouse_event.Dragging()) &&
        m_parent.make_current_for_postinit())
        m_gpu_page_fill_session->cancel();
    if (handle_gpu_paint_queue_mouse(mouse_event)) return true;
    // wxCoord == int --> wx/types.h
    Vec2i32 mouse_coord(mouse_event.GetX(), mouse_event.GetY());
    Vec2d mouse_pos = mouse_coord.cast<double>();

    if (gpu_paint_finalization_active()) {
        m_gpu_paint_cursor_hover_motion_active = false;
        // The stroke is sealed at LeftUp. Let Canvas use its configured mouse
        // scheme for rotation/pan; wants_canvas_navigation_only() prevents these
        // same gestures from selecting or moving a model. gizmo_event() still
        // rejects new painting while this transaction is being finalized.
        return false;
    }

    if (!mouse_event.Moving())
        m_gpu_paint_cursor_hover_motion_active = false;

    if (mouse_event.Moving()) {
        if (m_button_down == Button::None && !m_paint_stroke_active &&
            m_tool_type == ToolType::BRUSH &&
            (m_cursor_type == TriangleSelector::CursorType::CIRCLE ||
             m_cursor_type == TriangleSelector::CursorType::SPHERE)) {
            m_gpu_paint_cursor_hover_motion_active = true;
        }
        gizmo_event(SLAGizmoEventType::Moving, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), false);
        return false;
    }

    // when control is down we allow scene pan and rotation even when clicking
    // over some object
    bool control_down           = mouse_event.CmdDown();
    bool grabber_contains_mouse = (get_hover_id() != -1);

    const Selection &selection = m_parent.get_selection();
    int selected_object_idx = selection.get_object_idx();
    if (mouse_event.LeftDown() || mouse_event.LeftDClick()) {
        if ((!control_down || grabber_contains_mouse) &&            
            gizmo_event(SLAGizmoEventType::LeftDown, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), false))
            // the gizmo got the event and took some action, there is no need
            // to do anything more
            return true;
    } else if (mouse_event.RightDown()){
        if (!control_down && selected_object_idx != -1 &&
            gizmo_event(SLAGizmoEventType::RightDown, mouse_pos, false, false, false)) 
            // event was taken care of
            return true;
    } else if (mouse_event.Dragging()) {
        if (m_parent.get_move_volume_id() != -1)
            // don't allow dragging objects with the Sla gizmo on
            return true;
        if (!control_down && gizmo_event(SLAGizmoEventType::Dragging,
                                         mouse_pos, mouse_event.ShiftDown(),
                                         mouse_event.AltDown(), false)) {
            // the gizmo got the event and took some action, no need to do
            // anything more here
            m_parent.set_as_dirty();
            return true;
        }
        if(control_down && (mouse_event.LeftIsDown() || mouse_event.RightIsDown()))
        {
            // CTRL has been pressed while already dragging -> stop current action
            if (mouse_event.LeftIsDown())
                gizmo_event(SLAGizmoEventType::LeftUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), true);
            else if (mouse_event.RightIsDown())
                gizmo_event(SLAGizmoEventType::RightUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), true);
            return false;
        }
    } else if (mouse_event.LeftUp()) {
        if (!m_parent.is_mouse_dragging()) {
            // in case SLA/FDM gizmo is selected, we just pass the LeftUp
            // event and stop processing - neither object moving or selecting
            // is suppressed in that case
            gizmo_event(SLAGizmoEventType::LeftUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), control_down);
            return true;
        }
    } else if (mouse_event.RightUp()) {
        if (!m_parent.is_mouse_dragging()) {
            gizmo_event(SLAGizmoEventType::RightUp, mouse_pos, mouse_event.ShiftDown(), mouse_event.AltDown(), control_down);
            return true;
        }
    }
    return false;
}

bool GLGizmoPainterBase::gpu_paint_cursor_hover_motion_preview_active()
{
    if (m_button_down != Button::None || m_paint_stroke_active ||
        m_tool_type != ToolType::BRUSH ||
        (m_cursor_type != TriangleSelector::CursorType::CIRCLE &&
         m_cursor_type != TriangleSelector::CursorType::SPHERE)) {
        m_gpu_paint_cursor_hover_motion_active = false;
        return false;
    }

    return m_gpu_paint_cursor_hover_motion_active;
}

void GLGizmoPainterBase::update_raycast_cache(const Vec2d& mouse_position,
                                              const Camera& camera,
                                              const std::vector<Transform3d>& trafo_matrices) const
{
    // Page region tools also depend on mutable paint data and still require a fresh query.
    bool reuse_screen_position = m_tool_type == ToolType::GAP_FILL || !gpu_page_region_tool_available();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    reuse_screen_position = reuse_screen_position && !PageHoverTest::enabled();
#endif
    const Matrix4d view_projection = camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix();
    const ClippingPlane* clipping_plane = m_c->object_clipper()->get_clipping_plane();
    const auto clip = clipping_plane ? clipping_plane->get_data() : std::array<double, 4>{};
    if (reuse_screen_position && m_rr.valid && m_rr.mouse_position == mouse_position &&
        m_rr.viewport == camera.get_viewport() && m_rr.view_projection == view_projection &&
        m_rr.clipping_plane == clip &&
        std::equal(m_rr.transforms.begin(), m_rr.transforms.end(), trafo_matrices.begin(), trafo_matrices.end(),
                   [](const Transform3d& a, const Transform3d& b) { return a.matrix() == b.matrix(); })) {
        accumulate_raycast_stroke_profile(0, m_rr.mesh_id == -1 ? 0 : 1, true);
        return;
    }

    const uint64_t raycast_started_us = PaintProfiling::timestamp_us();
    int hit_mesh_count = 0;

    Vec3f normal =  Vec3f::Zero();
    Vec3f hit = Vec3f::Zero();
    size_t facet = 0;
    Vec3f closest_hit = Vec3f::Zero();
    double closest_hit_squared_distance = std::numeric_limits<double>::max();
    size_t closest_facet = 0;
    int closest_hit_mesh_id = -1;

    // Cast a ray on all meshes, pick the closest hit and save it for the respective mesh.
    const auto raycasters = m_c->raycaster()->raycasters();
    if (raycasters.size() != trafo_matrices.size()) {
        invalidate_raycast_cache();
        m_rr.mesh_id = -1;
        return;
    }
    for (int mesh_id = 0; mesh_id < int(trafo_matrices.size()); ++mesh_id) {
        if (raycasters[mesh_id]->unproject_on_mesh(
                   mouse_position,
                   trafo_matrices[mesh_id],
                   camera,
                   hit,
                   normal,
                   clipping_plane,
                   &facet,
                   m_parent.get_canvas_type() != GLCanvas3D::CanvasAssembleView))
        {
            ++hit_mesh_count;
            // In case this hit is clipped, skip it.
            if (is_mesh_point_clipped(hit.cast<double>(), trafo_matrices[mesh_id]))
                continue;

            // Is this hit the closest to the camera so far?
            double hit_squared_distance = (camera.get_position()-trafo_matrices[mesh_id]*hit.cast<double>()).squaredNorm();
            if (hit_squared_distance < closest_hit_squared_distance) {
                closest_hit_squared_distance = hit_squared_distance;
                closest_facet = facet;
                closest_hit_mesh_id = mesh_id;
                closest_hit = hit;
            }
        }
    }

    if (reuse_screen_position) {
        m_rr.transforms = trafo_matrices;
        m_rr.view_projection = view_projection;
        m_rr.viewport = camera.get_viewport();
        m_rr.clipping_plane = clip;
    }
    m_rr.mouse_position = mouse_position;
    m_rr.mesh_id = closest_hit_mesh_id;
    m_rr.hit = closest_hit;
    m_rr.facet = closest_facet;
    m_rr.valid = reuse_screen_position;
    const uint64_t raycast_finished_us = PaintProfiling::timestamp_us();
    accumulate_raycast_stroke_profile(
        raycast_finished_us >= raycast_started_us ? raycast_finished_us - raycast_started_us : 0,
        hit_mesh_count,
        false);
}

bool GLGizmoPainterBase::on_is_activable() const
{
    const Selection& selection = m_parent.get_selection();

    if (wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() != ptFFF
        || !selection.is_single_full_instance()/* || wxGetApp().get_mode() == comSimple*/)
        return false;

    // BBS
#if 0
    // Check that none of the selected volumes is outside. Only SLA auxiliaries (supports) are allowed outside.
    const Selection::IndicesList& list = selection.get_volume_idxs();
    return std::all_of(list.cbegin(), list.cend(), [&selection](unsigned int idx) { return !selection.get_volume(idx)->is_outside; });
#else
    return true;
#endif
}

bool GLGizmoPainterBase::on_is_selectable() const
{
    //BBS
    /*return (wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() == ptFFF
         && wxGetApp().get_mode() != comSimple );*/
    return (wxGetApp().preset_bundle->printers.get_edited_preset().printer_technology() == ptFFF);
}


CommonGizmosDataID GLGizmoPainterBase::on_get_requirements() const
{
    return CommonGizmosDataID(
                int(CommonGizmosDataID::SelectionInfo)
              | int(CommonGizmosDataID::InstancesHider)
              | int(CommonGizmosDataID::Raycaster)
              | int(CommonGizmosDataID::ObjectClipper));
}

bool GLGizmoPainterBase::is_mouse_hit_in_imgui(const Vec2d& mouse) const
{
    return mouse.x() >= m_imgui_start_pos[0] && mouse.y() >= m_imgui_start_pos[1] &&
           mouse.x() <= m_imgui_end_pos[0] && mouse.y() <= m_imgui_end_pos[1];
}

void GLGizmoPainterBase::release_gpu_paint_entry_scene_cache()
{
    // The ordinary scene displays MMU colors. Other paint targets must keep
    // its Page display owner and proof available when they return to it.
    if (gpu_paint_acceleration_enabled() &&
        gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation)
        gpu_paint_release_scene_overlay_cache_for_painter();
    const int object_idx = m_parent.get_selection().get_object_idx();
    size_t retired = 0u;
    if (object_idx >= 0) {
        for (GLVolume* volume : m_parent.get_volumes().volumes) {
            if (!volume || volume->object_idx() != object_idx || volume->mmuseg_models.empty()) continue;
            volume->mmuseg_models.clear(); volume->mmuseg_ts = 0;
            ++retired;
        }
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_scene_cache_release reason=entry_ready retired_volumes=" << retired;
    });
}

void GLGizmoPainterBase::on_set_state()
{
    if (m_state == m_old_state)
        return;

    invalidate_raycast_cache();
    m_gpu_paint_cursor_hover_motion_active = false;
    m_gpu_height_preview_active = false;
    m_gpu_paint_input_gate.reset();

    if (m_state == On && m_old_state != On) {
        m_gpu_paint_brush_input_constraint.reset();
        m_gpu_paint_scene_handoff_requested = false;
        m_gpu_paint_entry_abort_pending = false;
        m_gpu_paint_entry_cpu_fallback = false;
        m_cpu_paint_stream_parts = 0;
        m_gpu_paint_page_display_recovery_notified = false;
        m_gpu_paint_page_display_recovery_mesh_idx = -1;
        m_gpu_paint_page_display_recovery_clear_wait_id = 0u;
        wxGetApp().plater()->get_notification_manager()->clear_paint_feedback();
        m_gpu_paint_resources_dirty = true;
        if (m_gpu_paint_config.gpu_first_enabled && m_gpu_paint_stroke_config.gpu_stroke_enabled &&
            m_parent.make_current_for_postinit() && m_gpu_paint_acceleration.available())
            begin_gpu_paint_conversion(true);
        // Direct CPU entry can still fail while building its selectors in data_changed().
        if (!m_gpu_paint_entry_conversion_active && gpu_paint_acceleration_enabled())
            finish_gpu_paint_entry_transaction(true);
        // Snapshot reduction may have coalesced actions while this gizmo was
        // closed. Do not carry transition proofs across that boundary.
        m_gpu_paint_history_paint_snapshot_volumes.clear();
        m_gpu_paint_history_reconcile_progress = {};
        m_gpu_paint_scene_publication_proofs.clear();
        // Keep the last complete scene geometry until entry succeeds. A budget
        // rejection can then return to the scene without expanding it again.
        // Ordinary CPU-only opening retains its original eager retirement.
        if (!m_gpu_paint_entry_conversion_active)
            release_gpu_paint_entry_scene_cache();
        on_opening();
        // Establish the application cursor paired with the reopened Model.
        // Store history may survive close/reopen, while direction never does.
        m_gpu_paint_history_snapshot_time =
            wxGetApp().plater()->get_active_snapshot_time();
        m_gpu_paint_history_snapshot_time_valid = true;

        const Selection& selection = m_parent.get_selection();
        //Camera& camera = wxGetApp().plater()->get_camera();
        //Vec3d rotate_target = selection.get_bounding_box().center();
        //rotate_target(2) = 0.f;
        //Vec3d position = camera.get_position();
        //camera.set_target(rotate_target);
        //camera.look_at(position, rotate_target, Vec3d::UnitZ());
    }
    if (m_state == Off && m_old_state != Off) {
        // Refuse before cancelling/publishing anything: a partial close cannot
        // safely retire the retained selector GL owners.
        if (!m_parent.make_current_for_postinit()) {
            m_state = m_old_state;
            return;
        }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        PageHoverTest::release(this);
#endif
        if (m_gpu_page_gap_session) m_gpu_page_gap_session->release();
        if (m_gpu_page_fill_session) m_gpu_page_fill_session->release();
        cancel_gpu_paint_idle_cold_history("painter_close");
        // Even a precomputed close can leave the ordinary scene's colour
        // resources cold. Keep (or open) the progress UI through its first
        // complete presented frame, while retiring painter owners as before.
        if (!m_gpu_paint_entry_abort_pending &&
            (gpu_paint_scene_handoff_pending() || m_gpu_paint_scene_handoff_requested))
            begin_gpu_paint_scene_handoff(true);
        else
            finish_gpu_paint_conversion();
        m_gpu_paint_scene_handoff_requested = false;
        // A synchronous committed sequence needs no drain, but a live GPU
        // working transaction must be cancelled before selector/model owners
        // are released. Committed Store history remains available for reopen.
        close_gpu_paint_transaction_state();
        // we are actually shutting down
        on_shutdown();
        // The committed Store/annotation now belongs to the project. Retire
        // every painter-only GL and CPU derivative while the GL context is
        // current; reopening rebuilds them from that durable project value.
        const size_t released_meshes = m_gpu_paint_resources ?
            m_gpu_paint_resources->mesh_count() : 0u;
        // The scene needs only these scalar publication proofs after the
        // painter's model-sized Phase-1 owners are destroyed. A changed live
        // annotation timestamp rejects the proof on the next scene frame.
        m_gpu_paint_scene_publication_proofs.clear();
        try {
            if (Plater* plater = wxGetApp().plater()) {
                const Model& model = plater->model();
                for (const auto& stroke : m_gpu_paint_stroke_resources) {
                    if (!stroke.sparse_hierarchy_store.initialized ||
                        !stroke.authority_mesh_hash_valid)
                        continue;
                    const auto& store = stroke.sparse_hierarchy_store.store;
                    for (const ModelObject* object : model.objects) {
                        if (object == nullptr) continue;
                        for (const ModelVolume* volume : object->volumes) {
                            if (volume == nullptr ||
                                volume->id().id != stroke.authority_mesh_hash_volume_id)
                                continue;
                            const FacetsAnnotation& annotation =
                                gpu_paint_target_annotation(*volume);
                            if (stroke.hierarchy_compatibility.published_value_matches(
                                    volume->id().id, store.revision(),
                                    store.identity(), stroke.authority_mesh_hash,
                                    annotation)) {
                                m_gpu_paint_scene_publication_proofs[volume->id().id] = {
                                    model.id().id, annotation.timestamp(),
                                    stroke.hierarchy_compatibility.published_annotation_token()};
                                auto* mesh = m_gpu_paint_resources ?
                                    m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
                                if (mesh && mesh->paged_store_residency && gpu_paint_scene_handoff_pending() &&
                                    gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation) {
                                    const auto value = mesh->paged_store_residency->page_baseline();
                                    // Unchanged Store-origin closes need no Page
                                    // conversion; its existing receipt is the proof.
                                    if (value.valid() && value.compatibility_identity_available &&
                                        value.revision == store.revision() &&
                                        value.compatibility_identity == store.identity())
                                        gpu_paint_record_compact_scene_publication(m_parent, model, *object,
                                            *volume, stroke.authority_mesh_hash, value, store.identity(),
                                            stroke.hierarchy_compatibility.published_annotation_token());
                                    gpu_paint_transfer_compact_to_scene(m_parent, model, *object, *volume,
                                        stroke.authority_mesh_hash, store.revision(), store.identity(),
                                        stroke.hierarchy_compatibility.published_annotation_token(), *mesh);
                                }
                            }
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            m_gpu_paint_scene_publication_proofs.clear();
        }
        release_gpu_paint_mesh_resources();
        m_gpu_paint_stroke_pipeline.reset();
        m_gpu_paint_renderer.reset();
        m_gpu_paint_resources.reset();
        m_cpu_facet_state_mirror.reset();
        m_old_mo_id = -1;
        m_gpu_paint_context_retry_serializing = false;
        // Selectors retain pointers into PaintBVH. Destroy them first, then
        // release the large chunk/raycast tree and per-stroke chunk buffers.
        m_triangle_selectors.clear();
        m_paint_bvh.reset();
        reset_stroke_chunk_buffers();
        // A failed CPU entry closes before the selector checkpoint is committed.
        if (m_gpu_paint_entry_transaction && !gpu_paint_acceleration_enabled())
            finish_gpu_paint_entry_transaction(false);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_painter_close_release result=complete"
                << " released_meshes=" << released_meshes
                << " painter_gl_names_retired=1 painter_bvh_retired=1"
                << " scene_publication_proofs="
                << m_gpu_paint_scene_publication_proofs.size()
                << " project_paint_truth_unchanged=1";
        });

        //Camera& camera = wxGetApp().plater()->get_camera();
        //camera.look_at(camera.get_position(), m_previous_target, Vec3d::UnitZ());
        //camera.set_target(m_previous_target);
        //camera.recover_from_free_camera();
    }
    m_old_state = m_state;
}



void GLGizmoPainterBase::on_load(cereal::BinaryInputArchive&)
{
    // We should update the gizmo from current ModelObject, but it is not
    // possible at this point. That would require having updated selection and
    // common gizmos data, which is not done at this point. Instead, save
    // a flag to do the update in set_painter_gizmo_data, which will be called
    // soon after.
    m_schedule_update = true;
}

TriangleSelector::ClippingPlane GLGizmoPainterBase::get_clipping_plane_in_volume_coordinates(const Transform3d &trafo) const {
    const ::Slic3r::GUI::ClippingPlane *const clipping_plane = m_c->object_clipper()->get_clipping_plane();
    if (clipping_plane == nullptr || !clipping_plane->is_active())
        return {};

    const Vec3d  clp_normal = clipping_plane->get_normal();
    const double clp_offset = clipping_plane->get_offset();

    const Transform3d trafo_normal = Transform3d(trafo.linear().transpose());
    const Transform3d trafo_inv    = trafo.inverse();

    Vec3d point_on_plane             = clp_normal * clp_offset;
    Vec3d point_on_plane_transformed = trafo_inv * point_on_plane;
    Vec3d normal_transformed         = trafo_normal * clp_normal;
    auto offset_transformed          = float(point_on_plane_transformed.dot(normal_transformed));

    return TriangleSelector::ClippingPlane({float(normal_transformed.x()), float(normal_transformed.y()), float(normal_transformed.z()), offset_transformed});
}

void GLGizmoPainterBase::reset_section_view()
{
    // Restore the full model and align the next section with the current camera.
    m_c->object_clipper()->set_position_by_ratio(0., false);
    if (m_gpu_page_fill_session && m_parent.make_current_for_postinit())
        m_gpu_page_fill_session->cancel();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

bool GLGizmoPainterBase::render_section_view_slider(float& ratio, float left, float width,
                                                   const wxString& label, const wxString& reset_label)
{
    const auto record_item = [](const char* id, bool selected = false) {
        if (Test::enable_test) {
            const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            const bool enabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) == 0;
            Test::gpu_paint_test_record_ui_rect(id, a.x, a.y, b.x, b.y, enabled, selected);
        }
    };

    if (ratio == 0.f) {
        ImGui::AlignTextToFramePadding();
        m_imgui->text(label);
    } else {
        if (m_imgui->button(reset_label)) {
            wxGetApp().CallAfter([this] {
                if (get_state() == On)
                    reset_section_view();
            });
        }
        record_item("section.reset");
    }

    ImGui::SameLine(left);
    ImGui::PushItemWidth(width);
    const bool changed = m_imgui->bbl_slider_float_style("##clp_dist", &ratio, 0.f, 1.f, "%.2f", 1.0f, true);
    record_item("section.slider", ratio > 0.f);
    return changed;
}

bool GLGizmoPainterBase::cp_drag_float(const char* label, float* v, float v_stride, float v_min, float v_max, const char* format)
{
    const float item_width = m_imgui->get_slider_icon_size().x * 2.0;
    ImGui::PushItemWidth(item_width);
    double d          = *v;
    bool   drag_input = m_parent.draw_input_double(label, &d, v_stride, Vec2d(item_width, 10));
    *v                = d;
    return drag_input;
}

ColorRGBA TriangleSelectorGUI::enforcers_color = {0.5f, 1.f, 0.5f, 1.f};
ColorRGBA TriangleSelectorGUI::blockers_color  = {1.f, 0.5f, 0.5f, 1.f};

ColorRGBA TriangleSelectorGUI::get_seed_fill_color(const ColorRGBA& base_color)
{
    // BBS
    return {
        base_color.r() * 1.25f < 1.f ? base_color.r() * 1.25f : 1.f,
        base_color.g() * 1.25f < 1.f ? base_color.g() * 1.25f : 1.f,
        base_color.b() * 1.25f < 1.f ? base_color.b() * 1.25f : 1.f,
        1.f};
}

void TriangleSelectorGUI::render(ImGuiWrapper* imgui, const Transform3d& matrix, bool render_contour)
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    if (m_update_render_data) {
        update_render_data();
        m_update_render_data = false;
    }

    auto* shader = wxGetApp().get_current_shader();
    if (! shader)
        return;
    assert(shader->get_name() == "gouraud" || shader->get_name() == "mm_gouraud");

    for (auto iva : {std::make_pair(&m_iva_enforcers, enforcers_color),
                     std::make_pair(&m_iva_blockers, blockers_color)}) {
        iva.first->set_color(iva.second);
        iva.first->render();
    }

    for (auto& iva : m_iva_seed_fills) {
        size_t           color_idx = &iva - &m_iva_seed_fills.front();
        const ColorRGBA& color     = TriangleSelectorGUI::get_seed_fill_color(color_idx == 1 ? enforcers_color :
            color_idx == 2 ? blockers_color :
            GLVolume::NEUTRAL_COLOR);
        iva.set_color(color);
        iva.render();
    }

    if (render_contour)
        render_paint_contour(matrix);

#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
    if (imgui)
        render_debug(imgui);
    else
        assert(false); // If you want debug output, pass ptr to ImGuiWrapper.
#endif
}

void TriangleSelectorGUI::update_render_data()
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    ensure_state_materialized();
    int              enf_cnt = 0;
    int              blc_cnt = 0;
    std::vector<int> seed_fill_cnt(m_iva_seed_fills.size(), 0);

    for (auto* iva : { &m_iva_enforcers, &m_iva_blockers }) {
        iva->reset();
    }

    for (auto& iva : m_iva_seed_fills) {
        iva.reset();
    }

    GLModel::Geometry iva_enforcers_data;
    iva_enforcers_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };
    GLModel::Geometry iva_blockers_data;
    iva_blockers_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };
    std::array<GLModel::Geometry, 3> iva_seed_fills_data;
    for (auto& data : iva_seed_fills_data)
        data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };

    // small value used to offset triangles along their normal to avoid z-fighting
    static const float offset = 0.001f;

    for (const Triangle &tr : m_triangles) {
        if (!tr.valid() || tr.is_split() || (tr.get_state() == EnforcerBlockerType::NONE && !tr.is_selected_by_seed_fill()))
            continue;

        int tr_state = int(tr.get_state());
        GLModel::Geometry &iva = tr.is_selected_by_seed_fill()                   ? iva_seed_fills_data[tr_state] :
                                 tr.get_state() == EnforcerBlockerType::ENFORCER ? iva_enforcers_data :
                                                                                   iva_blockers_data;
        int                  &cnt = tr.is_selected_by_seed_fill()                   ? seed_fill_cnt[tr_state] :
                                    tr.get_state() == EnforcerBlockerType::ENFORCER ? enf_cnt :
                                                                                      blc_cnt;
        const Vec3f          &v0  = m_vertices[tr.verts_idxs[0]].v;
        const Vec3f          &v1  = m_vertices[tr.verts_idxs[1]].v;
        const Vec3f          &v2  = m_vertices[tr.verts_idxs[2]].v;
        //FIXME the normal may likely be pulled from m_triangle_selectors, but it may not be worth the effort
        // or the current implementation may be more cache friendly.
        const Vec3f           n   = (v1 - v0).cross(v2 - v1).normalized();
        // small value used to offset triangles along their normal to avoid z-fighting
        const Vec3f    offset_n   = offset * n;
        iva.add_vertex(v0 + offset_n, n);
        iva.add_vertex(v1 + offset_n, n);
        iva.add_vertex(v2 + offset_n, n);
        iva.add_triangle((unsigned int)cnt, (unsigned int)cnt + 1, (unsigned int)cnt + 2);
        cnt += 3;
    }

    if (!iva_enforcers_data.is_empty())
        m_iva_enforcers.init_from(std::move(iva_enforcers_data));
    if (!iva_blockers_data.is_empty())
        m_iva_blockers.init_from(std::move(iva_blockers_data));
    for (size_t i = 0; i < m_iva_seed_fills.size(); ++i) {
        if (!iva_seed_fills_data[i].is_empty())
            m_iva_seed_fills[i].init_from(std::move(iva_seed_fills_data[i]));
    }

    update_paint_contour();
}

// BBS
bool TrianglePatch::is_fragment() const
{
    return this->area < TriangleSelectorPatch::gap_area;
}

ColorRGBA TrianglePatch::render_color(const std::vector<ColorRGBA>& palette) const
{
    const bool fragment = is_fragment() && !neighbor_types.empty();
    const size_t index = size_t(fragment ? *neighbor_types.begin() : type);
    if (index >= palette.size()) {
        // Preserve geometry and paint IDs even if a palette update is late.
        static thread_local bool reported = false;
        if (!reported) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=cpu_paint_palette_fallback index=" << index << " palette_size=" << palette.size()
                    << " fragment=" << fragment;
            });
            reported = true;
        }
        return palette.empty() ? ColorRGBA{} : palette.front();
    }
    ColorRGBA color = palette[index];
    if (fragment)
        color.a(0.85f);
    return color;
}

float TriangleSelectorPatch::gap_area = TriangleSelectorPatch::GapAreaMin;

void TriangleSelectorPatch::set_stream_display(bool stream)
{
    if (m_stream_display != stream) {
        m_stream_display = stream;
        request_update_render_data(true);
    }
}

void TriangleSelectorPatch::render(ImGuiWrapper* imgui, const Transform3d& matrix, bool render_contour)
{
    if (source_geometry_deferred()) return;
    const bool wireframe = m_need_wireframe && wxGetApp().plater()->is_wireframe_enabled() &&
                           wxGetApp().plater()->is_show_wireframe();
    // Layout belongs to this selector. A global flag misses other volumes.
    if (m_wireframe != wireframe)
        request_update_render_data(true);
    if (m_update_render_data) {
        update_render_data();
        m_update_render_data = false;
    }

    auto* shader = wxGetApp().get_current_shader();
    if (!shader)
        return;
    assert(shader->get_name() == "gouraud" || shader->get_name() == "mm_gouraud");
    shader->set_uniform("show_wireframe", m_wireframe);
    const GLint position = shader->get_attrib_location("v_position");
    const GLint barycentric = shader->get_attrib_location("v_barycentric");
    const GLsizei stride = (m_wireframe ? 6 : 3) * sizeof(float);
    std::vector<float> scratch;
    for (size_t i = 0; i < m_batches.size(); ++i) {
        const auto& batch = m_batches[i];
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, m_vertices_VBO_ids[m_streaming ? 0 : i]));
        if (m_streaming)
            upload_batch(batch, scratch);
        if (position != -1) {
            glsafe(::glVertexAttribPointer(position, 3, GL_FLOAT, GL_FALSE, stride, nullptr));
            glsafe(::glEnableVertexAttribArray(position));
        }
        if (barycentric != -1) {
            // AMD Vega needs the attribute enabled even when the shader ignores
            // it. Alias XYZ in that case so every vertex fetch remains in bounds.
            const auto offset = m_wireframe ? 3 * sizeof(float) : 0;
            glsafe(::glVertexAttribPointer(barycentric, 3, GL_FLOAT, GL_FALSE, stride,
                                           reinterpret_cast<const void*>(offset)));
            glsafe(::glEnableVertexAttribArray(barycentric));
        }

        GLint first = 0;
        for (const auto& range : batch.ranges) {
            const TrianglePatch& patch = m_triangle_patches[range.patch];
            shader->set_uniform("uniform_color", adjust_color_for_rendering(patch.render_color(m_ebt_colors)));
            // Every leaf contributes exactly three consecutive vertices.
            const GLsizei count = GLsizei(range.count * 3);
            glsafe(::glDrawArrays(GL_TRIANGLES, first, count));
            first += count;
        }
        if (m_streaming) {
            // Retire this draw before replacing the storage. Otherwise a
            // driver can keep every renamed batch alive at once.
            GLsync fence = glFenceSync ? ::glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) : nullptr;
            const auto status = fence ?
                ::glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull) : GL_WAIT_FAILED;
            if (fence) glsafe(::glDeleteSync(fence));
            if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
                glsafe(::glFinish());
        }
    }
    if (position != -1)
        glsafe(::glDisableVertexAttribArray(position));
    if (barycentric != -1)
        glsafe(::glDisableVertexAttribArray(barycentric));
    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));

    if (render_contour)
        render_paint_contour(matrix);
}

void TriangleSelectorPatch::update_triangles_per_type()
{
    if (source_geometry_deferred()) return;
    ensure_state_materialized();
    std::array<size_t, size_t(EnforcerBlockerType::ExtruderMax) + 1u> leaf_counts{};
    for (const auto& triangle : m_triangles) {
        if (triangle.valid() && !triangle.is_split())
            ++leaf_counts[size_t(triangle.get_state())];
    }
    m_triangle_patches.resize(leaf_counts.size());
    for (size_t i = 0; i < leaf_counts.size(); ++i) {
        m_triangle_patches[i].type = EnforcerBlockerType(i);
        m_triangle_patches[i].facet_indices.reserve(leaf_counts[i]);
    }
    for (size_t i = 0; i < m_triangles.size(); ++i) {
        const auto& triangle = m_triangles[i];
        if (triangle.valid() && !triangle.is_split())
            m_triangle_patches[size_t(triangle.get_state())].facet_indices.push_back(int(i));
    }
}

void TriangleSelectorPatch::update_selector_triangles()
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    ensure_state_materialized();
    for (TrianglePatch& patch : m_triangle_patches) {
        if (!patch.is_fragment() || patch.neighbor_types.empty())
            continue;

        EnforcerBlockerType type = *patch.neighbor_types.begin();
        for (int facet_idx : patch.facet_indices) {
            Triangle& triangle = m_triangles[facet_idx];
            if (triangle.get_state() != type) {
                mark_paint_source_facet_changed(triangle.source_triangle);
                triangle.set_state(type);
            }
        }
    }
}

void TriangleSelectorPatch::update_triangles_per_patch()
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    ensure_state_materialized();
    if (update_triangles_per_patch_gpu())
        return;
    // Original CPU traversal remains the exact fallback.

    auto [neighbors, neighbors_propagated] = this->precompute_all_neighbors();
    std::vector<bool>  visited(m_triangles.size(), false);

    auto get_all_touching_triangles = [this](int facet_idx, const Vec3i32& neighbors, const Vec3i32& neighbors_propagated) -> std::vector<int> {
        assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));
        assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
        std::vector<int> touching_triangles;
        Vec3i32            vertices = { m_triangles[facet_idx].verts_idxs[0], m_triangles[facet_idx].verts_idxs[1], m_triangles[facet_idx].verts_idxs[2] };
        append_touching_subtriangles(neighbors(0), vertices(1), vertices(0), touching_triangles);
        append_touching_subtriangles(neighbors(1), vertices(2), vertices(1), touching_triangles);
        append_touching_subtriangles(neighbors(2), vertices(0), vertices(2), touching_triangles);

        for (int neighbor_idx : neighbors_propagated)
            if (neighbor_idx != -1 && !m_triangles[neighbor_idx].is_split())
                touching_triangles.emplace_back(neighbor_idx);

        return touching_triangles;
    };

    int start_facet_idx = 0;
    while (1) {
        for (; start_facet_idx < visited.size(); start_facet_idx++) {
            if (!visited[start_facet_idx] && m_triangles[start_facet_idx].valid() && !m_triangles[start_facet_idx].is_split())
                break;
        }

        if (start_facet_idx >= m_triangles.size())
            break;

        EnforcerBlockerType start_facet_state = m_triangles[start_facet_idx].get_state();
        TrianglePatch patch;
        double area = 0.;
        std::queue<int> facet_queue;
        facet_queue.push(start_facet_idx);
        while (!facet_queue.empty()) {
            int current_facet = facet_queue.front();
            facet_queue.pop();
            assert(!m_triangles[current_facet].is_split());

            if (!visited[current_facet]) {
                if (area < GapAreaMax)
                    area += gap_fill_triangle_area(current_facet);
                patch.facet_indices.push_back(current_facet);

                std::vector<int> touching_triangles = get_all_touching_triangles(current_facet, neighbors[current_facet], neighbors_propagated[current_facet]);
                for (const int tr_idx : touching_triangles) {
                    if (tr_idx < 0)
                        continue;

                    if (m_triangles[tr_idx].get_state() != start_facet_state) {
                        patch.neighbor_types.insert(m_triangles[tr_idx].get_state());
                        continue;
                    }

                    // should check visited state after color for neight types
                    if (visited[tr_idx])
                        continue;

                    assert(!m_triangles[tr_idx].is_split());
                    facet_queue.push(tr_idx);
                }
            }

            visited[current_facet] = true;
        }

        patch.area = float(area);
        patch.type = start_facet_state;
        m_triangle_patches.emplace_back(std::move(patch));
     }
}

void TriangleSelectorPatch::set_filter_state(bool is_filter_state)
{
    if (m_filter_state == is_filter_state)
        return;
    m_filter_state = is_filter_state;
    // Rebuild on either transition, after any Authority selector hand-off.
    // Leaving gap preview must discard its temporary neighbor-color patches.
    request_update_render_data(true);
}

void TriangleSelectorPatch::update_render_data()
{
    if (source_geometry_deferred()) return;
    // The fallback synchronizer can prepare the buffers before the first render.
    const bool wireframe = m_need_wireframe && wxGetApp().plater()->is_wireframe_enabled() &&
                           wxGetApp().plater()->is_show_wireframe();
    m_paint_changed |= m_wireframe != wireframe;
    m_wireframe = wireframe;
    if (m_paint_changed || m_triangle_patches.empty()) {
        release_geometry();
        if (m_filter_state)
            update_triangles_per_patch();
        else
            update_triangles_per_type();
        prepare_display();
        m_paint_changed = false;
    }
    update_paint_contour();
}

TriangleSelectorPatch::~TriangleSelectorPatch()
{
    // Like TriangleSelectorGUI's fill buffers, display buffers belong to the
    // canvas GL thread. Private conversion candidates never acquire GL names.
    release_geometry();
}

void TriangleSelectorPatch::release_geometry() noexcept
{
    if (!m_vertices_VBO_ids.empty()) {
        glsafe(::glDeleteBuffers(GLsizei(m_vertices_VBO_ids.size()), m_vertices_VBO_ids.data()));
        if (Test::enable_test) {
            PaintProfiling::log_info([&](auto& log) {
                const auto live = std::count_if(m_vertices_VBO_ids.begin(), m_vertices_VBO_ids.end(),
                    [](GLuint id) { return id && ::glIsBuffer(id); });
                log << "phase=gpu_paint_legacy_buffers_retired count=" << m_vertices_VBO_ids.size()
                    << " live_after_delete=" << live;
            });
        }
        m_vertices_VBO_ids.clear();
    }
    m_batches.clear();
    m_triangle_patches.clear();
}

bool TriangleSelectorPatch::discard_gpu_compact_replaced_geometry(const char* reason)
{
    if (m_vertices_VBO_ids.empty() && m_triangle_patches.empty())
        return false;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_geometry_release"
            << " reason=" << (reason ? reason : "unspecified")
            << " patch_count=" << m_triangle_patches.size();
    });
    release_geometry();
    // Recreate only if the exact legacy renderer is requested again.
    m_update_render_data = true;
    m_gpu_fallback_render_sync_pending = true;
    return true;
}

void TriangleSelectorPatch::upload_batch(const DisplayBatch& batch, std::vector<float>& scratch) const
{
    const size_t floats_per_leaf = m_wireframe ? 18u : 9u;
    scratch.resize(batch.triangles * floats_per_leaf);
    float* out = scratch.data();
    for (const auto& range : batch.ranges) {
        const auto& facets = m_triangle_patches[range.patch].facet_indices;
        for (size_t i = range.first; i < range.first + range.count; ++i) {
            const auto& triangle = m_triangles[facets[i]];
            for (int c = 0; c < 3; ++c) {
                const auto& v = m_vertices[triangle.verts_idxs[c]].v;
                *out++ = v.x();
                *out++ = v.y();
                *out++ = v.z();
                if (m_wireframe) {
                    *out++ = float(c == 0);
                    *out++ = float(c == 1);
                    *out++ = float(c == 2);
                }
            }
        }
    }
    assert(out == scratch.data() + scratch.size());
    // Re-specify the streaming store with its data. In-place sub-data
    // updates across draws can display only the last batch on AMD.
    if (m_streaming)
        glsafe(::glBufferData(GL_ARRAY_BUFFER, scratch.size() * sizeof(float), scratch.data(), GL_STREAM_DRAW));
    else
        glsafe(::glBufferSubData(GL_ARRAY_BUFFER, 0, scratch.size() * sizeof(float), scratch.data()));
}

void TriangleSelectorPatch::prepare_display()
{
    // Pack adjacent patches together, but keep independent draw ranges so a
    // Gap threshold change only changes uniforms. No identity index buffers.
    const size_t bytes_per_leaf = (m_wireframe ? 18u : 9u) * sizeof(float);
    const size_t capacity = kGpuPaintLegacyBatchBytes / bytes_per_leaf;
    size_t leaves = 0;
    for (size_t i = 0; i < m_triangle_patches.size(); ++i) {
        const size_t total = m_triangle_patches[i].facet_indices.size();
        leaves += total;
        for (size_t first = 0; first < total;) {
            if (m_batches.empty() || m_batches.back().triangles == capacity)
                m_batches.emplace_back();
            auto& batch = m_batches.back();
            const size_t count = std::min(total - first, capacity - batch.triangles);
            batch.ranges.push_back({i, first, count});
            batch.triangles += count;
            first += count;
        }
    }
    if (m_batches.empty()) return;

    // The low-memory path never allocates a second buffer, including for
    // wireframe, and reuses the same storage across draws and frames.
    m_streaming = m_stream_display && m_batches.size() > 1;
    if (!m_streaming && m_batches.size() > 1) {
        // Undo can replace the selector, and a wireframe can outgrow the
        // original admission estimate. Check the actual layout before upload.
        const auto device = gpu_paint_query_memory_budget(0u);
        if (device.telemetry.gpu_available_valid)
            m_streaming = gpu_paint_entry_add(64ull << 20, gpu_paint_entry_mul(leaves, bytes_per_leaf)) >
                          device.gpu_limit_bytes;
    }
    const auto allocate = [&]() {
        m_vertices_VBO_ids.resize(m_streaming ? 1 : m_batches.size());
        glsafe(::glGenBuffers(GLsizei(m_vertices_VBO_ids.size()), m_vertices_VBO_ids.data()));
        for (size_t i = 0; i < m_vertices_VBO_ids.size(); ++i) {
            if (!m_vertices_VBO_ids[i]) return false;
            const auto bytes = m_batches[i].triangles * bytes_per_leaf;
            glsafe(::glBindBuffer(GL_ARRAY_BUFFER, m_vertices_VBO_ids[i]));
            glsafe(::glBufferData(GL_ARRAY_BUFFER, bytes, nullptr, m_streaming ? GL_STREAM_DRAW : GL_STATIC_DRAW));
            GLint allocated = 0;
            glsafe(::glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &allocated));
            if (allocated != GLint(bytes)) return false;
        }
        return true;
    };
    while (!allocate()) {
        glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
        glsafe(::glDeleteBuffers(GLsizei(m_vertices_VBO_ids.size()), m_vertices_VBO_ids.data()));
        m_vertices_VBO_ids.clear();
        if (m_streaming || m_batches.size() == 1) {
            m_batches.clear();
            PaintProfiling::log_info([](auto& log) {
                log << "phase=gpu_paint_legacy_geometry_upload result=allocation_failed";
            });
            wxGetApp().plater()->get_notification_manager()->push_paint_issue(NotificationType::GpuPaintEntryStatus,
                _u8L("The graphics buffer for the painting preview could not be created. Close other graphics applications and reopen the painting tool."));
            return;
        }
        m_streaming = true;
    }
    if (!m_streaming) {
        std::vector<float> scratch;
        scratch.reserve(m_batches.front().triangles * (bytes_per_leaf / sizeof(float)));
        for (size_t i = 0; i < m_batches.size(); ++i) {
            glsafe(::glBindBuffer(GL_ARRAY_BUFFER, m_vertices_VBO_ids[i]));
            upload_batch(m_batches[i], scratch);
        }
    }
    glsafe(::glBindBuffer(GL_ARRAY_BUFFER, 0));
    if (!m_streaming && !m_filter_state) {
        for (auto& patch : m_triangle_patches)
            std::vector<int>().swap(patch.facet_indices);
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_legacy_geometry_upload"
            << " policy=" << (m_streaming ? "streamed" : "resident")
            << " selector_triangles=" << m_triangles.size()
            << " patch_count=" << m_triangle_patches.size()
            << " batches=" << m_batches.size()
            << " buffer_count=" << m_vertices_VBO_ids.size()
            << " wireframe=" << m_wireframe
            << " geometry_bytes=" << leaves * bytes_per_leaf
            << " buffer_bytes=" << (m_streaming ? m_batches.front().triangles : leaves) * bytes_per_leaf;
    });
}

#ifdef PRUSASLICER_TRIANGLE_SELECTOR_DEBUG
void TriangleSelectorGUI::render_debug(ImGuiWrapper* imgui)
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    ensure_state_materialized();
    imgui->begin(std::string("TriangleSelector dialog (DEV ONLY)"),
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse);
    static float edge_limit = 1.f;
    imgui->text("Edge limit (mm): ");
    imgui->slider_float("", &edge_limit, 0.1f, 8.f);
    set_edge_limit(edge_limit);
    imgui->checkbox("Show split triangles: ", m_show_triangles);
    imgui->checkbox("Show invalid triangles: ", m_show_invalid);

    int valid_triangles = m_triangles.size() - m_invalid_triangles;
    imgui->text("Valid triangles: " + std::to_string(valid_triangles) +
                  "/" + std::to_string(m_triangles.size()));
    imgui->text("Vertices: " + std::to_string(m_vertices.size()));
    if (imgui->button("Force garbage collection"))
        garbage_collect();

    if (imgui->button("Serialize - deserialize")) {
        auto map = serialize();
        deserialize(map);
    }

    imgui->end();

    if (! m_show_triangles)
        return;

    enum vtype {
        ORIGINAL = 0,
        SPLIT,
        INVALID
    };

    for (auto& va : m_varrays)
        va.reset();

    std::array<int, 3> cnts;

    ::glScalef(1.01f, 1.01f, 1.01f);

    std::array<GLModel::Geometry, 3> varrays_data;
    for (auto& data : varrays_data)
        data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3, GLModel::Geometry::EIndexType::UINT };

    for (int tr_id=0; tr_id<int(m_triangles.size()); ++tr_id) {
        const Triangle& tr = m_triangles[tr_id];
        GLModel::Geometry* va = nullptr;
        int* cnt = nullptr;
        if (tr_id < m_orig_size_indices) {
            va = &varrays_data[ORIGINAL];
            cnt = &cnts[ORIGINAL];
        }
        else if (tr.valid()) {
            va = &varrays_data[SPLIT];
            cnt = &cnts[SPLIT];
        }
        else {
            if (! m_show_invalid)
                continue;
            va = &varrays_data[INVALID];
            cnt = &cnts[INVALID];
        }

        for (int i = 0; i < 3; ++i) {
            va->add_vertex(m_vertices[tr.verts_idxs[i]].v, Vec3f(0.0f, 0.0f, 1.0f));
        }
        va->add_uint_triangle((unsigned int)*cnt, (unsigned int)*cnt + 1, (unsigned int)*cnt + 2);
        *cnt += 3;
    }

    for (int i = 0; i < 3; ++i) {
        if (!varrays_data[i].is_empty())
            m_varrays[i].init_from(std::move(varrays_data[i]));
    }

    GLShaderProgram* curr_shader = wxGetApp().get_current_shader();
    if (curr_shader != nullptr)
        curr_shader->stop_using();

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();

        const Camera& camera = wxGetApp().plater()->get_camera();
        shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    ::glPolygonMode( GL_FRONT_AND_BACK, GL_LINE );
    for (vtype i : {ORIGINAL, SPLIT, INVALID}) {
        GLModel& va = m_varrays[i];
        switch (i) {
        case ORIGINAL: va.set_color({ 0.0f, 0.0f, 1.0f, 1.0f }); break;
        case SPLIT:    va.set_color({ 1.0f, 0.0f, 0.0f, 1.0f }); break;
        case INVALID:  va.set_color({ 1.0f, 1.0f, 0.0f, 1.0f }); break;
        }
        va.render();
    }
    ::glPolygonMode( GL_FRONT_AND_BACK, GL_FILL );

        shader->stop_using();
    }

    if (curr_shader != nullptr)
        curr_shader->start_using();
}
#endif // PRUSASLICER_TRIANGLE_SELECTOR_DEBUG

void TriangleSelectorGUI::update_paint_contour()
{
    if (source_geometry_deferred()) {
        m_paint_contour.reset();
        return;
    }
    const uint64_t started = PaintProfiling::timestamp_us();
    m_paint_contour.reset();

    GLModel::Geometry init_data;
    const uint64_t extraction_started = PaintProfiling::timestamp_us();
    const std::vector<Vec2i32>& contour_edges = this->get_fill_preview_contour();
    const uint64_t extraction_us = PaintProfiling::timestamp_us() - extraction_started;
    // Pending is not an empty completed contour: keep the VBO hidden and
    // leave its versions stale so stationary-frame rendering keeps polling.
    if (gpu_fill_contour_pending()) {
        request_gpu_fill_contour_frame();
        return;
    }
    if (m_gpu_fill_contour_failed) {
        m_paint_contour_selection_revision = seed_fill_selection_revision();
        m_paint_contour_content_revision = fill_region_revision();
        return;
    }
    init_data.format = { GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3 };
    init_data.reserve_vertices(2 * contour_edges.size());
    init_data.reserve_indices(2 * contour_edges.size());
    //init_data.color = ColorRGBA::WHITE();
    // vertices + indices
    unsigned int vertices_count = 0;
    for (const Vec2i32& edge : contour_edges) {
        init_data.add_vertex(m_vertices[edge(0)].v);
        init_data.add_vertex(m_vertices[edge(1)].v);
        vertices_count += 2;
        init_data.add_line(vertices_count - 2, vertices_count - 1);
    }

    if (!init_data.is_empty())
    {
        m_paint_contour.init_from(std::move(init_data));
        m_paint_contour.set_color(ColorRGBA::WHITE());
    }
    m_paint_contour_selection_revision = seed_fill_selection_revision();
    m_paint_contour_content_revision = fill_region_revision();
    if (gpu_fill_selection_matches_cache()) {
        PaintProfiling::log_info([&](auto& out) {
            out << "phase=gpu_paint_fill_contour_upload result=ready"
                << " contour_edges=" << contour_edges.size()
                << " extraction_us=" << extraction_us
                << " geometry_upload_us=" << PaintProfiling::timestamp_us() - started - extraction_us
                << " total_us=" << PaintProfiling::timestamp_us() - started;
        });
    }
}

void TriangleSelectorGUI::render_paint_contour(const Transform3d& matrix)
{
    // The native body owns display until a CPU consumer publishes an admitted mesh.
    if (source_geometry_deferred()) return;
    if (gpu_fill_preview_pending() || gpu_fill_exact_snapshot_pending()) return;
    // GPU body rendering bypasses update_render_data(). Keep its hover overlay
    // current without rebuilding the discarded legacy triangle display.
    if (gpu_fill_contour_pending() ||
        m_paint_contour_selection_revision != seed_fill_selection_revision() ||
        m_paint_contour_content_revision != fill_region_revision())
        update_paint_contour();
    if (gpu_fill_contour_pending()) {
        request_gpu_fill_contour_frame();
        return;
    }
    if (!m_paint_contour.is_initialized())
        return;

    auto* curr_shader = wxGetApp().get_current_shader();
    if (curr_shader != nullptr)
        curr_shader->stop_using();

    auto* contour_shader = wxGetApp().get_shader("mm_contour");
    if (contour_shader != nullptr) {
        contour_shader->start_using();

        contour_shader->set_uniform("offset", OpenGLManager::get_gl_info().is_mesa() ? 0.0005 : 0.00001);
        const Camera& camera = wxGetApp().plater()->get_camera();
        contour_shader->set_uniform("view_model_matrix", camera.get_view_matrix() * matrix);
        contour_shader->set_uniform("projection_matrix", camera.get_projection_matrix());

        GLint previous_depth_function = GL_LESS;
        glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &previous_depth_function));
        glsafe(::glDepthFunc(GL_LEQUAL));
        m_paint_contour.render();
        glsafe(::glDepthFunc(previous_depth_function));

        contour_shader->stop_using();
    }

    if (curr_shader != nullptr)
        curr_shader->start_using();
}

} // namespace Slic3r::GUI
