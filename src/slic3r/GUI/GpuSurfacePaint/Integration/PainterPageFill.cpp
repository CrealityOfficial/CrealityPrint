// One painter owns the derived Page selection through input, rendering and queue publication.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "QueuedInputPolicy.hpp"
#include "../Policy/HierarchyRollout.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

namespace Slic3r::GUI {

bool GLGizmoPainterBase::gpu_page_triangle_default_source(int mesh_idx) const
{
    // Cheap first-entry proof only. The pipeline checks every committed root
    // once when creating the baseline, never on each hover/frame.
    const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const auto* stroke = gpu_paint_stroke_mesh(mesh_idx);
    const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
    if (!gpu_paint_page_triangle_supported(gpu_paint_annotation_target()) ||
        !GLAD_GL_VERSION_4_3 || !glBindBufferBase || !glFenceSync ||
        !render || !stroke || !mirror || !render->initialized || !stroke->initialized ||
        !stroke->page_native_resources || stroke->render_mesh_resources != render ||
        stroke->mesh_revision != render->mesh_revision || stroke->domain_revision != render->domain_revision ||
        stroke->source_facet_count != render->source_facet_count || render->source_facet_count == 0u ||
        render->has_mixed_source_facets || render->paged_store_residency || render->page_authority_residency_pending ||
        stroke->sparse_hierarchy_store.initialized || stroke->dispatch_count != 0u ||
        mirror->commit_revision != 1u || mirror->selector_state_deferred || mirror->has_mixed_state ||
        mirror->source_facet_states.size() != render->source_facet_count)
        return false;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!object || object->id() != m_old_mo_id) return false;
    int part = 0;
    for (const auto* volume : object->volumes)
        if (volume->is_model_part() && part++ == mesh_idx)
            return gpu_paint_target_annotation(*volume).empty() && stroke->authority_mesh_hash_valid &&
                stroke->authority_mesh_identity == volume->mesh_ptr() &&
                stroke->authority_mesh_hash_volume_id == volume->id().id &&
                stroke->authority_mesh_hash_mesh_revision == render->mesh_revision;
    return false;
}

GpuPaintPageResidencyTransitionStatus GLGizmoPainterBase::prepare_gpu_page_triangle_source(int mesh_idx)
{
    using Status = GpuPaintPageResidencyTransitionStatus;
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (!render || m_gpu_paint_resources_dirty || m_gpu_paint_entry_conversion_active)
        return Status::Pending;
    if (!render->paged_store_residency && !render->page_authority_residency_pending) {
        if (!gpu_page_triangle_default_source(mesh_idx) || !m_gpu_paint_stroke_pipeline)
            return Status::Rejected;
        const auto* mirror = m_cpu_facet_state_mirror->mesh(mesh_idx);
        const auto baseline = m_gpu_paint_stroke_pipeline->prepare_implicit_default_page_source(
            *render, *gpu_paint_stroke_mesh(mesh_idx), mirror->source_facet_states, mirror->commit_revision);
        if (!baseline.valid()) {
            // Nothing has been admitted or painted. Preserve guarded CPU
            // fallback and do not retry an allocation on every mouse move.
            if (size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size())
                m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)] = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_triangle_source result=rejected mesh_idx=" << mesh_idx
                    << " reason=default_page_prepare_failed painting_retained=1";
            });
            return Status::Rejected;
        }
    }
    // Same owner for hover and click. Poll does not wait; the queue can retain
    // its sealed intent while the first residency publication is in flight.
    const auto residency = render->page_authority_residency_pending ?
        render->page_authority_residency_pending : render->paged_store_residency;
    const auto status = residency->poll();
    if (status == GpuPaintPagedStoreResidencyStatus::Rejected) return Status::Rejected;
    if (render->page_authority_residency_pending || status == GpuPaintPagedStoreResidencyStatus::Pending) {
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        return Status::Pending;
    }
    return PageFill::PageFillSession::supported(render) ? Status::Ready : Status::Rejected;
}

bool GLGizmoPainterBase::gpu_page_fill_available(int mesh_idx) const
{
    const bool smart = m_tool_type == ToolType::SMART_FILL &&
        (get_painter_type() == PainterGizmoType::FDM_SUPPORTS || get_painter_type() == PainterGizmoType::FUZZY_SKIN);
    const bool triangle = m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER &&
        gpu_paint_page_triangle_supported(gpu_paint_annotation_target());
    // Gap, like the legacy global merge, does not use the brush overhang filter.
    const bool gap = get_painter_type() == PainterGizmoType::FDM_SUPPORTS && m_tool_type == ToolType::GAP_FILL;
    const bool mmu_fill = get_painter_type() == PainterGizmoType::MMU_SEGMENTATION &&
        m_tool_type == ToolType::BUCKET_FILL;
    if ((!smart && !triangle && !gap && get_painter_type() != PainterGizmoType::MMU_SEGMENTATION) ||
        m_gpu_paint_entry_abort_pending || m_gpu_paint_entry_cpu_fallback ||
        !m_gpu_paint_config.gpu_first_enabled || !m_gpu_paint_stroke_config.gpu_stroke_enabled ||
        !m_gpu_paint_acceleration.available() || (!smart && !gap && overhang_filter_active()) ||
        (m_triangle_selectors.size() > 1u && !mmu_fill && !smart && !triangle) ||
        gpu_paint_requested_hierarchy_rollout_stage() != GpuPaintHierarchyRolloutStage::HierarchyAuthority)
        return false;
    // A tool-level query has no hit yet. A CPU-only first part must not
    // disable Triangle on other parts. Actual hit tests stay per volume.
    if (mesh_idx < 0 && triangle) {
        for (size_t part = 0; part < m_triangle_selectors.size(); ++part)
            if (gpu_page_fill_available(int(part))) return true;
        return false;
    }
    if (mesh_idx < 0) mesh_idx = 0;
    if (size_t(mesh_idx) < m_gpu_paint_entry_cpu_meshes.size() &&
        m_gpu_paint_entry_cpu_meshes[size_t(mesh_idx)])
        return false;
    const auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    // Missing initial resources are a prerequisite, not a CPU admission result.
    // Keep entry/tool changes from expanding a complete selector during that wait.
    if (!resources || m_gpu_paint_resources_dirty || m_gpu_paint_entry_conversion_active ||
        (size_t(mesh_idx) < m_gpu_paint_entry_page_seed_pending.size() &&
            m_gpu_paint_entry_page_seed_pending[size_t(mesh_idx)]))
        return true;
    return PageFill::PageFillSession::supported(resources) ||
        (triangle && gpu_page_triangle_default_source(mesh_idx));
}

bool GLGizmoPainterBase::gpu_page_region_tool_available(int mesh_idx) const
{
    return (m_tool_type == ToolType::SMART_FILL || m_tool_type == ToolType::BUCKET_FILL || m_tool_type == ToolType::GAP_FILL ||
        (m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER)) &&
        gpu_page_fill_available(mesh_idx);
}

PageFill::PageFillSession* GLGizmoPainterBase::ensure_gpu_page_fill_session() noexcept
{
    try {
        if (!m_gpu_page_fill_session)
            m_gpu_page_fill_session = std::make_unique<PageFill::PageFillSession>();
        return m_gpu_page_fill_session.get();
    } catch (...) {
        return nullptr;
    }
}

bool GLGizmoPainterBase::render_gpu_page_fill_contour(int mesh_idx, const Transform3d& transform)
{
    const bool triangle = m_tool_type == ToolType::BRUSH && m_cursor_type == TriangleSelector::POINTER;
    if (m_tool_type == ToolType::GAP_FILL || !gpu_page_region_tool_available(mesh_idx)) {
        // A sibling rendered later must not invalidate the hit part's hover.
        if (m_gpu_page_fill_session && (!triangle || m_rr.mesh_id < 0 || m_rr.mesh_id == mesh_idx)) {
            m_gpu_page_fill_session->cancel();
            (void)m_gpu_page_fill_session->poll_contour_retirement();
            if (m_gpu_page_fill_session->pending()) {
                m_parent.set_as_dirty(); m_parent.request_extra_frame();
            }
        }
        return false;
    }
    if (m_gpu_page_gap_session) {
        m_gpu_page_gap_session->deactivate();
        if (m_gpu_page_gap_session->poll_retirement() != PageFill::ContourRetirement::Ready) {
            m_parent.set_as_dirty(); m_parent.request_extra_frame(); return true;
        }
    }
    auto* session = ensure_gpu_page_fill_session();
    if (!session) return true; // Allocation failure cannot authorize an eager selector expansion.
    const bool viewport_hover = !wxGetApp().imgui()->want_mouse();
    if (viewport_hover)
        gizmo_event(SLAGizmoEventType::Moving, m_parent.get_local_mouse_position(), false, false, false);
    else
        session->cancel();
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const ModelVolume* volume = nullptr;
    int part = 0;
    if (object) for (const auto* candidate : object->volumes)
        if (candidate->is_model_part() && part++ == mesh_idx) { volume = candidate; break; }
    if (!volume) { session->cancel(); return true; }
    const auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const auto* stroke = gpu_paint_stroke_mesh(mesh_idx);
    const auto plane = get_clipping_plane_in_volume_coordinates(transform);
    Vec4f clip = Vec4f::Zero();
    if (plane.is_active())
        clip = Vec4f(plane.normal.x(), plane.normal.y(), plane.normal.z(), -plane.offset);
    const bool eligible = viewport_hover && m_rr.mesh_id == mesh_idx &&
        !m_gpu_paint_stroke_session.active && !m_paint_stroke_active &&
        m_gpu_paint_queue.pending.empty() && !gpu_paint_finalization_active() &&
        !m_gpu_paint_history_reconcile_retry_pending && !m_gpu_paint_page_history_navigation_pending;
    PageFill::SmartFillParameters smart;
    if (m_tool_type == ToolType::SMART_FILL) {
        smart.neighbors = m_triangle_selectors[mesh_idx]->source_neighbors_owner();
        smart.normal_matrix = transform.linear().inverse().transpose().cast<float>();
        smart.overhang_angle = overhang_filter_angle();
    }
    session->render(mesh_idx, resources, volume->mesh_ptr(), stroke ? stroke->facet_topology : nullptr,
        transform, clip, triangle ? -1.f : m_smart_fill_angle, m_c->object_clipper()->get_position(), eligible,
        wxGetApp().plater()->get_camera(),
        triangle ? PageFill::SelectionMode::Triangle : m_tool_type == ToolType::SMART_FILL ?
            PageFill::SelectionMode::SmartFill : PageFill::SelectionMode::Connected, smart);
    if (session->pending()) { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
    return true;
}

// Gap has no mouse seed: one complete source cohort supplies both the body
// preview and the frozen Perform transaction. Tool changes only retire display.
void GLGizmoPainterBase::update_gpu_page_gap_preview(int mesh_idx, const Transform3d& transform)
{
    const bool available = m_tool_type == ToolType::GAP_FILL && gpu_page_fill_available(mesh_idx);
    if (!available && !m_gpu_page_gap_session) return;
    if (!m_gpu_page_gap_session) {
        try { m_gpu_page_gap_session = std::make_unique<PageFill::PageGapSession>(); }
        catch (...) { return; }
    }
    if (available && m_gpu_page_fill_session) {
        m_gpu_page_fill_session->cancel();
        if (m_gpu_page_fill_session->poll_contour_retirement() != PageFill::ContourRetirement::Ready) {
            m_parent.set_as_dirty(); m_parent.request_extra_frame(); return;
        }
    }
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const ModelVolume* volume = nullptr;
    int part = 0;
    if (object) for (const auto* candidate : object->volumes)
        if (candidate->is_model_part() && part++ == mesh_idx) { volume = candidate; break; }
    auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    const auto* owner = gpu_paint_stroke_mesh(mesh_idx);
    const bool eligible = available && volume && !m_gpu_paint_stroke_session.active &&
        !m_paint_stroke_active && m_gpu_paint_queue.pending.empty() && !gpu_paint_finalization_active() &&
        !m_gpu_paint_history_reconcile_retry_pending && !m_gpu_paint_page_history_navigation_pending;
    m_gpu_page_gap_session->update(resources, volume ? volume->mesh_ptr() : nullptr,
        owner ? owner->facet_topology : nullptr,
        mesh_idx >= 0 && size_t(mesh_idx) < m_triangle_selectors.size() ?
            m_triangle_selectors[mesh_idx]->source_neighbors_owner() : nullptr,
        transform, TriangleSelectorPatch::gap_area, eligible);
    if (m_gpu_page_gap_session->pending()) { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
}

// Legacy preflight can replace selectors. Set the physical area transform on
// every current part after that handoff, including before its first render.
void GLGizmoPainterBase::update_gap_fill_transforms()
{
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || instance < 0 || size_t(instance) >= object->instances.size()) return;
    const auto* selected = object->instances[instance];
    const Transform3d transform = m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView ?
        selected->get_assemble_transformation().get_matrix() : selected->get_transformation().get_matrix();
    size_t part = 0;
    for (const auto* volume : object->volumes) {
        if (!volume->is_model_part()) continue;
        if (part >= m_triangle_selectors.size()) break;
        m_triangle_selectors[part++]->set_gap_fill_transform(transform * volume->get_matrix());
    }
}

bool GLGizmoPainterBase::gpu_page_gap_ready() const
{
    return !gpu_page_fill_available(0) ||
        (m_gpu_page_gap_session && m_gpu_page_gap_session->ready(TriangleSelectorPatch::gap_area));
}

} // namespace Slic3r::GUI
