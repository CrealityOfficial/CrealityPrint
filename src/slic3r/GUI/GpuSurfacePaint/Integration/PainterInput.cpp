#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "QueuedInputPolicy.hpp"
#include "libslic3r/PaintProfiling.hpp"

namespace Slic3r::GUI {

GpuPaintInputActivity GLGizmoPainterBase::gpu_paint_input_activity() const
{
    GpuPaintInputActivity activity;
    activity.finalizing = gpu_paint_finalization_active();
    if (!activity.finalizing) {
        if (m_gpu_paint_queue.capturing && !m_gpu_paint_queue.pending.empty())
            activity.capturing_buttons = m_gpu_paint_queue.pending.back()->right_button ?
                GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left;
        else if (m_button_down != Button::None)
            activity.capturing_buttons = m_button_down == Button::Right ?
                GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left;
    }
    activity.queue_pending = !m_gpu_paint_queue.pending.empty() || m_gpu_paint_queue.executing != 0u;
    activity.stroke_active = m_gpu_paint_stroke_session.active;
    activity.history_pending = m_gpu_paint_queue.published_undo_pending ||
        m_gpu_paint_history_reconcile_retry_pending || m_gpu_paint_page_history_navigation_pending;
    activity.conversion_pending = m_gpu_paint_entry_conversion_active ||
        m_gpu_paint_entry_abort_pending || gpu_paint_conversion_progress().active;
    activity.closing = bool(m_gpu_paint_queue_deactivation) ||
        bool(m_gpu_paint_deferred_deactivation) || bool(m_gpu_paint_page_close);
    activity.failed = m_gpu_paint_queue.failed;
    return activity;
}

bool GLGizmoPainterBase::wants_busy_cursor() const
{
    return m_state == On && gpu_paint_input_activity().busy();
}

bool GLGizmoPainterBase::gpu_paint_commit_hint_visible() const
{
    return m_state == On && !m_gpu_paint_queue.pending.empty() &&
        m_gpu_paint_input_gate.commit_hint_visible(gpu_paint_input_activity(), m_gpu_paint_queue.pending.front()->id);
}

bool GLGizmoPainterBase::filter_gpu_paint_input(const wxMouseEvent& event)
{
    const auto kind = event.LeftDown() || event.LeftDClick() ? GpuPaintInputEvent::LeftDown :
        event.RightDown() || event.RightDClick() ? GpuPaintInputEvent::RightDown :
        event.LeftUp() ? GpuPaintInputEvent::LeftUp :
        event.RightUp() ? GpuPaintInputEvent::RightUp :
        event.Dragging() ? GpuPaintInputEvent::Dragging :
        event.Moving() ? GpuPaintInputEvent::Moving : GpuPaintInputEvent::Other;
    const uint8_t buttons = (event.LeftIsDown() ? GpuPaintSingleStrokeInputGate::left : 0u) |
        (event.RightIsDown() ? GpuPaintSingleStrokeInputGate::right : 0u);
    const auto activity = gpu_paint_input_activity();
    if (event.Moving() && activity.capturing_buttons != 0u &&
        (activity.capturing_buttons & buttons) == 0u) {
        // Recover an Up delivered outside Canvas for queued and direct strokes.
        if (m_gpu_paint_queue.capturing)
            finish_queued_paint_input();
        else
            gizmo_event(activity.capturing_buttons == GpuPaintSingleStrokeInputGate::right ?
                    SLAGizmoEventType::RightUp : SLAGizmoEventType::LeftUp,
                Vec2d(event.GetX(), event.GetY()), event.ShiftDown(), event.AltDown(), event.CmdDown());
    }
    const bool consumed = m_gpu_paint_input_gate.consume(gpu_paint_input_activity(), kind, buttons);
    // Observe a refused press only. The canvas still owns navigation through
    // release, including when the original stroke finishes during a drag.
    if (consumed && (kind == GpuPaintInputEvent::LeftDown || kind == GpuPaintInputEvent::RightDown) &&
        !event.CmdDown() && !event.MiddleIsDown() && activity.waiting_for_stroke() &&
        !m_gpu_paint_queue.pending.empty() &&
        gpu_paint_pointer_button_supported(kind == GpuPaintInputEvent::RightDown, int(get_right_button_state_type()))) {
        const auto& owner = *m_gpu_paint_queue.pending.front();
        // The ordinary volume picker can be empty while the painter owns
        // rendering. Test the press on the selected meshes with the same
        // clipping and transforms as a real brush hit.
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const auto& selection = m_parent.get_selection();
        if (owner.sealed && owner.operation != GpuPaintOperationKind::ClearAll &&
            !m_gpu_paint_input_gate.commit_hint_visible(activity, owner.id) &&
            object && selection.is_from_single_instance() &&
            size_t(selection.get_instance_idx()) < object->instances.size() && m_c->raycaster()) {
            std::vector<Transform3d> transforms;
            for (const auto* volume : object->volumes)
                if (volume->is_model_part())
                    transforms.push_back(get_painter_volume_transform(selection, *object, *volume));
            if (transforms.size() == m_c->raycaster()->raycasters().size()) {
                invalidate_raycast_cache();
                update_raycast_cache(Vec2d(event.GetX(), event.GetY()), wxGetApp().plater()->get_camera(), transforms);
                if (m_rr.mesh_id >= 0 && m_gpu_paint_input_gate.request_commit_hint(activity, owner.id)) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_pending_commit_input result=commit_hint"
                            << " queue_id=" << owner.id << " mesh_idx=" << m_rr.mesh_id;
                    });
                    m_parent.set_as_dirty();
                    m_parent.request_extra_frame();
                }
            }
        }
    }
    if (m_gpu_paint_queue_rejected_gesture && !m_gpu_paint_queue.capturing &&
        (event.LeftUp() || event.RightUp() || (event.Moving() && buttons == 0u)))
        finish_queued_paint_input();
    return consumed;
}

bool GLGizmoPainterBase::finish_paint_input_on_release(const wxMouseEvent& event)
{
    if (!event.LeftUp() && !event.RightUp()) return false;
    const auto activity = gpu_paint_input_activity();
    const uint8_t released = event.RightUp() ? GpuPaintSingleStrokeInputGate::right :
        GpuPaintSingleStrokeInputGate::left;
    const bool consumed = filter_gpu_paint_input(event);
    if ((activity.capturing_buttons & released) == 0u)
        return consumed;
    if (m_gpu_paint_queue.capturing)
        return finish_queued_paint_input();
    // Panel releases still belong to the accepted brush and its cached endpoint.
    return gizmo_event(event.RightUp() ? SLAGizmoEventType::RightUp : SLAGizmoEventType::LeftUp,
        Vec2d(event.GetX(), event.GetY()), event.ShiftDown(), event.AltDown(), event.CmdDown());
}

bool GLGizmoPainterBase::filter_gpu_paint_input(SLAGizmoEventType action)
{
    const auto kind = action == SLAGizmoEventType::LeftDown ? GpuPaintInputEvent::LeftDown :
        action == SLAGizmoEventType::RightDown ? GpuPaintInputEvent::RightDown :
        action == SLAGizmoEventType::LeftUp ? GpuPaintInputEvent::LeftUp :
        action == SLAGizmoEventType::RightUp ? GpuPaintInputEvent::RightUp :
        action == SLAGizmoEventType::Dragging ? GpuPaintInputEvent::Dragging : GpuPaintInputEvent::Other;
    const auto activity = gpu_paint_input_activity();
    // Synthetic height actions and the final deferred endpoint have no wx mask.
    return m_gpu_paint_input_gate.consume(activity, kind, activity.capturing_buttons);
}

} // namespace Slic3r::GUI
