#include "../Compute/ComputeBackend.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "QueuedInputPolicy.hpp"
#include "PaintHistoryCheckpoint.hpp"
#include "../Geometry/BrushVisibility.hpp"
#include "MultipartHeight.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <boost/log/trivial.hpp>
#include "libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "../Rendering/PendingPreviewBounds.hpp"
#include "ProgressWakeup.hpp"
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/Hooks.hpp"
#endif

#include <glad/gl.h>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <exception>
#include <tuple>

namespace Slic3r::GUI {

void notify_gpu_paint_input_rejection(const GpuPaintStrokeQueue& queue, bool allocation_failed) try
{
    auto* notifications = wxGetApp().plater()->get_notification_manager();
    if (!allocation_failed && !queue.pending.empty()) {
        notifications->push_notification(NotificationType::GpuPaintInputBusy,
            NotificationManager::NotificationLevel::RegularNotificationLevel,
            _u8L("Painting input is full. The accepted strokes are being processed; please wait before continuing."));
        return;
    }
    try {
        BOOST_LOG_TRIVIAL(warning) << "phase=paint_input_rejected cause="
            << (allocation_failed ? "allocation_failed" : "queue_rejected")
            << " pending=" << queue.pending.size() << " input_bytes=" << queue.bytes() << " limit_bytes=" << queue.budget;
    } catch (...) {}
    notifications->push_paint_issue(NotificationType::GpuPaintOperationStatus, allocation_failed ?
        _u8L("Memory could not be allocated for this stroke. Close other applications and try again.") :
        _u8L("This stroke could not be applied. Save a copy of your project, then reopen the painting tool and try again."));
} catch (const std::bad_alloc&) {
    // The original rejection may itself be due to memory pressure.
}

namespace {
constexpr uint64_t clear_all_cold_slot_retry_us =
    uint64_t(kGpuPaintColdPrerequisiteRetryMs) * 1000u;

double visibility_clock_seconds() noexcept
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
void GLGizmoPainterBase::fail_gpu_paint_queue(const char* reason, const char* detail)
{
    auto& queue = m_gpu_paint_queue;
    if (queue.failed) return;
    const auto* region_result = m_gpu_paint_stroke_session.page_region_edit ?
        m_gpu_paint_stroke_session.page_region_edit->result() : nullptr;
    if ((!detail || !*detail) && region_result &&
            region_result->status == GpuPaintTerminalPageCandidateStatus::Rejected)
        detail = region_result->error.c_str();
    if ((!detail || !*detail) && m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason !=
            GpuPaintHierarchyFailureReason::None)
        detail = gpu_paint_hierarchy_failure_reason_name(
            m_gpu_paint_stroke_session.persistent_hierarchy_failure_reason);
    m_gpu_paint_queue_failure.capture(reason, detail);
    if (region_result && region_result->status == GpuPaintTerminalPageCandidateStatus::Rejected &&
            region_result->memory_rejection.snapshot_valid) {
        const auto& memory = region_result->memory_rejection;
        m_gpu_paint_queue_failure.memory_snapshot_valid = true;
        m_gpu_paint_queue_failure.used_bytes = memory.used_bytes;
        m_gpu_paint_queue_failure.limit_bytes = memory.limit_bytes;
        m_gpu_paint_queue_failure.requested_bytes = memory.requested_bytes;
    }
    m_gpu_paint_queue_recovery_mesh_idx = m_gpu_paint_finalization_mesh_idx >= 0 ? m_gpu_paint_finalization_mesh_idx :
        m_gpu_paint_stroke_session.mesh_idx >= 0 ? m_gpu_paint_stroke_session.mesh_idx :
        queue.pending.empty() ? -1 : queue.pending.front()->mesh_idx;
    m_gpu_paint_queue_recovery_context_retries = 0;
    // Failure paths may reset finalization immediately after this call. Keep
    // an already requested Save/exit action outside that reset's cancellation.
    if (m_gpu_paint_deferred_deactivation)
        m_gpu_paint_queue_deactivation = std::move(m_gpu_paint_deferred_deactivation);
    queue.failed = true;
    ++m_gpu_paint_queue_recovery_ticket;
    m_gpu_paint_queue_recovery_blocked = false;
    queue.cancel_wakeup();
    m_gpu_paint_queue_tick = false;
    m_gpu_paint_brush_input_constraint.reset();
    const uint8_t captured_buttons = queue.capturing && !queue.pending.empty() ?
        (queue.pending.back()->right_button ? GpuPaintSingleStrokeInputGate::right :
            GpuPaintSingleStrokeInputGate::left) : 0u;
    gpu_paint_stop_queued_input(queue, m_gpu_paint_input_gate,
        m_gpu_paint_queue_rejected_gesture, m_gpu_region_pointer_capture, captured_buttons);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_queue result=recovery_requested reason=" << reason
            << " pending=" << queue.pending.size()
            << " detail=\"" << m_gpu_paint_queue_failure.detail.data() << "\"";
    });
    // Callers may still hold references to queue.front() or GPU work. Recovery
    // must run after this callback unwinds, not through application Undo.
    schedule_gpu_paint_queue_recovery();
}

void GLGizmoPainterBase::schedule_gpu_paint_queue_recovery()
{
    if (!m_gpu_paint_queue.failed || m_gpu_paint_queue_recovery_scheduled ||
            m_gpu_paint_queue_recovery_blocked) return;
    const auto ticket = m_gpu_paint_queue_recovery_ticket;
    const auto generation = m_gpu_paint_callback_generation;
    const auto object = m_old_mo_id;
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    m_gpu_paint_queue_recovery_scheduled = true;
    try {
        wxGetApp().CallAfter([this, lifetime, ticket, generation, object]() {
            if (lifetime.expired() || ticket != m_gpu_paint_queue_recovery_ticket) return;
            m_gpu_paint_queue_recovery_scheduled = false;
            if (generation != m_gpu_paint_callback_generation || object != m_old_mo_id || m_state != On) return;
            recover_gpu_paint_queue();
        });
    } catch (const std::bad_alloc&) {
        // Nothing was removed. A later render can retry after temporary memory
        // pressure subsides; do not allocate more diagnostic text here.
        m_gpu_paint_queue_recovery_scheduled = false;
    }
    m_parent.set_as_dirty(); m_parent.request_extra_frame();
}

void GLGizmoPainterBase::notify_gpu_paint_visibility_issue(const char* reason, int mesh_idx,
    const Vec3f& local_position, bool partial)
{
    // This is post-commit feedback, never a request to cancel a queue owner.
    try {
        GpuPaintQueueFailure issue;
        issue.capture(reason);
        if (issue.kind() != GpuPaintQueueFailureKind::VisibilityOccluded || m_state != On)
            return;
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const auto& selection = m_parent.get_selection();
        if (!object || object->id() != m_old_mo_id || !selection.is_from_single_instance())
            return;
        const int instance = selection.get_instance_idx();
        if (instance < 0 || size_t(instance) >= object->instances.size() || !object->instances[instance])
            return;
        auto* plater = wxGetApp().plater();
        auto* notifications = plater ? plater->get_notification_manager() : nullptr;
        if (!notifications)
            return;

        std::string message = partial ?
            _u8L("The circular brush skipped hidden areas. The rest of the stroke was applied.") :
            _u8L("The circular brush could not reach the hidden surface.");
        message += "\n" + _u8L("Rotate the model to expose the area, or try the Sphere brush.");
        std::string action;
        std::function<bool(wxEvtHandler*)> locate;
        const auto ticket = ++m_gpu_paint_visibility_ticket;
        m_gpu_paint_visibility_instance = instance;
        m_gpu_paint_visibility_marker_until = 0.;
        m_gpu_paint_visibility_notice = true;
        if (mesh_idx >= 0 && local_position.allFinite()) {
            int index = 0;
            for (const ModelVolume* volume : object->volumes) {
                if (!volume || !volume->is_model_part() || index++ != mesh_idx)
                    continue;
                m_gpu_paint_visibility_point =
                    get_painter_volume_transform(selection, *object, *volume) * local_position.cast<double>();
                if (!m_gpu_paint_visibility_point.allFinite())
                    break;
                const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
                const auto generation = m_gpu_paint_callback_generation;
                const auto id = m_old_mo_id;
                action = _u8L("Show skipped area");
                locate = [this, lifetime, ticket, generation, id](wxEvtHandler*) {
                    if (lifetime.expired() || ticket != m_gpu_paint_visibility_ticket ||
                        generation != m_gpu_paint_callback_generation || !m_gpu_paint_visibility_notice ||
                        m_state != On || m_old_mo_id != id || !m_parent.get_selection().is_from_single_instance() ||
                        m_parent.get_selection().get_instance_idx() != m_gpu_paint_visibility_instance)
                        return true;
                    m_gpu_paint_visibility_marker_until = visibility_clock_seconds() + 3.;
                    m_parent.set_as_dirty();
                    m_parent.request_extra_frame();
                    return true;
                };
                break;
            }
        }
        notifications->push_notification(NotificationType::GpuPaintVisibilityIssue,
            NotificationManager::NotificationLevel::WarningNotificationLevel, message, action, std::move(locate));
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_visibility_issue reason=" << reason << " mesh_idx=" << mesh_idx
                << " partial=" << partial << " locate=" << !action.empty();
        });
    } catch (...) { /* A UI error cannot invalidate the committed result. */ }
}

void GLGizmoPainterBase::dismiss_gpu_paint_visibility_issue()
{
    if (!m_gpu_paint_visibility_notice)
        return;
    ++m_gpu_paint_visibility_ticket;
    m_gpu_paint_visibility_notice = false;
    m_gpu_paint_visibility_marker_until = 0.;
    m_gpu_paint_visibility_instance = -1;
    try {
        auto* plater = wxApp::GetInstance() ? wxGetApp().plater() : nullptr;
        if (auto* notifications = plater ? plater->get_notification_manager() : nullptr)
            notifications->close_notification_of_type(NotificationType::GpuPaintVisibilityIssue);
    } catch (...) { /* The callback has already been invalidated. */ }
}

void GLGizmoPainterBase::render_gpu_paint_visibility_marker()
{
    if (m_gpu_paint_visibility_marker_until == 0.)
        return;
    const double remaining = m_gpu_paint_visibility_marker_until - visibility_clock_seconds();
    const auto& selection = m_parent.get_selection();
    if (remaining <= 0. || !selection.is_from_single_instance() ||
        selection.get_instance_idx() != m_gpu_paint_visibility_instance) {
        m_gpu_paint_visibility_marker_until = 0.;
        return;
    }
    if (!ImGui::GetCurrentContext())
        return;
    const Camera& camera = wxGetApp().plater()->get_camera();
    const Eigen::Vector4d clip = camera.get_projection_matrix().matrix() *
        camera.get_view_matrix().matrix() * m_gpu_paint_visibility_point.homogeneous();
    // The scene viewport extends under the sidebar. ImGui's workspace width
    // excludes that panel, so it cannot be used to project the hit.
    const auto& [left, bottom, width, height] = camera.get_viewport();
    ImVec2 center;
    if (!gpu_paint_visibility_screen_point(clip.x(), clip.y(), clip.z(), clip.w(),
            float(width), float(height), center.x, center.y))
        return;
    center.x += float(left);
    center.y += float(m_parent.get_canvas_size().get_height() - bottom - height);

    // Overlay only. Never change the view, brush or surface selection.
    const float scale = std::max(1.f, m_parent.get_scale());
    auto* draw = ImGui::GetBackgroundDrawList();
    draw->AddCircle(center, 13.f * scale, IM_COL32(25, 25, 25, 230), 32, 5.f * scale);
    draw->AddCircle(center, 13.f * scale, IM_COL32(255, 200, 50, 255), 32, 3.f * scale);
    draw->AddCircleFilled(center, 2.f * scale, IM_COL32(255, 200, 50, 255));
    m_parent.schedule_extra_frame(int(remaining * 1000.) + 1);
}

void GLGizmoPainterBase::notify_gpu_paint_queue_recovery(bool recovered, const char* recovery_error)
{
    dismiss_gpu_paint_visibility_issue();
    // Release builds do not generally enable the full painting profiler. Do
    // not touch GL or allocate a new diagnostic buffer while rolling back.
    const auto& failure = m_gpu_paint_queue_failure;
    try {
        const auto host = surface_paint_query_host_memory();
        BOOST_LOG_TRIVIAL(warning) << "phase=paint_stroke_failure target=" << unsigned(gpu_paint_annotation_target())
            << " recovered=" << recovered << " reason=" << failure.reason.data()
            << " detail=\"" << failure.detail.data() << "\""
            << " recovery_error=" << (recovery_error ? recovery_error : "none")
            << " host_available_valid=" << host.available_valid << " host_available_bytes=" << host.available_bytes
            << " budget_valid=" << failure.memory_snapshot_valid << " used_bytes=" << failure.used_bytes
            << " limit_bytes=" << failure.limit_bytes << " requested_bytes=" << failure.requested_bytes;
    } catch (...) {} // Reporting must not prevent recovery or its user notification.
    // A diagnostic/notification allocation must not undo a successful cleanup.
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result=recovery_notification recovered=" << recovered
                << " reason=" << m_gpu_paint_queue_failure.reason.data()
                << " detail=\"" << m_gpu_paint_queue_failure.detail.data() << "\""
                << " memory_snapshot_valid=" << m_gpu_paint_queue_failure.memory_snapshot_valid
                << " used_bytes=" << m_gpu_paint_queue_failure.used_bytes
                << " limit_bytes=" << m_gpu_paint_queue_failure.limit_bytes
                << " requested_bytes=" << m_gpu_paint_queue_failure.requested_bytes
                << " recovery_error=" << (recovery_error ? recovery_error : "none");
        });
        std::string cause;
        bool suggest_shorter_strokes = false;
        switch (m_gpu_paint_queue_failure.kind()) {
        case GpuPaintQueueFailureKind::VisibilityOccluded:
            cause = _u8L("The circular brush could not reach the hidden surface.");
            cause += "\n" + _u8L("Rotate the model to expose the area, or try the Sphere brush.");
            break;
        case GpuPaintQueueFailureKind::Allocation:
            cause = _u8L("Memory could not be allocated for this stroke. Close other applications and try again.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::HostBudget:
            cause = _u8L("This stroke exceeds the system memory available for painting.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::GpuBudget:
            cause = _u8L("This stroke exceeds the graphics memory available for painting. Close other graphics applications and try again.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::MemoryBudget:
            cause = _u8L("There is not enough memory available for painting to complete this stroke.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::Capacity:
            cause = _u8L("This stroke exceeds the current painting processing limit.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::Timeout:
            cause = _u8L("This stroke took too long to process.");
            suggest_shorter_strokes = true;
            break;
        case GpuPaintQueueFailureKind::Adjacency:
        case GpuPaintQueueFailureKind::InvalidData:
            cause = _u8L("A problem with the model's local data prevented this stroke from completing.");
            break;
        case GpuPaintQueueFailureKind::SourceChanged: cause = _u8L("The painting source changed during processing."); break;
        case GpuPaintQueueFailureKind::GpuExecution: cause = _u8L("GPU painting execution or display failed."); break;
        default: cause = _u8L("The painting operation could not be completed."); break;
        }
        std::string message = cause + "\n";
        message += recovered ?
            _u8L("Unfinished painting was cancelled automatically. Previously completed painting has been retained.") :
            _u8L("Painting is paused. Some strokes could not be verified. Keep the project open and try undoing the unfinished stroke.");
        if (recovered && suggest_shorter_strokes)
            message += "\n" + _u8L("Try painting in shorter strokes.");
        if (recovered && !suggest_shorter_strokes && failure.kind() != GpuPaintQueueFailureKind::VisibilityOccluded)
            message += "\n" + _u8L("Try painting a smaller area. If this continues, reopen the painting tool.");
        wxGetApp().plater()->get_notification_manager()->push_paint_issue(
            NotificationType::GpuPaintOperationStatus, message);
    } catch (const std::bad_alloc&) { /* Cleanup is already complete; keep its outcome. */ }
}

void GLGizmoPainterBase::recover_gpu_paint_queue()
{
    auto& queue = m_gpu_paint_queue;
    if (!queue.failed || m_gpu_paint_queue_recovery_blocked) return;
    const auto block = [&](const char* reason) {
        m_gpu_paint_queue_recovery_blocked = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result=recovery_blocked reason=" << reason
                << " original_reason=" << m_gpu_paint_queue_failure.reason.data()
                << " authority_retained=1";
        });
        notify_gpu_paint_queue_recovery(false, reason);
    };
    if (!m_parent.make_current_for_postinit()) {
        // A later paint event may restore the context. Retry at render/event
        // boundaries rather than declaring one transient failure permanent.
        if (++m_gpu_paint_queue_recovery_context_retries >= 3u) block("gl_context_unavailable");
        else { m_parent.set_as_dirty(); m_parent.request_extra_frame(); }
        return;
    }
    const bool published = gpu_paint_finalization_needs_durable_history(m_gpu_paint_finalization_state,
        m_gpu_paint_finalization_page_authority_published, m_gpu_paint_finalization_commit_result);
    const bool published_owner = !queue.pending.empty() && queue.pending.front()->authority_committed;
    // Never reset a published owner with lost/mismatched finalization metadata.
    // Retain its authority and report the failure rather than claim a rollback.
    if (published_owner && !published) { block("published_finalization_missing"); return; }
    if (m_gpu_page_fill_session) { m_gpu_page_fill_session->cancel(); m_gpu_page_fill_session->cancel_fill(); }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    PageHoverTest::cancel_fill(this);
#endif
    cancel_gpu_paint_idle_cold_history("automatic_recovery");
    cancel_gpu_paint_page_preparation("automatic_recovery");
    const int mesh_idx = m_gpu_paint_finalization_mesh_idx >= 0 ? m_gpu_paint_finalization_mesh_idx :
        m_gpu_paint_stroke_session.mesh_idx >= 0 ? m_gpu_paint_stroke_session.mesh_idx :
        queue.pending.empty() ? m_gpu_paint_queue_recovery_mesh_idx : queue.pending.front()->mesh_idx;
    // ClearAll owns private residency independently of the brush executor.
    for (const auto& input : queue.pending) {
        if (input->authority_committed || !input->clear_all_receipt) continue;
        auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(input->mesh_idx) : nullptr;
        if (render && render->page_authority_residency_pending &&
                render->page_authority_residency_pending->staged_page_baseline().receipt == input->clear_all_receipt)
            render->page_authority_residency_pending.reset();
    }
    if (!queue.discard_uncommitted(published)) { block("published_executor_mismatch"); return; }
    m_gpu_paint_queue_tick = false;
    if (published) {
        // Success already crossed the authority boundary. Keep that history
        // unit and wait for the existing exact-display completion callback.
        request_gpu_paint_finalization_progress();
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
        return;
    }
    auto deactivation = std::move(m_gpu_paint_deferred_deactivation);
    cancel_gpu_paint_page_close();
    if (auto* resources = gpu_paint_stroke_mesh(mesh_idx))
        if (resources->render_mesh_resources)
            resources->render_mesh_resources->page_authority_residency_pending.reset();
    cancel_gpu_paint_preview_stroke();
    if (m_paint_stroke_active) finish_stroke_profile("automatic_recovery", 0u);
    reset_gpu_paint_finalization();
    if (deactivation) m_gpu_paint_queue_deactivation = std::move(deactivation);
    m_gpu_paint_brush_input_constraint.reset();
    m_gpu_region_pointer_capture = false;
    m_gpu_paint_queue_last_mouse = Vec2d::Constant(-1.0);
    m_last_mouse_click = Vec2d::Zero();
    // Keep reject-until-release in the input gate: a held drag must not start
    // a new stroke after recovery. No synthetic pointer release or Ctrl+Z.
    if (!gpu_paint_queue_recovery_source_ready(mesh_idx)) { block("committed_source_unavailable"); return; }
    queue.failed = false;
    ++m_gpu_paint_queue_recovery_ticket;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_queue result=automatically_recovered reason="
            << m_gpu_paint_queue_failure.reason.data()
            << " pending=0 authority_retained=1 application_undo=0";
    });
    schedule_gpu_paint_page_preparation(mesh_idx);
    if (m_gpu_paint_queue_deactivation && m_gpu_paint_page_legacy_materialization_required) {
        notify_gpu_paint_queue_recovery(true);
        advance_gpu_paint_page_close();
    } else {
        resume_gpu_paint_queue_after_region();
        notify_gpu_paint_queue_recovery(true);
    }
    m_parent.set_as_dirty(); m_parent.request_extra_frame();
}
void GLGizmoPainterBase::clear_gpu_paint_queue()
{
    dismiss_gpu_paint_visibility_issue();
    ++m_gpu_paint_queue_recovery_ticket;
    m_gpu_paint_queue_recovery_scheduled = m_gpu_paint_queue_recovery_blocked = false;
    if (m_gpu_page_fill_session) { m_gpu_page_fill_session->cancel(); m_gpu_page_fill_session->cancel_fill(); }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    PageHoverTest::cancel_fill(this);
#endif
    cancel_gpu_paint_idle_cold_history("queue_cleared");
    cancel_gpu_paint_page_close();
    m_gpu_paint_queue.clear(); m_gpu_paint_queue_tick = false;
    m_gpu_paint_brush_input_constraint.reset();
    m_gpu_paint_queue_rejected_gesture = false;
    m_gpu_region_pointer_capture = false;
    // A reset starts a new gesture epoch. Do not let a stale screen point
    // create a capsule segment when the first post-reset sample is appended.
    m_gpu_paint_queue_last_mouse = Vec2d::Constant(-1.0);
    m_last_mouse_click = Vec2d::Zero();
    auto cancelled_deactivation = std::move(m_gpu_paint_queue_deactivation);
    cancelled_deactivation.cancel();
}
bool GLGizmoPainterBase::finish_queued_paint_input()
{
    m_gpu_region_pointer_capture = false;
    if (!m_gpu_paint_queue.capturing && !m_gpu_paint_queue_rejected_gesture) return false;
    // Canvas/panel releases and lost-Up recovery also finish Triangle capture.
    // Do not leave its screen anchor available to a subsequent brush gesture.
    if (!m_gpu_paint_queue.pending.empty() &&
        m_gpu_paint_queue.pending.back()->operation == GpuPaintOperationKind::Triangle)
        m_last_mouse_click = Vec2d::Zero();
    m_gpu_paint_brush_input_constraint.reset();
    if (m_gpu_paint_queue.capturing && !m_gpu_paint_queue.pending.empty()) {
        const auto& stroke = *m_gpu_paint_queue.pending.back();
        Vec3f low = stroke.samples.front().p0, high = low;
        for (const auto& sample : stroke.samples) { low = low.cwiseMin(sample.p0); high = high.cwiseMax(sample.p0); }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result=sealed queue_id=" << stroke.id
                << " target=" << stroke.target << " samples=" << stroke.samples.size()
                << " local_min=" << low.x() << ',' << low.y() << ',' << low.z()
                << " local_max=" << high.x() << ',' << high.y() << ',' << high.z();
        });
    }
    gpu_paint_stop_queued_input(m_gpu_paint_queue, m_gpu_paint_input_gate,
        m_gpu_paint_queue_rejected_gesture, m_gpu_region_pointer_capture, 0u);
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); return true;
}
bool GLGizmoPainterBase::handle_gpu_paint_queue_mouse(const wxMouseEvent& event)
{
    auto& queue = m_gpu_paint_queue;
    if ((event.LeftUp() || event.RightUp()) && m_gpu_paint_queue_rejected_gesture) return finish_queued_paint_input();
    if (queue.capturing && event.Moving() &&
        !(queue.pending.back()->right_button ? event.RightIsDown() : event.LeftIsDown()))
        finish_queued_paint_input();
    if (m_gpu_paint_queue_rejected_gesture) return event.Dragging();
    const bool capturing_right = queue.capturing && !queue.pending.empty() && queue.pending.back()->right_button;
    const bool right_down = (event.RightDown() || event.RightDClick()) &&
        gpu_paint_pointer_button_supported(true, int(get_right_button_state_type()));
    const bool down = event.LeftDown() || event.LeftDClick() || right_down;
    if (down && !event.CmdDown() && queue.published_undo_pending) {
        m_gpu_paint_queue_rejected_gesture = true;
        return true;
    }
    if (down) {
        cancel_gpu_paint_page_preparation("queued_input");
        if (!event.CmdDown()) cancel_gpu_paint_idle_cold_history("queued_input");
    }
    const bool up = (capturing_right ? event.RightUp() : event.LeftUp()) && queue.capturing != 0;
    if (!down && !up && !(event.Dragging() && queue.capturing)) return false;
    if (!queue.capturing && !gpu_multipart_height_enabled() && !(gpu_paint_finalization_active() || !queue.pending.empty() || !queue.undone.empty())) return false;
    if (down && (event.CmdDown() || m_tool_type != ToolType::BRUSH ||
        (m_cursor_type != TriangleSelector::CIRCLE && m_cursor_type != TriangleSelector::SPHERE && m_cursor_type != TriangleSelector::HEIGHT_RANGE))) {
        if (!event.CmdDown() && queue.pending.empty() && !gpu_paint_finalization_active()) {
            queue.undone.clear(); ++queue.revision; // a new CPU operation branches redo too
        }
        return false;
    }
    if (!m_gpu_paint_acceleration.available() ||
        gpu_paint_requested_hierarchy_rollout_stage() != GpuPaintHierarchyRolloutStage::HierarchyAuthority) return false;
    if (down && (queue.failed || queue.published_undo_pending ||
        m_gpu_paint_queue_deactivation || m_gpu_paint_deferred_deactivation)) {
        m_gpu_paint_queue_rejected_gesture = true; return true;
    }
    // The accepted gesture owns its screen axis across deferred Page preparation.
    // Constrain before interpolation and raycast, including the final Up sample.
    const Vec2d raw_mouse(event.GetX(), event.GetY());
    const Vec2d mouse = down ? raw_mouse : m_gpu_paint_brush_input_constraint.project(raw_mouse);
    if (!down && !up && queue.capturing && m_gpu_paint_queue_last_mouse.x() >= 0) {
        const Vec2d from = m_gpu_paint_queue_last_mouse;
        const Vec2d to = mouse;
        const double distance = (to - from).norm();
        if (distance > 12.0) {
            const int steps = int(std::ceil(distance / 8.0));
            for (int i = 1; i < steps && queue.capturing; ++i) {
                wxMouseEvent intermediate(event);
                const Vec2d at = from + (to - from) * (double(i) / steps);
                intermediate.SetX(int(std::round(at.x()))); intermediate.SetY(int(std::round(at.y())));
                handle_gpu_paint_queue_mouse(intermediate);
            }
            if (!queue.capturing) return true;
        }
    }
    const ModelObject* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || object->id() != m_old_mo_id || instance < 0 || size_t(instance) >= object->instances.size()) {
        if (queue.capturing) { fail_gpu_paint_queue("source_changed"); return true; } return false;
    }
    const auto* mi = object->instances[instance];
    std::vector<const ModelVolume*> volumes;
    std::vector<Transform3d> transforms;
    for (const auto* volume : object->volumes) if (volume->is_model_part()) {
        volumes.push_back(volume);
        if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
            Transform3d t = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
            t.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) + mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
            transforms.push_back(t);
        } else transforms.push_back(mi->get_transformation().get_matrix() * volume->get_matrix());
    }
    if (!m_is_set_height_start_z_by_imgui) {
        if (m_cursor_type == TriangleSelector::CIRCLE)
            invalidate_raycast_cache();
        update_raycast_cache(mouse, wxGetApp().plater()->get_camera(), transforms);
    }
    if (m_rr.mesh_id < 0 || size_t(m_rr.mesh_id) >= volumes.size()) {
        if (up) return finish_queued_paint_input();
        // A gap breaks the capsule. Never join unrelated visible surfaces.
        m_gpu_paint_queue_last_mouse = Vec2d::Constant(-1.0);
        return queue.capturing != 0;
    }
    const int mesh_idx = m_rr.mesh_id;
    GpuPaintQueuedStroke frozen;
    if (down) {
        if (m_gpu_paint_legacy_import_deferred_for_history &&
            m_parent.make_current_for_postinit())
            resume_gpu_paint_legacy_import_for_edit();
        if (m_gpu_paint_entry_conversion_active) return true;
        const auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        if (!resources) return false;
        if (evaluate_gpu_stroke_preview_support(mesh_idx, right_down ? Button::Right : Button::Left, event.ShiftDown()) != GpuPaintStrokeSupportReason::Supported ||
            gpu_paint_path_config_for_current_scope().rollout_stage == GpuPaintHierarchyRolloutStage::Disabled) {
            m_gpu_paint_queue_rejected_gesture = true;
            wxGetApp().plater()->get_notification_manager()->push_notification(
                NotificationType::GpuPaintInputBusy, NotificationManager::NotificationLevel::RegularNotificationLevel,
                _u8L("This tool operation must wait until pending painting finishes."));
            return true;
        }
        frozen.object_id = object->id().id; frozen.volume_id = volumes[mesh_idx]->id().id;
        frozen.mesh_idx = mesh_idx; frozen.mesh_revision = resources->mesh_revision;
        frozen.transform = transforms[mesh_idx]; frozen.cursor = m_cursor_type;
        frozen.right_button = right_down;
        frozen.target = event.ShiftDown() ? 0u : uint32_t(right_down ? get_right_button_state_type() : get_left_button_state_type());
        frozen.radius = m_cursor_type == TriangleSelector::HEIGHT_RANGE ? m_cursor_height : m_cursor_radius;
        const auto& camera = wxGetApp().plater()->get_camera();
        frozen.camera = (frozen.transform.inverse() * camera.get_position()).cast<float>();
        if (frozen.cursor == TriangleSelector::CIRCLE && camera.get_type() == Camera::EType::Ortho)
            frozen.projection = GpuPaintBrushProjection::orthographic(frozen.transform, camera.get_dir_forward());
        frozen.clipping = get_clipping_plane_in_volume_coordinates(frozen.transform);
        frozen.overhang_angle = overhang_filter_angle(-1.f);
        frozen.precision = surface_paint_default_precision_contract();
        if (frozen.cursor == TriangleSelector::HEIGHT_RANGE)
            frozen.precision.epsilon_abs = 0.1f;
        frozen.triangle_splitting = m_triangle_splitting_enabled;
        if (frozen.cursor == TriangleSelector::HEIGHT_RANGE && volumes.size() > 1u) {
            if (m_is_set_height_start_z_by_imgui)
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_multipart_height_input source=editor lower_z=" << m_height_start_z_in_imgui;
                });
            try {
                frozen.multipart = std::make_shared<GpuPaintMultipartHeight>();
                auto& group = *frozen.multipart;
                group.instance_id = mi->id().id;
                group.parts.reserve(volumes.size());
                for (size_t j = 0; j < volumes.size(); ++j) {
                    const auto* mesh = m_gpu_paint_resources->mesh(int(j));
                    const auto* tree = paint_chunk_tree(int(j));
                    const auto& t = transforms[j];
                    if (!mesh || !tree || tree->empty() || !tree->mesh_bbox().defined ||
                        !t.matrix().allFinite() || t.linear().determinant() == 0.) {
                        fail_gpu_paint_queue("height_geometry_missing"); return true;
                    }
                    auto& part = group.parts.emplace_back();
                    part.volume_id = volumes[j]->id().id;
                    part.mesh_revision = mesh->mesh_revision;
                    part.transform = t;
                    part.clipping = get_clipping_plane_in_volume_coordinates(t);
                    const auto& box = tree->mesh_bbox();
                    const Vec3d row = t.linear().row(2).transpose();
                    const double mid = t.translation().z() + row.dot((box.max + box.min) * 0.5);
                    const double extent = row.cwiseAbs().dot((box.max - box.min) * 0.5);
                    part.low = mid - extent;
                    part.high = mid + extent;
                }
                frozen.multipart_bytes = sizeof(group) + group.parts.capacity() * sizeof(GpuPaintMultipartHeight::Part);
            } catch (const std::bad_alloc&) {
                fail_gpu_paint_queue("height_capture_allocation"); return true;
            }
        }
    }
    const auto& stroke = down ? frozen : *queue.pending.back();
    if (stroke.multipart) {
        const auto& group = *stroke.multipart;
        if (stroke.object_id != object->id().id || group.instance_id != mi->id().id ||
            group.parts.size() != volumes.size() || group.parts[mesh_idx].volume_id != volumes[mesh_idx]->id().id ||
            !group.parts[mesh_idx].transform.matrix().isApprox(transforms[mesh_idx].matrix(), 1e-10)) {
            fail_gpu_paint_queue("height_transform_changed"); return true;
        }
    } else if (stroke.mesh_idx != mesh_idx || !stroke.transform.matrix().isApprox(transforms[mesh_idx].matrix(), 1e-10)) {
        if (up) return finish_queued_paint_input();
        m_gpu_paint_queue_last_mouse = Vec2d::Constant(-1.0); return true;
    }
    GpuPaintStrokeBrushSample sample;
    sample.clipping = stroke.clipping;
    sample.overhang_angle = stroke.overhang_angle;
    sample.cursor_type = stroke.cursor; sample.radius = stroke.radius; sample.state_value = stroke.target;
    sample.p0 = m_rr.hit; sample.facet_hint = int(m_rr.facet);
    if (stroke.multipart && stroke.mesh_idx != mesh_idx) {
        const Vec3d hit = transforms[mesh_idx] * sample.p0.cast<double>();
        sample.p0 = (stroke.transform.inverse() * hit).cast<float>();
    }
    if (stroke.cursor == TriangleSelector::HEIGHT_RANGE && m_is_set_height_start_z_by_imgui) {
        Vec3d world = stroke.transform * sample.p0.cast<double>(); world.z() = m_height_start_z_in_imgui;
        sample.p0 = (stroke.transform.inverse() * world).cast<float>();
    }
    sample.dir = stroke.projection.direction(sample.p0, stroke.camera);
    if (!stroke.multipart)
        gpu_paint_compute_facet_barycentric(volumes[mesh_idx]->mesh(), size_t(sample.facet_hint), sample.p0, sample.hit_barycentric);
    sample.seed_cell_id = sample.facet_hint;
    if (!down && !stroke.samples.empty()) {
        const auto& last = stroke.samples.back();
        if ((sample.p0 - last.p0).squaredNorm() < 1e-12f ||
            (stroke.cursor == TriangleSelector::HEIGHT_RANGE &&
             std::abs(stroke.transform.linear().row(2).dot((sample.p0 - last.p0).cast<double>())) <= 1e-6)) {
            if (up) finish_queued_paint_input(); return true;
        }
        if (stroke.cursor != TriangleSelector::HEIGHT_RANGE && m_gpu_paint_queue_last_mouse.x() >= 0 &&
            (mouse - m_gpu_paint_queue_last_mouse).norm() <= 64.0) {
            sample.mode = GpuPaintStrokeBrushMode::Capsule;
            // Keep p0 on the current facet so its barycentric root hint is valid.
            sample.p1 = last.p0;
        }
    }
    bool accepted = false;
    bool allocation_failed = false;
    try { accepted = down ? queue.begin(std::move(frozen), sample) : queue.append(sample); }
    catch (const std::bad_alloc&) { allocation_failed = true; }
    if (accepted && queue.pending.back()->multipart) {
        auto& input = *queue.pending.back();
        auto& preview = input.multipart->preview;
        const double lower = input.transform.linear().row(2).dot(sample.p0.cast<double>());
        try {
            const auto capacity = preview.bands.capacity();
            if (!gpu_paint_append_height_range_preview(preview, lower, sample.radius, input.target)) {
                fail_gpu_paint_queue("height_preview_invalid"); return true;
            }
            input.multipart_bytes += (preview.bands.capacity() - capacity) * sizeof(preview.bands.front());
        } catch (const std::bad_alloc&) {
            fail_gpu_paint_queue("height_preview_allocation"); return true;
        }
    }
    if (accepted && gpu_paint_i1_opted_in() && sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
        const auto& actual = *queue.pending.back();
        const auto accepted_context = capture_gpu_paint_accepted_height_context(mesh_idx, volumes[mesh_idx]->mesh(),
            actual.transform, actual.clipping, GpuPaintAcceptedHeightOrigin::Queued);
        gpu_paint_i1_queue_accepted(actual.id, actual.samples.size(), sample, actual.precision, accepted_context);
    }
    if (!accepted) {
        // Retain the accepted prefix, stop this gesture, and let the consumer
        // free capacity. A later physical Down can try again after completion.
        gpu_paint_stop_queued_input(queue, m_gpu_paint_input_gate,
            m_gpu_paint_queue_rejected_gesture, m_gpu_region_pointer_capture,
            up ? 0u : (stroke.right_button ?
                GpuPaintSingleStrokeInputGate::right : GpuPaintSingleStrokeInputGate::left));
        m_gpu_paint_brush_input_constraint.reset();
        notify_gpu_paint_input_rejection(queue, allocation_failed);
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_queue result=input_full bytes=" << queue.bytes(); });
    } else if (down) {
        const auto accepted_cursor = queue.pending.back()->cursor;
        if (accepted_cursor == TriangleSelector::CIRCLE || accepted_cursor == TriangleSelector::SPHERE)
            m_gpu_paint_brush_input_constraint.begin(mouse, m_vertical_only, m_horizontal_only);
        else
            m_gpu_paint_brush_input_constraint.reset();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result=accepted queue_id=" << queue.capturing
                << " target=" << sample.state_value << " pending=" << queue.pending.size();
        });
    }
    m_gpu_paint_queue_last_mouse = mouse;
    if (up) finish_queued_paint_input();
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame(); return true;
}
void GLGizmoPainterBase::adopt_gpu_paint_queue_stroke(Button stroke_button)
{
    auto& queue = m_gpu_paint_queue;
    if (queue.executing) return;
    const auto& session = m_gpu_paint_stroke_session;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || instance < 0 || size_t(instance) >= object->instances.size() || session.cpu_replay_samples.empty()) return;
    try {
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (PageHoverTest::queue_owner_allocation_failure_for_test())
            throw std::bad_alloc();
#endif
        auto value = std::make_shared<GpuPaintQueuedStroke>();
        value->id = queue.next_id++; value->object_id = object->id().id;
        value->mesh_idx = session.mesh_idx; value->mesh_revision = session.mesh_revision;
        int index = 0;
        const auto* mi = object->instances[instance];
        for (const auto* v : object->volumes) if (v->is_model_part()) {
            if (index++ != session.mesh_idx) continue;
            value->volume_id = v->id().id;
            value->transform = mi->get_transformation().get_matrix() * v->get_matrix();
            if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
                value->transform = mi->get_assemble_transformation().get_matrix() * v->get_matrix();
                value->transform.translate(v->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) + mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
            }
        }
        value->triangle_splitting = m_triangle_splitting_enabled;
        value->right_button = stroke_button == Button::Right;
        value->samples = session.cpu_replay_samples;
        value->brush_preview_reachable_facets =
            session.brush_preview_reachable_facets;
        value->preview_owner_stroke_id = session.stroke_id;
        value->cursor = value->samples.front().cursor_type; value->target = value->samples.front().state_value;
        value->overhang_angle = session.overhang_angle;
        value->radius = value->samples.front().radius; value->precision = session.precision_contract;
        value->camera = (value->transform.inverse() * m_gpu_paint_finalization_camera_position).cast<float>();
        // Adoption runs at lift-off. Preserve the original ray for a queued
        // redo even if the view has since changed.
        if (value->cursor == TriangleSelector::CIRCLE && wxGetApp().plater()->get_camera().get_type() == Camera::EType::Ortho)
            value->projection.parallel_ray = value->samples.front().dir;
        value->clipping = get_clipping_plane_in_volume_coordinates(value->transform);
        value->sealed = value->already_submitted = true;
        value->original_authority_stroke = true;
        value->next_sample = value->samples.size();
        queue.pending.push_front(std::move(value)); queue.executing = queue.pending.front()->id;
        queue.undone.clear(); ++queue.revision;
        gpu_paint_i1_adopt(session, queue.executing, queue.pending.front()->preview_owner_stroke_id, queue.pending.front()->original_authority_stroke);
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_queue result=adopted queue_id=" << queue.executing << " stroke_id=" << session.stroke_id; });
    } catch (const std::bad_alloc&) {
        // The original accepted transaction keeps its existing owner and drains.
        // Refuse additional input; do not pretend it was undone or published.
        fail_gpu_paint_queue("input_owner_allocation");
    }
}

bool GLGizmoPainterBase::gpu_paint_region_drain_active() const
{
    const auto& queue = m_gpu_paint_queue;
    if (m_state != On || queue.failed || queue.pending.empty()) return false;
    const auto& stroke = *queue.pending.front();
    const auto& session = m_gpu_paint_stroke_session;
    return stroke.sealed && stroke.region_progress_enabled && stroke.region_members &&
        queue.executing == stroke.id && !stroke.authority_committed &&
        session.active && session.stroke_id == stroke.preview_owner_stroke_id &&
        session.mesh_idx == stroke.mesh_idx &&
        session.working_operation == GpuPaintWorkingOperation::RegionCells &&
        session.persistent_hierarchy_page_native_fast_path &&
        !session.persistent_hierarchy_working_failed &&
        !m_gpu_paint_finalization_page_authority_published &&
        (m_gpu_paint_finalization_state == GpuPaintFinalizationState::Idle ||
         m_gpu_paint_finalization_state == GpuPaintFinalizationState::Draining);
}

void GLGizmoPainterBase::schedule_gpu_paint_queue()
{
    if (m_gpu_paint_queue_tick || m_gpu_paint_queue.failed || m_gpu_paint_queue.pending.empty() || gpu_paint_finalization_active()) return;
    auto& queue = m_gpu_paint_queue;
    const auto generation = m_gpu_paint_callback_generation;
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const auto& stroke = *queue.pending.front();
    if (stroke.clear_all_cold_waiting && stroke.clear_all_cold_history &&
        !stroke.clear_all_cold_notified)
        return;
    const uint64_t now = PaintProfiling::timestamp_us();
    const uint64_t retry_after_us = stroke.clear_all_cold_waiting ?
        stroke.clear_all_poll_after_us : stroke.preparation_poll_after_us;
    const bool region_progress = gpu_paint_region_drain_active();
    const uint64_t delay_us = retry_after_us > now ? retry_after_us - now :
        (region_progress ? 1000u : 0u);
    if (delay_us != 0u) {
        if (queue.wakeup && (queue.wakeup_owner_generation != generation ||
                             queue.wakeup_region_progress != region_progress))
            queue.cancel_wakeup();
        try {
            if (!queue.wakeup) {
                const uint64_t ticket = ++queue.wakeup_ticket;
                auto* app = &wxGetApp();
                const uint64_t queue_id = stroke.id;
                const auto callback = [this, lifetime, generation, ticket, queue_id](const GpuPaintProgressDelivery&) {
                    if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
                        ticket != m_gpu_paint_queue.wakeup_ticket ||
                        m_gpu_paint_queue.pending.empty() ||
                        m_gpu_paint_queue.pending.front()->id != queue_id)
                        return;
                    m_gpu_paint_queue_tick = false;
                    advance_gpu_paint_queue();
                };
                const GpuPaintProgressWakeup::Notification fallback =
                    [app, callback](const GpuPaintProgressDelivery& receipt) {
                        app->CallAfter([callback, receipt] { callback(receipt); });
                    };
                auto delivery = fallback;
                bool native_owner = false;
                const char* native = std::getenv("CREALITY_GPU_PAINT_NATIVE_PROGRESS");
                if (region_progress && (!native || native[0] != '0' || native[1] != '\0'))
                    delivery = GpuPaintProgressWakeup::MakeOwnerNotification(
                        [app, callback](const GpuPaintProgressDelivery& receipt) {
                            try { callback(receipt); }
                            catch (...) {
                                const auto error = std::current_exception();
                                app->CallAfter([error] { std::rethrow_exception(error); });
                            }
                        }, fallback, native_owner);
                queue.wakeup = std::make_shared<GpuPaintProgressWakeup>(std::move(delivery));
                queue.wakeup_owner_generation = generation;
                queue.wakeup_region_progress = region_progress;
                if (region_progress) PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_region_progress result=armed queue_id=" << queue_id
                        << " route=" << (native_owner ? "windows_owner_message" : "call_after")
                        << " max_pending_ticks=1 gl_owner_unchanged=1 bounded_poll=1";
                });
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=" << (stroke.clear_all_cold_waiting ?
                            "gpu_paint_clear_all_history_wait" : "gpu_paint_queue_preparation_wait")
                        << " result=armed"
                        << " queue_id=" << stroke.id
                        << " slot_retry_interval_ms=" << (stroke.clear_all_cold_waiting ?
                            kGpuPaintColdPrerequisiteRetryMs : kGpuPaintCpuWaitIntervalMs)
                        << " worker_wait=" << (stroke.clear_all_cold_waiting ?
                            "completion_notification" : "bounded_prerequisite_retry")
                        << " max_pending_ticks=1 canvas_refresh_requested=0";
                });
            }
            m_gpu_paint_queue_tick = true;
            if (queue.wakeup->StartOnce(int((delay_us + 999u) / 1000u)))
                return;
        } catch (...) {}
        // Preserve the input rather than admitting a busy fallback loop.
        fail_gpu_paint_queue(stroke.clear_all_cold_waiting ?
            "clear_all_wakeup_unavailable" : "preparation_wakeup_unavailable");
        return;
    }
    queue.cancel_wakeup();
    const uint64_t ticket = queue.wakeup_ticket;
    m_gpu_paint_queue_tick = true;
    wxGetApp().CallAfter([this, lifetime, generation, ticket]() {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
            ticket != m_gpu_paint_queue.wakeup_ticket)
            return;
        m_gpu_paint_queue_tick = false; advance_gpu_paint_queue();
    });
}

bool GLGizmoPainterBase::ensure_gpu_paint_region_store_projection(
    int mesh_idx, bool* deferred) try
{
    if (deferred != nullptr) *deferred = false;
    if (mesh_idx < 0 || static_cast<size_t>(mesh_idx) >=
            m_gpu_paint_stroke_resources.size())
        return false;

    auto* stroke = gpu_paint_stroke_mesh(mesh_idx);
    auto* render = m_gpu_paint_resources != nullptr ?
        m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (stroke == nullptr)
        return false;
    if (render == nullptr)
        return stroke->sparse_hierarchy_store.initialized;
    const auto residency = render->paged_store_residency != nullptr ?
        render->paged_store_residency : render->page_authority_residency_pending;
    if (residency == nullptr)
        return stroke->sparse_hierarchy_store.initialized;
    const auto owner = residency->canonical_store_owner();
    if (owner == nullptr)
        return stroke->sparse_hierarchy_store.initialized;
    const auto page = owner->current_page_baseline();
    const bool implicit_default = page.valid() && page.receipt == nullptr;
    const bool retained_store_projection = page.valid() && page.receipt != nullptr &&
        page.receipt->provenance() == GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection;
    if (!owner->page_authority_active() && !implicit_default && !retained_store_projection)
        return stroke->sparse_hierarchy_store.initialized;
    if (render->page_authority_residency_pending != nullptr ||
        residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) {
        if (deferred != nullptr) *deferred = true;
        return false;
    }
    const auto baseline_exact = [](const GpuPaintCanonicalPageBaseline& lhs,
                                   const GpuPaintCanonicalPageBaseline& rhs) {
        return lhs.valid() && rhs.valid() && lhs.revision == rhs.revision &&
            lhs.semantic_identity == rhs.semantic_identity &&
            lhs.root_count == rhs.root_count && lhs.default_state == rhs.default_state &&
            lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
            lhs.canonical_source == rhs.canonical_source &&
            lhs.page_authority == rhs.page_authority &&
            lhs.cpu_store_fallback_available == rhs.cpu_store_fallback_available &&
            lhs.compatibility_identity_available == rhs.compatibility_identity_available &&
            (!lhs.compatibility_identity_available ||
             lhs.compatibility_identity == rhs.compatibility_identity);
    };
    const auto source_still_exact = [&]() {
        const auto* mirror = m_cpu_facet_state_mirror != nullptr ?
            m_cpu_facet_state_mirror->mesh(mesh_idx) : nullptr;
        return page.valid() && (page.page_authority || implicit_default || retained_store_projection) &&
            !owner->page_authority_circuit_broken() &&
            render->paged_store_residency == residency &&
            render->page_authority_residency_pending == nullptr &&
            residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            residency->canonical_store_owner() == owner &&
            baseline_exact(residency->page_baseline(), page) &&
            baseline_exact(owner->current_page_baseline(), page) &&
            page.root_count == stroke->source_facet_count &&
            page.root_count == render->source_facet_count &&
            page.revision.mesh_revision == stroke->mesh_revision &&
            page.revision.domain_revision == stroke->domain_revision &&
            page.revision.mesh_revision == render->mesh_revision &&
            page.revision.domain_revision == render->domain_revision &&
            mirror != nullptr && mirror->commit_revision == page.revision.commit_revision;
    };
    if (!source_still_exact())
        return false;

    const bool had_store = stroke->sparse_hierarchy_store.initialized;
    const auto previous_revision = had_store ?
        stroke->sparse_hierarchy_store.store.revision() : SurfacePaintRevision {};
    if (had_store && page.compatibility_identity_available &&
        stroke->sparse_hierarchy_store.facet_count == page.root_count &&
        previous_revision == page.revision &&
        stroke->sparse_hierarchy_store.store.identity() == page.compatibility_identity)
        return true;

    // Page history can restore an older revision or branch at the same commit
    // number. The CPU Store is only a derived selection view; rebuild it from
    // the exact installed Page owner instead of rejecting the valid history
    // target because its stale compatibility copy has a larger revision.
    GpuPaintSparseHierarchyStoreOwner projected;
    SurfacePaintSparseStructuralStore projected_store;
    const size_t node_budget = gpu_paint_sparse_hierarchy_node_budget();
    if (implicit_default) {
        // The trusted origin has no receipt/CPU projection worker. Its empty
        // sparse hierarchy is bounded independently of the model's face count.
        SurfacePaintHierarchySnapshot empty;
        empty.default_state = page.default_state;
        SurfacePaintSparseStructuralSnapshotReceipt validated;
        if (!SurfacePaintSparseStructuralSnapshotReceipt::validate(empty, validated) ||
            SurfacePaintSparseStructuralStore::build_shared_verified(page.revision,
                node_budget, validated.hierarchy_shared(), validated.identity(), projected_store) !=
                    SurfacePaintSparseStructuralStoreStatus::Applied)
            return false;
    } else {
        GpuPaintCanonicalStoreShadowReport report;
        const auto store = owner->require_cpu_store_projection(0u, report);
        const auto projected_value = owner->current();
        if (!source_still_exact() || projected_value == nullptr ||
            !projected_value->matches(page.revision, page.semantic_identity))
            return false;
        if (store == nullptr) {
            // Journal-backed Page receipts may already retain a verified CPU
            // hierarchy without the optional materialized Store wrapper.
            const auto hierarchy = projected_value->cpu_hierarchy_owner();
            if (hierarchy != nullptr &&
                projected_value->compatibility_identity_available() &&
                hierarchy->default_state() == page.default_state &&
                (!page.compatibility_identity_available ||
                 projected_value->identity() == page.compatibility_identity)) {
                if (SurfacePaintSparseStructuralStore::build_shared_verified(page.revision,
                        node_budget, hierarchy, projected_value->identity(), projected_store) !=
                            SurfacePaintSparseStructuralStoreStatus::Applied)
                    return false;
            } else {
                const bool pending = report.projection_status ==
                    GpuPaintCanonicalStoreProjectionStatus::Pending;
                if (deferred != nullptr) *deferred = pending;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_region_page_projection"
                        << " mesh_idx=" << mesh_idx
                        << " result=" << (pending ? "deferred" : "rejected")
                        << " revision=" << page.revision.commit_revision
                        << " source=page_authority projection_status="
                        << gpu_paint_canonical_store_projection_status_name(report.projection_status);
                });
                return false;
            }
        } else {
            if (projected_value->cpu_hierarchy_owner() != store->hierarchy_shared() ||
                store->hierarchy().default_state() != page.default_state ||
                (page.compatibility_identity_available &&
                 store->identity() != page.compatibility_identity) ||
                (store->revision() != page.revision &&
                 store->revision() != projected_value->evidence_revision()))
                return false;
            if (store->revision() == page.revision) {
                projected_store = *store;
            } else {
                // Compatibility history may relabel retained Page evidence.
                // The owner proves its hierarchy before we rebind metadata.
                if (SurfacePaintSparseStructuralStore::build_shared_verified(page.revision,
                        node_budget, store->hierarchy_shared(), store->identity(), projected_store) !=
                            SurfacePaintSparseStructuralStoreStatus::Applied)
                    return false;
            }
        }
    }
    projected.store = std::move(projected_store);
    if (!source_still_exact() || projected.store.revision() != page.revision ||
        projected.store.hierarchy().default_state() != page.default_state)
        return false;

    projected.initialized = true;
    projected.facet_count = page.root_count;
    projected.last_stroke_id = page.revision.stroke_id;
    stroke->sparse_hierarchy_store = std::move(projected);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_region_page_projection"
            << " mesh_idx=" << mesh_idx << " result=ready"
            << " revision=" << page.revision.commit_revision
            << " stroke_id=" << page.revision.stroke_id
            << " previous_store_revision=" << previous_revision.commit_revision
            << " previous_store_stroke_id=" << previous_revision.stroke_id
            << " source=" << (implicit_default ? "implicit_default_page" : "page_authority")
            << " owner_residency_exact=1 authority_unchanged=1";
    });
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

void GLGizmoPainterBase::advance_gpu_paint_queue()
{
    auto& queue = m_gpu_paint_queue;
    if (m_gpu_page_fill_session && (m_state != On || queue.failed || queue.pending.empty() || queue.executing))
        m_gpu_page_fill_session->cancel_fill();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (m_state != On || queue.failed || queue.pending.empty() || queue.executing)
        PageHoverTest::cancel_fill(this);
#endif
    if (m_state != On || queue.failed || queue.pending.empty() || gpu_paint_finalization_active()) return;
    auto& input = *queue.pending.front();
    if (!input.sealed) return; // capture remains independent of GPU ownership
    if (input.preparation_poll_after_us > PaintProfiling::timestamp_us()) {
        schedule_gpu_paint_queue();
        return;
    }
    input.preparation_poll_after_us = 0u;
    if (input.multipart && !input.multipart->job && !prepare_gpu_height_part(input)) return;
    auto& stroke = input.multipart ? *input.multipart->job : input;
    if (stroke.clear_all_cold_waiting) {
        if (stroke.clear_all_cold_history && !stroke.clear_all_cold_notified)
            return;
        const uint64_t now = PaintProfiling::timestamp_us();
        if (now < stroke.clear_all_poll_after_us) {
            schedule_gpu_paint_queue();
            return;
        }
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
        const auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(stroke.mesh_idx) : nullptr;
        const auto residency = render ? render->paged_store_residency : nullptr;
        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
        // A pending worker needs no GL, residency staging or history-identity
        // construction. All executor/source checks run again before adoption.
        if (owner && mirror && stroke.clear_all_receipt &&
            render->mesh_revision == stroke.mesh_revision && !owner->page_authority_circuit_broken()) {
            const auto predecessor = owner->current_page_baseline();
            if (predecessor.valid() && mirror->commit_revision == predecessor.revision.commit_revision &&
                predecessor.semantic_identity == stroke.clear_all_receipt->predecessor_page_semantic_identity() &&
                predecessor.revision.commit_revision == stroke.clear_all_receipt->base_commit_revision()) {
                ++stroke.clear_all_cold_poll_count;
                using ColdStatus = GpuPaintCanonicalStoreColdHistoryStatus;
                ColdStatus status = ColdStatus::Pending;
                if (stroke.clear_all_cold_history) {
                    status = owner->poll_cold_history(stroke.clear_all_cold_history, stroke.clear_all_cold_report);
                } else {
                    start_gpu_paint_clear_all_cold_history(stroke);
                    if (!stroke.clear_all_cold_history && !stroke.clear_all_cold_report.retryable)
                        status = ColdStatus::Rejected;
                }
                if (status == ColdStatus::Pending) {
                    stroke.clear_all_poll_after_us = PaintProfiling::timestamp_us() + clear_all_cold_slot_retry_us;
                    schedule_gpu_paint_queue();
                    return;
                }
            }
        }
        stroke.clear_all_cold_waiting = false;
        stroke.clear_all_poll_after_us = 0u;
        queue.cancel_wakeup();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_clear_all_history_wait result=resuming"
                << " queue_id=" << stroke.id << " polls=" << stroke.clear_all_cold_poll_count
                << " elapsed_us=" << PaintProfiling::timestamp_us() - stroke.clear_all_started_us
                << " full_predecessor_recheck=1";
        });
    }
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const ModelVolume* volume = nullptr;
    if (object && object->id().id == stroke.object_id)
        for (const auto* v : object->volumes) if (v->id().id == stroke.volume_id) volume = v;
    if (!m_parent.make_current_for_postinit()) {
        input.preparation_poll_after_us = PaintProfiling::timestamp_us() +
            uint64_t(kGpuPaintCpuWaitIntervalMs) * 1000u;
        schedule_gpu_paint_queue();
        return;
    }
    const auto defer_preparation = [&]() {
        // This continuation owns GL submission; a private prerequisite must
        // not need a canvas swap to make its upload/fence progress.
        ::Slic3r::GUI::paint_compute::Flush();
        input.preparation_poll_after_us = PaintProfiling::timestamp_us() +
            uint64_t(kGpuPaintCpuWaitIntervalMs) * 1000u;
        ++stroke.preparation_retry_count;
        schedule_gpu_paint_queue();
    };
    if (m_gpu_page_fill_session) {
        m_gpu_page_fill_session->cancel();
        const auto retirement = m_gpu_page_fill_session->poll_contour_retirement();
        if (retirement == PageFill::ContourRetirement::Pending) { defer_preparation(); return; }
        if (retirement == PageFill::ContourRetirement::Rejected) {
            fail_gpu_paint_queue("page_fill_contour_retirement", m_gpu_page_fill_session->observation().error.data()); return;
        }
    }
    if (m_gpu_page_gap_session) {
        m_gpu_page_gap_session->deactivate();
        const auto retirement = m_gpu_page_gap_session->poll_retirement();
        if (retirement == PageFill::ContourRetirement::Pending) { defer_preparation(); return; }
        if (retirement == PageFill::ContourRetirement::Rejected) {
            fail_gpu_paint_queue("page_gap_preview_retirement"); return;
        }
    }
    // A preceding compatibility operation may have reseeded the baseline.
    // Rebuild before borrowing any render/Store pointer for this executor.
    const auto saved_tool = m_tool_type;
    const auto saved_cursor = m_cursor_type;
    m_tool_type = ToolType::BRUSH; m_cursor_type = stroke.cursor;
    ensure_gpu_paint_mesh_resources(); ensure_gpu_paint_stroke_resources();
    m_tool_type = saved_tool; m_cursor_type = saved_cursor;
    SurfacePaintTransformMetric metric;
    const auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
    if (!volume || !resources || resources->mesh_revision != stroke.mesh_revision ||
        !gpu_paint_transform_metric(stroke.mesh_idx, metric) ||
        !metric.local_to_world_linear.isApprox(stroke.transform.linear(), 1e-10)) {
        fail_gpu_paint_queue("source_changed"); return;
    }
    const int instance = m_parent.get_selection().get_instance_idx();
    if (instance < 0 || size_t(instance) >= object->instances.size()) { fail_gpu_paint_queue("instance_changed"); return; }
    const auto* mi = object->instances[instance];
    Transform3d current_transform = mi->get_transformation().get_matrix() * volume->get_matrix();
    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
        current_transform = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
        current_transform.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) + mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
    }
    if (!current_transform.matrix().isApprox(stroke.transform.matrix(), 1e-10)) { fail_gpu_paint_queue("transform_changed"); return; }
    if (stroke.operation == GpuPaintOperationKind::ClearAll) {
        const auto* source = gpu_paint_stroke_mesh(stroke.mesh_idx);
        if (!source || source->authority_mesh_identity != volume->mesh_ptr()) {
            fail_gpu_paint_queue("source_changed"); return;
        }
        advance_gpu_paint_clear_all(stroke);
        return;
    }
    const auto execute_before_gpu = [&]() {
        bool deferred = false;
        bool completed = false;
        try { completed = execute_cpu_paint_operation(stroke, &deferred); }
        catch (...) {
            // CPU publication handles its own post-commit failures. Anything
            // escaping preparation leaves this immutable input owned by queue.
            deferred = false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_cpu_admission result=exception"
                    << " queue_id=" << stroke.id << " input_retained=1";
            });
        }
        if (deferred) {
            defer_preparation();
        } else if (!completed) {
            fail_gpu_paint_queue("cpu_admission_failed");
        } else {
            const uint64_t id = stroke.id;
            if (stroke.preparation_retry_count != 0u)
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_queue_preparation_wait result=ready"
                        << " queue_id=" << id << " retries=" << stroke.preparation_retry_count
                        << " retry_interval_ms=" << kGpuPaintCpuWaitIntervalMs
                        << " completion=cpu_operation";
                });
            queue.executing = id; queue.complete(id);
            resume_gpu_paint_queue_after_region();
        }
    };
    if (!queue.executing && stroke.cpu_only) {
        execute_before_gpu();
        return;
    }
    std::shared_ptr<GpuPaintRegionEdit> region;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (!queue.executing && stroke.operation == GpuPaintOperationKind::Fill) {
        const auto* owner = gpu_paint_stroke_mesh(stroke.mesh_idx);
        const auto status = PageHoverTest::resolve_fill(this, queue.pending.front(), *resources,
            volume->mesh_ptr(), owner ? owner->facet_topology : nullptr, region);
        if (status == PageHoverTest::FillStatus::Pending) { defer_preparation(); return; }
        if (status == PageHoverTest::FillStatus::Rejected ||
            (status == PageHoverTest::FillStatus::Ready && !region)) {
            fail_gpu_paint_queue("test_page_fill_rejected"); return;
        }
    }
#endif
    // Resolve the sealed Gap plan against its source, even after a tool switch.
    if (!queue.executing && stroke.operation == GpuPaintOperationKind::GapFill &&
        PageFill::PageFillSession::supported(resources)) {
        const auto* owner = gpu_paint_stroke_mesh(stroke.mesh_idx);
        const auto status = m_gpu_page_gap_session ? m_gpu_page_gap_session->resolve_gap(
            queue.pending.front(), *resources, volume->mesh_ptr(), owner ? owner->facet_topology : nullptr,
            m_triangle_selectors[stroke.mesh_idx]->source_neighbors_owner(), region) : PageFill::FillStatus::Rejected;
        if (status != PageFill::FillStatus::Ready || !region) {
            fail_gpu_paint_queue("page_gap_rejected"); return;
        }
    }
    // This intent already passed region admission. Resolve its frozen predicate
    // even if the user has since switched tools; active queries must check staleness.
    // Triangle admission requires the Page backend; the active tool no longer
    // describes this sealed intent. resolve_fill still validates its resources.
    const bool triangle_page_route = stroke.operation == GpuPaintOperationKind::Triangle;
    if (!queue.executing && triangle_page_route) {
        const auto source_status = prepare_gpu_page_triangle_source(stroke.mesh_idx);
        // Pending must still enter resolve_fill so its existing deadline and
        // cancellation cover source preparation as well as selection work.
        if (source_status == GpuPaintPageResidencyTransitionStatus::Rejected) {
            fail_gpu_paint_queue("triangle_page_source_rejected"); return;
        }
    }
    if (!queue.executing && !region && (stroke.operation == GpuPaintOperationKind::Fill || triangle_page_route)) {
        const auto* owner = gpu_paint_stroke_mesh(stroke.mesh_idx);
        auto* session = ensure_gpu_page_fill_session();
        const auto status = session ? session->resolve_fill(queue.pending.front(), *resources,
            volume->mesh_ptr(), owner ? owner->facet_topology : nullptr, region) : PageFill::FillStatus::Rejected;
        if (status == PageFill::FillStatus::Pending) { defer_preparation(); return; }
        if (status == PageFill::FillStatus::Unhandled && stroke.fill_mode == PageFill::SelectionMode::SmartFill) {
            // No Page query backend (for example, Metal without GL 4.3).
            // Preserve the guarded legacy SMART_FILL route before Page authority;
            // never reinterpret this intent as a connected-color region edit.
            stroke.cpu_only = true; execute_before_gpu(); return;
        }
        if (status == PageFill::FillStatus::Rejected ||
            (triangle_page_route && status == PageFill::FillStatus::Unhandled) ||
            (status == PageFill::FillStatus::Ready && !region)) {
            fail_gpu_paint_queue("page_fill_rejected", m_gpu_page_fill_session ?
                m_gpu_page_fill_session->observation().error.data() : nullptr); return;
        }
    }
    if (!queue.executing && stroke.operation != GpuPaintOperationKind::Brush && !region) {
        const uint64_t region_started = PaintProfiling::timestamp_us();
        bool projection_deferred = false;
        const auto* region_owner = gpu_paint_stroke_mesh(stroke.mesh_idx);
        if (region_owner == nullptr ||
            !ensure_gpu_paint_region_store_projection(
                stroke.mesh_idx, &projection_deferred)) {
            if (projection_deferred) {
                defer_preparation();
            } else {
                stroke.cpu_only = true;
                execute_before_gpu();
            }
            return;
        }
        bool deferred = false;
        if (!prepare_exact_legacy_selector_from_authority(stroke.mesh_idx,
                "gpu_region_read_only_selection", false, &deferred)) {
            if (deferred) { defer_preparation(); }
            else fail_gpu_paint_queue("region_source_unavailable");
            return;
        }
        try { region = std::make_shared<GpuPaintRegionEdit>(); }
        catch (const std::bad_alloc&) { fail_gpu_paint_queue("region_allocation"); return; }
        if (stroke.operation == GpuPaintOperationKind::GapFill)
            m_triangle_selectors[stroke.mesh_idx]->set_gap_fill_transform(stroke.transform);
        bool selection_deferred = false;
        if (!m_triangle_selectors[stroke.mesh_idx]->build_gpu_region_edit(stroke.operation,
                stroke.samples.front().p0, stroke.samples.front().facet_hint,
                stroke.target, stroke.fill_angle, stroke.gap_area, *region, &stroke.samples, &selection_deferred,
                stroke.clipping)) {
            if (selection_deferred) {
                defer_preparation();
                return;
            }
            // No GPU samples have been submitted. Execute the frozen input
            // once through the exact CPU path if this region cannot use Page.
            stroke.cpu_only = true;
            execute_before_gpu();
            return;
        }
        const auto* owner = gpu_paint_stroke_mesh(stroke.mesh_idx);
        if (!owner || !owner->sparse_hierarchy_store.initialized) {
            fail_gpu_paint_queue("region_authority_missing"); return;
        }
        region->base_revision = owner->sparse_hierarchy_store.store.revision();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_region_resolve result=ready operation=" << uint32_t(stroke.operation)
                << " queue_id=" << stroke.id << " cells=" << region->cell_count()
                << " base_revision=" << region->base_revision.commit_revision
                << " elapsed_us=" << PaintProfiling::timestamp_us() - region_started
                << " source=exact_selector authority_demoted=0";
        });
    }
    if (region && region->empty()) {
        const uint64_t id = stroke.id;
        queue.executing = id; queue.complete(id);
        if (m_gpu_page_fill_session) m_gpu_page_fill_session->cancel_fill();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        PageHoverTest::cancel_fill(this);
#endif
        PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_queue result=no_change queue_id=" << id; });
        resume_gpu_paint_queue_after_region(); return;
    }
    if (!queue.executing) {
        const auto saved_cursor = m_cursor_type;
        const auto saved_tool = m_tool_type;
        const bool saved_overhang = m_paint_on_overhangs_only;
        const float saved_angle = m_highlight_by_angle_threshold_deg;
        // RegionCells already freezes its complete shape. The common stroke
        // admission uses a supported surface cursor, while the queued intent
        // retains POINTER for Triangle and its exact single-cell semantics.
        m_cursor_type = region ? TriangleSelector::SPHERE : stroke.cursor; m_tool_type = ToolType::BRUSH;
        m_paint_on_overhangs_only = !region && stroke.overhang_angle >= 0.f;
        m_highlight_by_angle_threshold_deg = m_paint_on_overhangs_only ? stroke.overhang_angle : 0.f;
        begin_stroke_profile();
        const bool started = begin_gpu_paint_preview_stroke(stroke.mesh_idx, stroke.right_button ? Button::Right : Button::Left, stroke.target == 0u, true,
            region ? GpuPaintWorkingOperation::RegionCells : GpuPaintWorkingOperation::Brush);
        m_cursor_type = saved_cursor; m_tool_type = saved_tool;
        m_paint_on_overhangs_only = saved_overhang;
        m_highlight_by_angle_threshold_deg = saved_angle;
        if (!started) {
            cancel_gpu_paint_preview_stroke();
            if (m_paint_stroke_active) finish_stroke_profile("queued_begin_deferred", 0u);
            const auto* pending_render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
            const auto residency = pending_render ? pending_render->paged_store_residency : nullptr;
            const bool was_pending = residency &&
                residency->status() == GpuPaintPagedStoreResidencyStatus::Pending;
            if (was_pending && residency->poll() != GpuPaintPagedStoreResidencyStatus::Rejected) {
                // No input has reached the GPU. Retain the complete stroke
                // while the immutable Page predecessor becomes ready.
                defer_preparation();
            } else if (input.multipart) {
                // Never replay a member alone or roll a Page owner back to CPU.
                fail_gpu_paint_queue("height_part_begin_rejected");
            } else {
                stroke.cpu_only = true;
                execute_before_gpu();
            }
            return;
        }
        queue.executing = stroke.id;
        // Bind this unique executor session explicitly. Queue ids and authority
        // stroke ids have independent sequences; later frozen-height display
        // must distinguish this input from another queued stroke without using
        // the current UI tool or assuming that the two ids are equal.
        stroke.preview_owner_stroke_id = m_gpu_paint_stroke_session.stroke_id;
        m_stroke_profile.gpu_supported_scope = true;
        m_stroke_profile.gpu_supported_scope_reason = GpuPaintStrokeSupportReason::Supported;
        // Parameters came from the accepted operation, never the current UI.
        m_gpu_paint_stroke_session.precision_contract = stroke.precision;
        if (stroke.cursor == TriangleSelector::HEIGHT_RANGE)
            gpu_paint_i1_executor(m_gpu_paint_stroke_session, stroke.id, stroke.preview_owner_stroke_id,
                stroke.samples.size(), mi->id().id, stroke.transform, current_transform);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_queue result=executing queue_id=" << stroke.id
                << " stroke_id=" << m_gpu_paint_stroke_session.stroke_id
                << " preparation_retries=" << stroke.preparation_retry_count;
        });
    }
    if (region && stroke.operation == GpuPaintOperationKind::Fill &&
        region->member_source && region->validated_source_facets) {
        stroke.region_members = region;
        const char* continuous = std::getenv("CREALITY_GPU_PAINT_FILL_PROGRESS");
        stroke.region_progress_enabled =
            (!continuous || continuous[0] != '0' || continuous[1] != '\0') &&
            m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path;
    }
    const char* direct_page = std::getenv("CREALITY_GPU_PAINT_FILL_DIRECT_PAGE");
    if (stroke.region_members && m_gpu_paint_stroke_session.persistent_hierarchy_page_native_fast_path &&
        (!direct_page || direct_page[0] != '0' || direct_page[1] != '\0')) {
        auto& session = m_gpu_paint_stroke_session;
        try {
            // Admission may have begun GPU source preparation before choosing
            // this executor. No sample has been dispatched. Retire that unused
            // private owner before normal residency peak accounting; installed
            // Page residency and frozen authority remain intact.
            auto* executor = gpu_paint_stroke_mesh(stroke.mesh_idx);
            if (!executor || !gpu_paint_persistent_hierarchy_working_release(
                    executor->persistent_hierarchy_working))
                throw std::runtime_error("Page fill private executor retirement failed");
            SurfacePaintRevision target = session.authority_page_baseline.revision;
            ++target.commit_revision;
            target.stroke_id = session.stroke_id;
            session.page_region_edit = GpuPaintPageRegionEditJob::start(
                session.authority_page_baseline, stroke.region_members, target);
        } catch (...) {
            fail_gpu_paint_queue("page_region_worker_admission");
            return;
        }
        // One sealed exact operation. No GPU sample, wire, or READY-view proof
        // is invented: finalization explicitly waits for this private producer.
        session.persistent_hierarchy_working_requested = true;
        session.persistent_hierarchy_latest_accepted_sample_serial = 1u;
        session.persistent_hierarchy_update_serial = 1u;
        stroke.region_progress_enabled = true;
        stroke.next_sample = stroke.samples.size();
        if (m_gpu_page_fill_session) m_gpu_page_fill_session->cancel_fill();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        PageHoverTest::cancel_fill(this);
#endif
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_region_edit result=started queue_id=" << stroke.id
                << " stroke_id=" << session.stroke_id << " members=" << region->cell_count()
                << " retained_bytes=" << region->member_source->retained_bytes()
                << " limit_bytes=" << PageFill::cpu_sparse::kFillCommitHostLimitBytes;
        });
        queue.cancel_wakeup();
        m_gpu_paint_queue_tick = false;
        if (!begin_gpu_paint_finalization(stroke.target == 0u, stroke.right_button ? Button::Right : Button::Left))
            fail_gpu_paint_queue("page_region_seal_rejected");
        return;
    }
    const bool streaming_region = bool(stroke.region_members);
    std::shared_ptr<const GpuPaintRegionEdit> execution_region = region;
    if (streaming_region) {
        auto* executor = gpu_paint_stroke_mesh(stroke.mesh_idx);
        if (!executor || !m_gpu_paint_stroke_pipeline) { fail_gpu_paint_queue("region_executor_missing"); return; }
        const bool continuous = gpu_paint_region_drain_active();
        const uint64_t started_us = PaintProfiling::timestamp_us();
        const auto& runtime = executor->persistent_hierarchy_working;
        const auto progress_key = [&]() {
            return gpu_paint_persistent_hierarchy_working_progress_key(runtime);
        };
        const auto wait_before = gpu_paint_persistent_hierarchy_working_wait_kind(runtime);
        auto wait = wait_before;
        unsigned steps = 0u;
        bool made_progress = false;
        GpuPaintHierarchyFinalizationProgress progress;
        do {
            const auto before = progress_key();
            const uint64_t before_dispatch = runtime.completion_receipt_serial;
            progress = m_gpu_paint_stroke_pipeline->poll_region_execution_window(*executor, m_gpu_paint_stroke_session);
            ::Slic3r::GUI::paint_compute::Flush();
            ++steps;
            made_progress = progress_key() != before;
            wait = gpu_paint_persistent_hierarchy_working_wait_kind(runtime);
            if (!continuous || progress != GpuPaintHierarchyFinalizationProgress::Pending ||
                runtime.completion_receipt_serial != before_dispatch)
                break;
            // Never spin on an unsignaled fence or an unfinished CPU worker.
        } while (gpu_paint_continue_ready_steps(steps, PaintProfiling::timestamp_us() - started_us,
            gpu_paint_progress_can_continue(wait, made_progress)));
        if (continuous) {
            stroke.region_poll_interval_ms = gpu_paint_next_wait_interval_ms(
                stroke.region_poll_interval_ms, wait_before, wait, made_progress, false, true);
            ++stroke.region_progress_ticks;
            if (stroke.region_progress_ticks <= 4u || stroke.region_progress_ticks % 64u == 0u)
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_region_progress result=poll queue_id=" << stroke.id
                        << " tick=" << stroke.region_progress_ticks << " steps=" << steps
                        << " wait=" << gpu_paint_progress_wait_name(wait)
                        << " interval_ms=" << stroke.region_poll_interval_ms
                        << " elapsed_us=" << PaintProfiling::timestamp_us() - started_us;
                });
        }
        if (progress == GpuPaintHierarchyFinalizationProgress::TerminalFailure) {
            fail_gpu_paint_queue("region_window_failed"); return;
        }
        if (progress == GpuPaintHierarchyFinalizationProgress::Pending) {
            const uint64_t now = PaintProfiling::timestamp_us();
            if (!stroke.region_wait_started_us) stroke.region_wait_started_us = now;
            if (now - stroke.region_wait_started_us > 120'000'000u) {
                fail_gpu_paint_queue("region_window_timeout"); return;
            }
            if (continuous) {
                stroke.preparation_poll_after_us = now + uint64_t(stroke.region_poll_interval_ms) * 1000u;
                schedule_gpu_paint_queue();
            } else defer_preparation();
            return;
        }
        stroke.region_wait_started_us = 0u;
        execution_region = gpu_paint_region_execution_window(stroke.region_members, stroke.next_region_cell);
        if (!execution_region) { fail_gpu_paint_queue("region_window_admission"); return; }
    }
    const size_t end = execution_region ? stroke.samples.size() : std::min(stroke.next_sample + 4u, stroke.samples.size());
    while (stroke.next_sample < end) {
        auto sample = stroke.samples[stroke.next_sample];
        if (execution_region) sample.region = execution_region;
        if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE &&
            !gpu_paint_domain_mode_uses_implicit_source_facets(resources->domain_mode))
            sample.seed_cell_id = gpu_paint_map_seed_cell_id(resources->domain_facet_descs, resources->domain_cell_descs, size_t(sample.facet_hint), sample.hit_barycentric);
        auto cursor = sample.cursor_type == TriangleSelector::HEIGHT_RANGE ?
            TriangleSelector::SinglePointCursor::cursor_factory(float((stroke.transform * sample.p0.cast<double>()).z()), stroke.camera, sample.radius, stroke.transform, stroke.clipping) :
            sample.mode == GpuPaintStrokeBrushMode::Capsule ?
            TriangleSelector::DoublePointCursor::cursor_factory(sample.p0, sample.p1, stroke.projection.cursor_source(sample.p0, stroke.camera), sample.radius, sample.cursor_type, stroke.transform, stroke.clipping) :
            TriangleSelector::SinglePointCursor::cursor_factory(sample.p0, stroke.projection.cursor_source(sample.p0, stroke.camera), sample.radius, sample.cursor_type, stroke.transform, stroke.clipping);
        const auto result = append_gpu_paint_preview_sample(stroke.mesh_idx, sample, *cursor, nullptr, nullptr, !execution_region && stroke.next_sample + 1u < end);
        if (result.sample_accepted && sample.cursor_type == TriangleSelector::HEIGHT_RANGE)
            gpu_paint_i1_accepted(m_gpu_paint_stroke_session, sample, result.sample_reused, nullptr,
                stroke.id, stroke.next_sample + 1u);
        if (!result.sample_accepted) { fail_gpu_paint_queue("sample_rejected"); return; }
        if (streaming_region) {
            stroke.next_region_cell += execution_region->cell_count();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_region_window result=accepted queue_id=" << stroke.id
                    << " cells=" << execution_region->cell_count() << " consumed=" << stroke.next_region_cell
                    << " total=" << stroke.region_members->cell_count()
                    << " wire_roots=" << m_gpu_paint_stroke_session.persistent_hierarchy_working_wire().roots.size()
                    << " wire_segments=" << m_gpu_paint_stroke_session.persistent_hierarchy_working_wire().segments.size();
            });
            if (stroke.next_region_cell == stroke.region_members->cell_count()) stroke.next_sample = end;
            break; // Yield: a verified READY/rebase is required before the next window.
        }
        if (execution_region) stroke.next_sample = end;
        else ++stroke.next_sample;
    }
    if (region && m_gpu_page_fill_session) m_gpu_page_fill_session->cancel_fill();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (region) PageHoverTest::cancel_fill(this); // Logical cells have reached the executor.
#endif
    if (stroke.next_sample == stroke.samples.size()) {
        if (input.multipart && m_gpu_paint_stroke_session.cpu_replay_samples.empty() &&
            !m_gpu_paint_stroke_session.persistent_hierarchy_working_failed) {
            finish_gpu_height_part({});
            return;
        }
        const bool skipped_circle = m_gpu_paint_stroke_session.skipped_circle_position.has_value();
        if (!region && (stroke.overhang_angle >= 0.f || skipped_circle) &&
            m_gpu_paint_stroke_session.cpu_replay_samples.empty() &&
            !m_gpu_paint_stroke_session.persistent_hierarchy_working_failed) {
            const uint64_t id = stroke.id;
            if (skipped_circle)
                finish_gpu_paint_visibility_feedback(false);
            cancel_gpu_paint_preview_stroke();
            if (m_paint_stroke_active)
                finish_stroke_profile(skipped_circle ? "visibility_no_change" : "overhang_no_change", 0u);
            queue.complete(id);
            resume_gpu_paint_queue_after_region();
            return;
        }
        queue.cancel_wakeup();
        m_gpu_paint_queue_tick = false;
        if (!begin_gpu_paint_finalization(stroke.target == 0u, stroke.right_button ? Button::Right : Button::Left)) fail_gpu_paint_queue("seal_rejected");
    } else schedule_gpu_paint_queue();
    if (!gpu_paint_region_drain_active()) {
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
    }
}
void GLGizmoPainterBase::start_gpu_paint_clear_all_cold_history(GpuPaintQueuedStroke& stroke)
{
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
    const auto owner = render && render->paged_store_residency ?
        render->paged_store_residency->canonical_store_owner() : nullptr;
    if (!owner || m_gpu_paint_queue.pending.empty() ||
        m_gpu_paint_queue.pending.front().get() != &stroke)
        return;
    const std::weak_ptr<GpuPaintQueuedStroke> weak = m_gpu_paint_queue.pending.front();
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    const uint64_t generation = m_gpu_paint_callback_generation;
    const uint64_t ticket = ++stroke.clear_all_cold_notification_ticket;
    stroke.clear_all_cold_notified = false;
    auto* app = &wxGetApp();
    stroke.clear_all_cold_history = owner->prepare_cold_history(stroke.clear_all_cold_report,
        [app, this, weak, lifetime, generation, ticket]() {
            if (lifetime.expired() || weak.expired()) return;
            app->CallAfter([this, weak, lifetime, generation, ticket]() {
                if (lifetime.expired() || generation != m_gpu_paint_callback_generation)
                    return;
                const auto active = weak.lock();
                if (!active || active->clear_all_cold_notification_ticket != ticket ||
                    !active->clear_all_cold_history || m_gpu_paint_queue.failed ||
                    m_gpu_paint_queue.pending.empty() || m_gpu_paint_queue.pending.front() != active)
                    return;
                active->clear_all_cold_notified = true;
                active->clear_all_poll_after_us = 0u;
                m_gpu_paint_queue.cancel_wakeup();
                m_gpu_paint_queue_tick = false;
                schedule_gpu_paint_queue();
            });
        });
    if (stroke.clear_all_cold_history) {
        m_gpu_paint_queue.cancel_wakeup();
        m_gpu_paint_queue_tick = false;
    }
}

void GLGizmoPainterBase::advance_gpu_paint_clear_all(GpuPaintQueuedStroke& stroke)
{
    using Status = GpuPaintPageResidencyTransitionStatus;
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(stroke.mesh_idx) : nullptr;
    auto* resources = gpu_paint_stroke_mesh(stroke.mesh_idx);
    auto* mirror = m_cpu_facet_state_mirror ? m_cpu_facet_state_mirror->mesh(stroke.mesh_idx) : nullptr;
    const auto residency = render ? render->paged_store_residency : nullptr;
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    GpuPaintCanonicalStoreRetentionPreflight retention;
    const auto log_retention = [&](const char* result, const char* reason) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_clear_all_history result=" << result
                << " reason=" << reason << " queue_id=" << stroke.id
                << " preflight_valid=" << retention.valid
                << " predecessor_available=" << retention.predecessor_available
                << " predecessor_fits_budget=" << retention.predecessor_fits_budget
                << " predecessor_incremental_page_estimate_bytes=" << retention.predecessor_incremental_page_estimate_bytes
                << " candidate_page_estimate_bytes=" << retention.candidate_page_estimate_bytes
                << " required_page_estimate_bytes=" << retention.required_page_estimate_bytes
                << " retained_budget_bytes=" << retention.retained_budget_bytes
                << " cold_reason=" << stroke.clear_all_cold_report.reason
                << " cold_page_estimate_bytes=" << stroke.clear_all_cold_report.cold_page_bytes
                << " disk_payload_bytes=" << stroke.clear_all_cold_report.disk_payload_bytes;
        });
    };
    const auto reject = [&](const char* reason) {
        log_retention("rejected", reason);
        if (render) render->page_authority_residency_pending.reset();
        stroke.clear_all_receipt.reset();
        stroke.clear_all_checkpoint.reset();
        stroke.clear_all_cold_history.reset();
        stroke.clear_all_cold_waiting = false;
        stroke.clear_all_poll_after_us = 0u;
        fail_gpu_paint_queue(reason);
    };
    if (!render || !resources || !mirror || !owner || !m_gpu_paint_stroke_pipeline ||
        owner->page_authority_circuit_broken()) {
        reject("clear_all_page_owner_missing"); return;
    }
    const auto predecessor = owner->current_page_baseline();
    if (!predecessor.valid() || mirror->commit_revision != predecessor.revision.commit_revision) {
        reject("clear_all_predecessor_mismatch"); return;
    }
    if (!stroke.clear_all_receipt) {
        stroke.clear_all_started_us = PaintProfiling::timestamp_us();
        if (predecessor.revision.commit_revision == UINT64_MAX || m_paint_stroke_id == UINT64_MAX) {
            reject("clear_all_revision_overflow"); return;
        }
        auto revision = predecessor.revision;
        ++revision.commit_revision;
        revision.stroke_id = ++m_paint_stroke_id;
        try {
            auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
            const auto status = GpuPaintCanonicalPageReceipt::prepare_clear_all(
                revision, predecessor.semantic_identity, *receipt);
            if (status == GpuPaintTerminalPageCandidateStatus::NoChange) {
                const auto id = stroke.id;
                m_gpu_paint_queue.executing = id;
                m_gpu_paint_queue.complete(id);
                resume_gpu_paint_queue_after_region();
                return;
            }
            if (status != GpuPaintTerminalPageCandidateStatus::Prepared) {
                reject("clear_all_receipt_rejected"); return;
            }
            stroke.clear_all_receipt = std::move(receipt);
        } catch (...) { reject("clear_all_allocation"); return; }
    }
    const auto receipt = stroke.clear_all_receipt;
    const auto revision = receipt->revision();
    if (predecessor.semantic_identity != receipt->predecessor_page_semantic_identity() ||
        predecessor.revision.commit_revision != receipt->base_commit_revision()) {
        reject("clear_all_predecessor_changed"); return;
    }
    const auto candidate = GpuPaintCanonicalPageBaseline::from_receipt(receipt, revision);
    const auto status = m_gpu_paint_stroke_pipeline->stage_or_poll_page_authority_residency(
        *render, *resources, candidate, revision, render->page_authority_residency_pending, true);
    if (status == Status::Pending) { schedule_gpu_paint_queue(); return; }
    if (status != Status::Prepared) { reject("clear_all_residency_rejected"); return; }
    using ColdStatus = GpuPaintCanonicalStoreColdHistoryStatus;
    if (stroke.clear_all_cold_history) {
        const auto cold_status = owner->poll_cold_history(
            stroke.clear_all_cold_history, stroke.clear_all_cold_report);
        if (cold_status == ColdStatus::Pending) {
            stroke.clear_all_cold_waiting = true;
            stroke.clear_all_poll_after_us = PaintProfiling::timestamp_us() + clear_all_cold_slot_retry_us;
            schedule_gpu_paint_queue();
            return;
        }
        if (cold_status != ColdStatus::Ready) {
            reject(cold_status == ColdStatus::Stale ?
                "clear_all_cold_history_stale" : "clear_all_cold_history_rejected");
            return;
        }
    }
    retention = owner->preflight_page_publication(
        receipt, revision, candidate.semantic_identity, stroke.clear_all_cold_history);
    if (!retention.valid || !retention.predecessor_available) {
        reject("clear_all_history_retention"); return;
    }
    if (!retention.predecessor_fits_budget) {
        if (stroke.clear_all_cold_history) {
            reject("clear_all_cold_history_budget"); return;
        }
        // Mandatory Clear All uses the same verified cold graph as idle
        // pressure maintenance, preserving its exact Undo predecessor.
        start_gpu_paint_clear_all_cold_history(stroke);
        if (!stroke.clear_all_cold_history && !stroke.clear_all_cold_report.retryable) {
            reject("clear_all_cold_history_rejected"); return;
        }
        if (stroke.clear_all_cold_history)
            log_retention("preparing", "raw_predecessor_exceeds_budget");
        else
            log_retention("deferred", stroke.clear_all_cold_report.reason);
        stroke.clear_all_cold_waiting = true;
        stroke.clear_all_poll_after_us = PaintProfiling::timestamp_us() + clear_all_cold_slot_retry_us;
        schedule_gpu_paint_queue();
        return;
    }
    log_retention("admitted", stroke.clear_all_cold_history ? "cold_predecessor" : "resident_predecessor");
    std::vector<uint64_t> volume_ids, mesh_signatures;
    if (!prepare_gpu_paint_history_identity(volume_ids, mesh_signatures)) {
        reject("clear_all_history_identity"); return;
    }
    // Reserve both cursor records before publishing. Renaming map node keys
    // after TakeSnapshot requires no allocation and preserves directed Undo.
    auto* plater = wxGetApp().plater();
    const size_t snapshot_time_before = plater->get_active_snapshot_time();
    std::map<size_t, uint64_t> history, cursor_nodes;
    GpuPaintApplicationHistoryProofs previous_proofs;
    const uint64_t previous_project_identity = m_gpu_paint_history_project_identity;
    const uint64_t previous_object_id = m_gpu_paint_history_object_id;
    bool history_identity_published = false;
    uint64_t preceding_volume = kSurfacePaintAuthorityInvalidVolumeId;
    try {
        history = m_gpu_paint_history_paint_snapshot_volumes;
        previous_proofs = m_gpu_paint_history_transition_predecessors;
        const auto previous = history.find(snapshot_time_before);
        if (previous != history.end()) preceding_volume = previous->second;
        history.erase(history.lower_bound(snapshot_time_before), history.end());
        if (preceding_volume != kSurfacePaintAuthorityInvalidVolumeId)
            cursor_nodes.emplace(0u, preceding_volume);
        cursor_nodes.emplace(1u, stroke.volume_id);
    } catch (...) { reject("clear_all_history_allocation"); return; }
    GpuPaintCanonicalStorePublicationToken transaction;
    GpuPaintCanonicalStoreShadowReport report;
    (void)owner->publish_terminal_page_transaction(receipt, revision, candidate.semantic_identity,
        kSurfacePaintDefaultHistoryHorizon, retention, transaction, report,
        stroke.clear_all_cold_history);
    const auto published = owner->current();
    const auto rollback = [&]() {
        GpuPaintCanonicalStoreShadowReport ignored;
        if (transaction.armed()) (void)owner->abort_page_publication(transaction, ignored);
        render->paged_store_residency = residency;
        if (history_identity_published) {
            m_gpu_paint_history_volume_ids.swap(volume_ids);
            m_gpu_paint_history_mesh_signatures.swap(mesh_signatures);
            m_gpu_paint_history_transition_predecessors.swap(previous_proofs);
            m_gpu_paint_history_project_identity = previous_project_identity;
            m_gpu_paint_history_object_id = previous_object_id;
        }
    };
    if (!transaction.armed() || !report.page_authority_active || report.authority_circuit_broken ||
        !published || !published->matches(revision, candidate.semantic_identity) ||
        m_gpu_paint_stroke_pipeline->stage_or_poll_page_authority_residency(
            *render, *resources, candidate, revision, render->page_authority_residency_pending, false) != Status::Ready) {
        rollback(); reject("clear_all_atomic_publication"); return;
    }
    // Capture the application cursor while the publication can still roll
    // back. Model annotation stays untouched; Page history owns both values.
    // GC inside TakeSnapshot needs the prepared scalar identity even on the
    // first ClearAll. Its new directed proof rolls back with the Page value.
    publish_gpu_paint_history_identity(std::move(volume_ids), std::move(mesh_signatures));
    history_identity_published = true;
    std::unique_ptr<Plater::TakeSnapshot> snapshot;
    try {
        // TakeSnapshot truncates redo before assigning the new branch timestamp.
        // Secure the exact retained value while publication can still be rolled back.
        auto checkpoint = std::make_shared<GpuPaintHistoryCheckpoint>();
        checkpoint->target = gpu_paint_annotation_target();
        checkpoint->project = m_gpu_paint_history_project_identity;
        checkpoint->object = m_gpu_paint_history_object_id;
        if (checkpoint->project != plater->model().id().id || checkpoint->object != stroke.object_id ||
            !checkpoint->add_part(stroke.volume_id, resources->authority_mesh_identity,
                                  owner->publication_predecessor(transaction))) {
            rollback(); reject("clear_all_history_checkpoint"); return;
        }
        stroke.clear_all_checkpoint = std::move(checkpoint);
        snapshot = std::make_unique<Plater::TakeSnapshot>(
            plater, _u8L("Reset selection"), UndoRedo::SnapshotType::GizmoAction);
        stroke.clear_all_checkpoint.reset();
    } catch (...) { rollback(); reject("clear_all_snapshot_allocation"); return; }
    const size_t snapshot_time_after = plater->get_active_snapshot_time();
    if (snapshot_time_after <= snapshot_time_before) {
        rollback(); reject("clear_all_snapshot_rejected"); return;
    }
    if (!owner->commit_page_publication(transaction)) {
        rollback(); reject("clear_all_publication_commit"); return;
    }
    if (stroke.clear_all_cold_history && m_gpu_paint_renderer)
        m_gpu_paint_renderer->rebind_cold_history_compact_display(*render);
    stroke.clear_all_cold_history.reset();
    if (preceding_volume != kSurfacePaintAuthorityInvalidVolumeId) {
        auto node = cursor_nodes.extract(0u);
        node.key() = snapshot_time_after - 1u;
        history.insert(std::move(node));
    }
    auto node = cursor_nodes.extract(1u);
    node.key() = snapshot_time_after;
    history.insert(std::move(node));
    while (history.size() > kSurfacePaintDefaultHistoryHorizon + 1u)
        history.erase(history.begin());
    m_gpu_paint_history_paint_snapshot_volumes.swap(history);
    m_gpu_paint_history_reconcile_progress = {};
    m_gpu_paint_history_snapshot_time = snapshot_time_after;
    m_gpu_paint_history_snapshot_time_valid = true;

    // Retire derivatives of the discarded value, never its immutable undo
    // owner or inherited Model baseline. Undo may still need that baseline.
    resources->hierarchy_compatibility_materialization.request_cancel();
    resources->hierarchy_compatibility_materialization.reset();
    resources->hierarchy_compatibility_pending.reset();
    resources->hierarchy_compatibility_exact_autostart_pending = false;
    resources->hierarchy_compatibility_auto_publish_suppressed = false;
    if (m_gpu_paint_renderer) m_gpu_paint_renderer->release_page_height_snapshot(*render);
    mirror->commit_revision = revision.commit_revision;
    mirror->domain_cell_states_authoritative = false;
    render->uploaded_domain_cell_states_exact = false;
    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(render->persistent_hierarchy);
    gpu_paint_invalidate_committed_active_roots(*render);
    render->hover_frame_cache_valid = false;
    render->hover_frame_cache_adoption_receipt = {};
    if (resources->persistent_hierarchy_commit_handoff_pending)
        m_gpu_paint_stroke_pipeline->complete_persistent_hierarchy_commit_handoff(*resources);
    resources->preview_copy_required = true;
    resources->preview_matches_committed = false;
    resources->preview_commit_revision = 0u;
    m_gpu_paint_page_legacy_materialization_required = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_clear_all result=page_committed"
            << " queue_id=" << stroke.id << " stroke_id=" << revision.stroke_id
            << " commit_revision=" << revision.commit_revision
            << " elapsed_us=" << PaintProfiling::timestamp_us() - stroke.clear_all_started_us
            << " discarded_logical_nodes=" << predecessor.semantic_identity.logical_node_count
            << " target_logical_nodes=" << candidate.semantic_identity.logical_node_count
            << " legacy_conversion=skipped old_pages_retained_for_undo=1";
    });
    const auto id = stroke.id;
    const int preparation_mesh_index = stroke.mesh_idx;
    m_gpu_paint_queue.executing = id;
    m_gpu_paint_queue.complete(id);
    schedule_gpu_paint_page_preparation(preparation_mesh_index);
    resume_gpu_paint_queue_after_region();
}

void GLGizmoPainterBase::resume_gpu_paint_queue_after_region()
{
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame();
    if (!m_gpu_paint_queue.pending.empty() || gpu_paint_finalization_active()) return;
    wxGetApp().plater()->get_notification_manager()->clear_paint_operation_feedback();
    if (!m_gpu_paint_queue_deactivation) return;
    auto continuation = std::move(m_gpu_paint_queue_deactivation);
    const auto generation = m_gpu_paint_callback_generation;
    const auto object = m_old_mo_id;
    const auto snapshot = wxGetApp().plater()->get_active_snapshot_time();
    const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
    wxGetApp().CallAfter([this, lifetime, generation, object, snapshot, continuation = std::move(continuation)]() {
        if (lifetime.expired() || generation != m_gpu_paint_callback_generation || m_state != On ||
            m_old_mo_id != object || wxGetApp().plater()->get_active_snapshot_time() != snapshot ||
            !m_gpu_paint_queue.pending.empty() || gpu_paint_finalization_active()) return;
        if (!defer_deactivation(continuation)) complete_gpu_paint_deferred_action(continuation);
    });
}
bool GLGizmoPainterBase::undo_queued_paint(bool redo)
{
    if (m_gpu_paint_queue.failed && !m_gpu_paint_queue_recovery_blocked) {
        schedule_gpu_paint_queue_recovery();
        return true; // Automatic cancellation owns this failure, never application Undo.
    }
    if (m_gpu_page_fill_session) {
        if (!m_parent.make_current_for_postinit()) return true;
        m_gpu_page_fill_session->cancel();
        m_gpu_page_fill_session->cancel_fill();
    }
    cancel_gpu_paint_idle_cold_history(redo ? "redo_requested" : "undo_requested");
    cancel_gpu_paint_page_preparation(redo ? "redo_requested" : "undo_requested");
    if (m_gpu_paint_page_close) {
        cancel_gpu_paint_page_close();
        auto cancelled_deactivation = std::move(m_gpu_paint_queue_deactivation);
        cancelled_deactivation.cancel();
    }
    // A Page-history transition may span several zero-wait GL fence polls.
    // Do not let the application cursor cross a second snapshot while the
    // canonical owner still represents the first directed step.
    if (m_gpu_paint_page_history_navigation_pending) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_history_fast_path"
                << " result=additional_navigation_deferred"
                << " requested_direction=" << (redo ? "redo" : "undo")
                << " owner_transition_pending=1";
        });
        return true;
    }

    auto& queue = m_gpu_paint_queue;
    if (queue.published_undo_pending)
        return true;
    if (!redo && !queue.pending.empty() &&
        queue.pending.back()->operation == GpuPaintOperationKind::ClearAll &&
        queue.pending.back()->clear_all_receipt && !m_parent.make_current_for_postinit())
        return true; // Preserve input until its private GL residency can retire.
    const int interrupted_mesh_idx = queue.pending.empty() ? -1 : queue.pending.back()->mesh_idx;
    bool cancelled_executor = false;
    const bool interrupted_capture = queue.capturing != 0;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (!redo) PageHoverTest::cancel_fill(this);
#endif
    if (redo) {
        if (!queue.redo_waiting())
            return !queue.pending.empty() || gpu_paint_finalization_needs_durable_history(
                m_gpu_paint_finalization_state,
                m_gpu_paint_finalization_page_authority_published,
                m_gpu_paint_finalization_commit_result);
    } else if (!queue.undo_waiting()) {
        // Atomic authority publication cannot be undone by rolling back GPU
        // scratch. Finish it first; the normal history entry owns its undo.
        if (gpu_paint_finalization_undo_waits_for_display(m_gpu_paint_finalization_state,
                m_gpu_paint_finalization_page_authority_published,
                m_gpu_paint_finalization_commit_result)) {
            queue.published_undo_pending = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_queue result=undo_deferred_until_display"
                    << " queue_id=" << queue.executing
                    << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                    << " complete_frame_ack=0 authority_retained=1"
                    << " undo_request_retained=1 max_pending_requests=1";
            });
            return true;
        }
        if (queue.pending.empty() &&
            m_gpu_paint_finalization_state != GpuPaintFinalizationState::ModelUpdateDispatchQueued)
            return false;
        if (m_gpu_paint_finalization_state == GpuPaintFinalizationState::ModelUpdateDispatchQueued) {
            auto* plater = wxGetApp().plater();
            const size_t snapshot_before = plater != nullptr ?
                plater->get_active_snapshot_time() : 0u;
            const bool snapshot_required =
                m_gpu_paint_finalization_commit_result &&
                !m_gpu_paint_finalization_page_no_change;
            const uint64_t finalizing_queue_id = queue.executing;
            m_gpu_paint_finalization_state = GpuPaintFinalizationState::ModelUpdateDispatchQueued;
            complete_gpu_paint_finalization(m_gpu_paint_finalization_stroke_id);
            const size_t snapshot_after = plater != nullptr ?
                plater->get_active_snapshot_time() : snapshot_before;
            const bool finalization_complete =
                !gpu_paint_finalization_active() &&
                (finalizing_queue_id == 0u ||
                 queue.executing != finalizing_queue_id);
            const bool snapshot_ready = !snapshot_required ||
                snapshot_after > snapshot_before;
            if (!finalization_complete || !snapshot_ready) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_queue"
                        << " result=undo_deferred_until_snapshot"
                        << " queue_id=" << finalizing_queue_id
                        << " finalization_complete="
                        << PaintProfiling::bool_flag(finalization_complete)
                        << " snapshot_required="
                        << PaintProfiling::bool_flag(snapshot_required)
                        << " snapshot_ready="
                        << PaintProfiling::bool_flag(snapshot_ready);
                });
                return true;
            }
            // The snapshot now exists (or this was a semantic no-op), so this
            // same user request may continue into the ordinary application Undo.
            return false;
        }
        cancel_gpu_paint_preview_stroke(); reset_gpu_paint_finalization();
        if (m_paint_stroke_active) finish_stroke_profile("queued_undo", 0u);
        queue.executing = 0; cancelled_executor = true;
        if (!queue.pending.empty()) {
            queue.pending.front()->next_sample = 0;
            queue.pending.front()->reset_region_execution();
            queue.pending.front()->already_submitted = false;
            queue.pending.front()->authority_committed = false;
        }
        queue.undo_waiting();
    }
    if (!redo && !queue.undone.empty()) {
        auto& cancelled = *queue.undone.back();
        if (cancelled.multipart) cancelled.multipart->reset_execution();
        if (cancelled.operation == GpuPaintOperationKind::ClearAll && cancelled.clear_all_receipt) {
            auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(cancelled.mesh_idx) : nullptr;
            if (render && render->page_authority_residency_pending &&
                render->page_authority_residency_pending->staged_page_baseline().receipt == cancelled.clear_all_receipt)
                render->page_authority_residency_pending.reset();
            // Redo prepares from its then-current predecessor. Keeping an
            // abandoned private residency could block the next brush forever.
            cancelled.clear_all_receipt.reset();
            cancelled.clear_all_cold_history.reset();
            cancelled.clear_all_cold_report = {};
            cancelled.clear_all_started_us = 0u;
            cancelled.clear_all_poll_after_us = cancelled.clear_all_cold_poll_count = 0u;
            cancelled.clear_all_cold_waiting = false;
        }
    }
    queue.cancel_wakeup();
    m_gpu_paint_queue_tick = false;
    if (cancelled_executor || queue.pending.empty()) {
        queue.failed = false;
        auto* notifications = wxGetApp().plater()->get_notification_manager();
        notifications->close_notification_of_type(NotificationType::GpuPaintOperationStatus);
        if (queue.pending.empty()) notifications->close_notification_of_type(NotificationType::GpuPaintInputBusy);
    }
    if (interrupted_capture) {
        m_gpu_paint_queue_rejected_gesture = true;
        m_gpu_paint_brush_input_constraint.reset();
    }
    if (queue.pending.empty() && !gpu_paint_finalization_active() && m_gpu_paint_queue_deactivation) {
        auto continuation = std::move(m_gpu_paint_queue_deactivation);
        const auto generation = m_gpu_paint_callback_generation;
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        wxGetApp().CallAfter([this, lifetime, generation, continuation = std::move(continuation)]() {
            if (lifetime.expired() || generation != m_gpu_paint_callback_generation ||
                m_state != On || !m_gpu_paint_queue.pending.empty() || gpu_paint_finalization_active()) return;
            if (!defer_deactivation(continuation)) complete_gpu_paint_deferred_action(continuation);
        });
    }
    // Cancelling the last queued (not committed) input leaves the current Page
    // value unchanged. Re-arm that value even though no history switch occurs.
    if (!redo && queue.pending.empty())
        schedule_gpu_paint_page_preparation(interrupted_mesh_idx);
    PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_queue result=" << (redo ? "redo" : "undo") << " pending=" << queue.pending.size(); });
    schedule_gpu_paint_queue(); m_parent.set_as_dirty(); m_parent.request_extra_frame(); return true;
}
void GLGizmoPainterBase::update_gpu_paint_queue_preview(int mesh_idx) const
{
    const_cast<GLGizmoPainterBase*>(this)->schedule_gpu_paint_queue_recovery();
    auto* resources = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
    if (!resources) return;
    if (resources->pending_input_upload_failed && !m_gpu_paint_queue.pending.empty())
        const_cast<GLGizmoPainterBase*>(this)->fail_gpu_paint_queue("preview_upload_failed");
    // Triangle selection is a read-only prefix while capture is open. It must
    // be polled even when the input revision is unchanged (a worker may finish
    // while the mouse rests). Other region tools remain ordering barriers.
    const auto& pending = m_gpu_paint_queue.pending;
    const auto triangle = pending.size() == 1u && pending.front()->needs_input_preview() &&
        pending.front()->operation == GpuPaintOperationKind::Triangle ? pending.front() : nullptr;
    if (triangle && triangle->mesh_idx == mesh_idx && triangle->mesh_revision == resources->mesh_revision) {
        auto* self = const_cast<GLGizmoPainterBase*>(this);
        auto* preview = self->ensure_gpu_page_fill_session();
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const ModelVolume* volume = nullptr;
        if (object && object->id().id == triangle->object_id)
            for (const auto* candidate : object->volumes)
                if (candidate->id().id == triangle->volume_id) volume = candidate;
        const auto* mesh = gpu_paint_stroke_mesh(mesh_idx);
        if (preview && volume && mesh) {
            if (preview->update_triangle_preview(triangle, *resources, volume->mesh_ptr(),
                    mesh->facet_topology, m_gpu_paint_queue.budget)) {
                m_parent.set_as_dirty(); m_parent.request_extra_frame();
            }
            resources->pending_input_queue_revision = m_gpu_paint_queue.revision;
            resources->pending_input_live_stroke_id = 0;
            resources->pending_input_live_sample_serial = 0;
            return;
        }
    } else if ((!triangle || triangle->mesh_idx == mesh_idx) && m_gpu_page_fill_session &&
               m_gpu_page_fill_session->update_triangle_preview(
                   nullptr, *resources, nullptr, nullptr, m_gpu_paint_queue.budget)) {
        // Only the owner can cancel an active preview. Every part visits this
        // path each frame, but all of them share one Triangle worker.
        m_parent.set_as_dirty(); m_parent.request_extra_frame();
    }
    const auto& session = m_gpu_paint_stroke_session;
    const bool live_input = !m_gpu_paint_queue.executing && session.active &&
        session.resolved_path.rollout_stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority &&
        session.working_operation == GpuPaintWorkingOperation::Brush &&
        session.mesh_idx == mesh_idx && session.mesh_revision == resources->mesh_revision &&
        !session.cpu_replay_samples.empty();
    const uint64_t live_stroke_id = live_input ? session.stroke_id : 0u;
    const uint64_t live_sample_serial = live_input ? session.replay_input_hash : 0u;
    if (resources->pending_input_queue_revision == m_gpu_paint_queue.revision &&
        resources->pending_input_live_stroke_id == live_stroke_id &&
        resources->pending_input_live_sample_serial == live_sample_serial) return;
    // An unresolved region is an ordering barrier. Brush footprints cannot
    // stand in for its color changes or be composed across it. READY remains
    // the exact display while the shared transaction drains.
    const bool region_barrier = std::any_of(m_gpu_paint_queue.pending.begin(),
        m_gpu_paint_queue.pending.end(), [mesh_idx](const auto& item) {
            return item->needs_input_preview() && item->mesh_idx == mesh_idx &&
                item->operation != GpuPaintOperationKind::Brush;
        });
    if (region_barrier) {
        resources->pending_input_words.clear();
        resources->pending_reachable_complete = false;
        resources->pending_input_covers_working = false;
        resources->pending_draw_ranges_complete = false;
        resources->pending_draw_first.clear(); resources->pending_draw_count.clear();
        resources->pending_input_queue_revision = m_gpu_paint_queue.revision;
        resources->pending_input_live_stroke_id = live_stroke_id;
        resources->pending_input_live_sample_serial = live_sample_serial;
        ++resources->pending_input_revision;
        return;
    }
    resources->pending_input_covers_working = false;
    resources->pending_reachable_complete = false;
    resources->pending_candidate_reason = "input_unavailable";
    resources->pending_draw_ranges_complete = false;
    resources->pending_draw_first.clear();
    resources->pending_draw_count.clear();
    resources->pending_group_local_corners.clear();
    // Packing only borrows accepted input. A failed optional live composite
    // falls back to the working view without releasing the stroke owner.
    std::vector<std::array<float, 4>> words;
    bool complete_input = true;
    try {
        const auto preview_count = [](const GpuPaintQueuedStroke& stroke) {
            return stroke.multipart ? stroke.multipart->preview.bands.size() : stroke.samples.size();
        };
        size_t sample_count = live_input ? session.cpu_replay_samples.size() : 0u;
        for (const auto& item : m_gpu_paint_queue.pending)
            if (item->needs_input_preview() && GpuPaintMultipartHeight::previews(*item, mesh_idx, resources->mesh_revision))
                sample_count += preview_count(*item);
        // Optional live input must not grow the preview texture without a
        // bound. Keep the queue's existing memory policy; oversized original
        // strokes use the exact working renderer until they drain.
        const size_t preview_sample_limit = m_gpu_paint_queue.budget /
            (kGpuPaintPendingSampleTexels * sizeof(std::array<float, 4>));
        complete_input = sample_count <= preview_sample_limit;
        if (!complete_input) {
            // Preserve the existing waiting-input overlay while the original
            // oversized stroke continues through the exact working renderer.
            sample_count = 0u;
            for (const auto& item : m_gpu_paint_queue.pending)
                if (item->needs_input_preview() && !item->already_submitted && GpuPaintMultipartHeight::previews(*item, mesh_idx, resources->mesh_revision))
                    sample_count += preview_count(*item);
        }
        const bool preview_input_fits = sample_count <= preview_sample_limit;
        words.reserve(preview_input_fits ? sample_count * kGpuPaintPendingSampleTexels : 0u);
        const auto append_preview = [&](const GpuPaintQueuedStroke& stroke,
                                       const std::vector<GpuPaintStrokeBrushSample>& samples) {
            const auto* tree = paint_chunk_tree(mesh_idx);
            const auto* input_mesh = gpu_paint_stroke_mesh(mesh_idx);
            const bool group_bounds = tree && tree->mesh_bbox().defined && stroke.cursor != TriangleSelector::HEIGHT_RANGE;
            const size_t group_size = group_bounds ? 8u : std::max(size_t(1), samples.size());
            for (size_t group_begin = 0; group_begin < samples.size(); group_begin += group_size) {
              const size_t group_end = std::min(group_begin + group_size, samples.size());
              Matrix3d frame = Matrix3d::Identity();
              if (group_bounds && stroke.cursor == TriangleSelector::CIRCLE) {
                  const Vec3d direction = (stroke.transform.linear() * samples[group_begin].dir.cast<double>()).normalized();
                  frame = Eigen::Quaterniond::FromTwoVectors(direction, Vec3d::UnitZ()).toRotationMatrix();
              }
              const Matrix3d local_to_frame = frame * stroke.transform.linear();
              BoundingBoxf3 mesh_bounds, bounds;
              double padding = 0.;
              if (group_bounds) {
                  const auto& box = tree->mesh_bbox();
                  for (int corner = 0; corner < 8; ++corner) {
                      const Vec3d point((corner & 1) ? box.max.x() : box.min.x(),
                          (corner & 2) ? box.max.y() : box.min.y(), (corner & 4) ? box.max.z() : box.min.z());
                      mesh_bounds.merge(Vec3d(local_to_frame * point));
                  }
                  // Outward margin covers float matrix/position packing and
                  // shader arithmetic, also for large translated mesh coordinates.
                  padding = 1e-4 + 1e-5 * (local_to_frame.cwiseAbs() * box.min.cwiseAbs().cwiseMax(box.max.cwiseAbs())).maxCoeff();
                  mesh_bounds.min.array() -= padding;
                  mesh_bounds.max.array() += padding;
              }
              for (size_t sample_idx = group_begin; sample_idx < group_end; ++sample_idx) {
                const auto& sample = samples[sample_idx];
                const Vec3f p0 = (stroke.transform.linear() * sample.p0.cast<double>()).cast<float>();
                const Vec3f p1 = sample.mode == GpuPaintStrokeBrushMode::Capsule ?
                    (stroke.transform.linear() * sample.p1.cast<double>()).cast<float>() : p0;
                const Vec3f dir = (stroke.transform.linear() * sample.dir.cast<double>()).normalized().cast<float>();
                words.push_back({p0.x(), p0.y(), p0.z(), sample.radius});
                words.push_back({p1.x(), p1.y(), p1.z(), float(sample.state_value)});
                words.push_back({dir.x(), dir.y(), dir.z(), sample.cursor_type == TriangleSelector::HEIGHT_RANGE ? 2.f : sample.cursor_type == TriangleSelector::CIRCLE ? 1.f : 0.f});
                words.push_back({sample.clipping.normal.x(), sample.clipping.normal.y(), sample.clipping.normal.z(), sample.clipping.offset});
                // dot(inverse-transpose(M) * normal, direction) equals
                // dot(normal, inverse(M) * direction). Freeze this plane once
                // per accepted sample, rather than invert M for every fragment.
                const Vec3f normal_test = (stroke.transform.linear().inverse() * dir.cast<double>()).cast<float>();
                for (int row = 0; row != 3; ++row)
                    words.push_back({float(stroke.transform.linear()(row,0)), float(stroke.transform.linear()(row,1)), float(stroke.transform.linear()(row,2)), normal_test[row]});
                float overhang_limit = -1.f;
                float preview_angle = sample.overhang_angle;
                const bool check_circle = sample.cursor_type == TriangleSelector::CIRCLE && !stroke.already_submitted;
                if ((preview_angle >= 0.f || check_circle) && input_mesh && input_mesh->cpu_mesh &&
                    sample.facet_hint >= 0 && size_t(sample.facet_hint) < input_mesh->cpu_mesh->its.indices.size()) {
                    // A queued sample has not passed execution's seed gate yet.
                    // An ineligible seed must not preview paint on an eligible neighbour.
                    const auto& its = input_mesh->cpu_mesh->its;
                    const Vec3f seed_normal = gpu_paint_seed_normal(its_triangle_vertices(its, size_t(sample.facet_hint)),
                        stroke.transform.linear(), stroke.transform.linear().determinant() < 0.);
                    if (check_circle && gpu_paint_seed_visibility(seed_normal, dir) != GpuPaintSeedVisibility::Front) {
                        // The existing zero-degree filter suppresses the sample
                        // without changing the pending buffer's group offsets.
                        preview_angle = 0.f;
                    } else if (preview_angle >= 0.f) {
                        const float limit = gpu_paint_brush_overhang_limit(preview_angle);
                        if (gpu_paint_brush_overhang_admits(seed_normal, limit))
                            overhang_limit = limit;
                    }
                }
                words.push_back({preview_angle, 0.f, 0.f, overhang_limit});
                if (group_bounds) {
                    const Vec3d a = frame * p0.cast<double>(), b = frame * p1.cast<double>();
                    bounds.merge(gpu_pending_capsule_bounds(a, b, frame * dir.cast<double>(),
                        sample.radius + padding, stroke.cursor == TriangleSelector::CIRCLE, mesh_bounds));
                }
              }
              if (group_bounds && bounds.defined && bounds.min.allFinite() && bounds.max.allFinite()) {
                  // Reverse traversal sees this header before its sample group.
                  // A miss skips only this group; newer/older strokes keep order.
                  words.push_back({float(bounds.min.x()-padding), float(bounds.min.y()-padding), float(bounds.min.z()-padding), float(group_end-group_begin)});
                  words.push_back({float(bounds.max.x()+padding), float(bounds.max.y()+padding), float(bounds.max.z()+padding), 0.f});
                  words.push_back({0.f, 0.f, 0.f, 3.f});
                  words.push_back({0.f, 0.f, 0.f, 0.f});
                  for (int row = 0; row != 3; ++row)
                      words.push_back({float(local_to_frame(row,0)), float(local_to_frame(row,1)), float(local_to_frame(row,2)), 0.f});
                  words.push_back({-1.f, 0.f, 0.f, -1.f});
              }
            }
        };
        // The original live stroke has not been adopted by the queue yet.
        // Borrow its accepted input; never copy the replay vector per frame.
        if (live_input && complete_input) {
            GpuPaintQueuedStroke live;
            live.cursor = session.cpu_replay_samples.front().cursor_type;
            const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
            const int instance = m_parent.get_selection().get_instance_idx();
            bool found = false;
            if (object && instance >= 0 && size_t(instance) < object->instances.size()) {
                const auto* mi = object->instances[instance];
                int index = 0;
                for (const auto* volume : object->volumes) if (volume->is_model_part()) {
                    if (index++ != mesh_idx) continue;
                    live.transform = mi->get_transformation().get_matrix() * volume->get_matrix();
                    if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
                        live.transform = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
                        live.transform.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) + mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
                    }
                    found = live.transform.linear().isApprox(session.transform_metric.local_to_world_linear, 1e-10);
                    break;
                }
            }
            // A changed object/transform must not turn old input into a full
            // replacement preview. The execution identity guard handles it.
            if (!found) {
                resources->pending_input_words.clear();
                resources->pending_reachable_complete = false;
                ++resources->pending_input_revision;
                return;
            }
            live.clipping = get_clipping_plane_in_volume_coordinates(live.transform);
            append_preview(live, session.cpu_replay_samples);
        }
        for (const auto& item : m_gpu_paint_queue.pending) {
            if (item->needs_input_preview() && preview_input_fits && (complete_input || !item->already_submitted) &&
                GpuPaintMultipartHeight::previews(*item, mesh_idx, resources->mesh_revision)) {
                if (!item->multipart) {
                    append_preview(*item, item->samples);
                    continue;
                }
                const auto& part = item->multipart->parts[mesh_idx];
                GpuPaintQueuedStroke local;
                local.transform = part.transform;
                local.cursor = TriangleSelector::HEIGHT_RANGE;
                for (const auto& band : item->multipart->preview.bands) {
                    // The pending shader expands each side by the same tolerance.
                    const double lower = item->transform.translation().z() + band[0] + kGpuPaintHeightRangeTolerance;
                    const double height = band[1] - band[0] - 2. * kGpuPaintHeightRangeTolerance;
                    if (!part.intersects(lower, height)) continue;
                    auto sample = part.project(item->samples.front(), lower);
                    sample.radius = float(height);
                    local.samples.push_back(sample);
                }
                if (!local.samples.empty()) append_preview(local, local.samples);
            }
        }
    } catch (const std::bad_alloc&) {
        resources->pending_input_words.clear();
        resources->pending_reachable_complete = false;
        ++resources->pending_input_revision;
        // Live composition is optional; allocation failure must not pause an
        // otherwise valid original stroke. The exact working view remains.
        if (!m_gpu_paint_queue.pending.empty())
            const_cast<GLGizmoPainterBase*>(this)->fail_gpu_paint_queue("preview_allocation_failed");
        return;
    }
    // Group records are not paint samples. Source-facet admissions are taken
    // from the exact roots built before accepting this Authority sample.
     const GpuPaintQueuedStroke* adopted = !live_input &&
         m_gpu_paint_queue.pending.size() == 1u &&
         m_gpu_paint_queue.pending.front()->needs_input_preview() &&
         m_gpu_paint_queue.pending.front()->original_authority_stroke &&
         m_gpu_paint_queue.pending.front()->mesh_idx == mesh_idx &&
         m_gpu_paint_queue.pending.front()->mesh_revision == resources->mesh_revision ?
             m_gpu_paint_queue.pending.front().get() : nullptr;
     const bool gated_live = live_input && m_gpu_paint_queue.pending.empty();
     const auto* admissions = gated_live ?
         &session.brush_preview_reachable_facets : adopted ?
             &adopted->brush_preview_reachable_facets : nullptr;
     const size_t gated_sample_count = gated_live ?
         session.cpu_replay_samples.size() : adopted ? adopted->samples.size() : 0u;
     const uint64_t gated_owner = gated_live ? session.stroke_id : adopted ?
         adopted->preview_owner_stroke_id : 0u;
     if (admissions != nullptr) {
         bool gate_ok = admissions->size() == gated_sample_count &&
              gated_sample_count != 0u && gated_owner != 0u && words.size() / kGpuPaintPendingRecordTexels <= INT_MAX;
         if (gate_ok && resources->pending_reachable_owner_id != gated_owner) {
             resources->pending_reachable_entries.clear();
              resources->pending_reachable_record_indices.clear();
             resources->pending_reachable_sample_count = 0u;
             resources->pending_reachable_uploaded_count = 0u;
             resources->pending_reachable_owner_id = gated_owner;
         }
          gate_ok = gate_ok &&
              resources->pending_reachable_sample_count <= gated_sample_count &&
              resources->pending_reachable_record_indices.size() ==
                  resources->pending_reachable_sample_count;
          try {
              for (int attempt = 0; gate_ok && attempt != 2; ++attempt) {
                  size_t sample_idx = 0u;
                  bool prefix_changed = false;
                  for (size_t record = 0u; gate_ok && record < words.size() / kGpuPaintPendingRecordTexels; ++record) {
                      const float mode = words[record * kGpuPaintPendingRecordTexels + 2u][3];
                      if (mode == 3.f) continue;
                      if (mode > 1.5f || sample_idx >= gated_sample_count) {
                          gate_ok = false; break;
                      }
                      if (sample_idx < resources->pending_reachable_sample_count &&
                          resources->pending_reachable_record_indices[sample_idx] != record) {
                          prefix_changed = true; break;
                      }
                      if (sample_idx >= resources->pending_reachable_sample_count) {
                          const auto& facets = (*admissions)[sample_idx];
                          if (facets.empty() || facets.size() >
                                  kGpuPaintPendingReachableBudgetBytes / sizeof(std::array<uint32_t, 2>) -
                                      resources->pending_reachable_entries.size()) {
                              gate_ok = false; break;
                          }
                          for (const uint32_t facet : facets) {
                              if (facet >= resources->source_facet_count) {
                                  gate_ok = false; break;
                              }
                              resources->pending_reachable_entries.push_back(
                                  {facet, static_cast<uint32_t>(record)});
                          }
                          if (gate_ok) {
                              resources->pending_reachable_record_indices.push_back(
                                  static_cast<uint32_t>(record));
                              ++resources->pending_reachable_sample_count;
                          }
                      }
                      ++sample_idx;
                  }
                  if (prefix_changed) {
                      resources->pending_reachable_entries.clear();
                      resources->pending_reachable_record_indices.clear();
                      resources->pending_reachable_sample_count = 0u;
                      resources->pending_reachable_uploaded_count = 0u;
                      gate_ok = attempt == 0;
                  } else {
                      gate_ok = gate_ok && sample_idx == gated_sample_count &&
                          resources->pending_reachable_sample_count == gated_sample_count;
                      break;
                  }
              }
          } catch (const std::bad_alloc&) { gate_ok = false; }
         if (!gate_ok) {
             resources->pending_reachable_entries.clear();
             resources->pending_reachable_record_indices.clear();
             resources->pending_reachable_sample_count = 0u;
             resources->pending_reachable_uploaded_count = 0u;
             words.clear(); // Fail closed instead of painting unreachable facets.
             complete_input = false;
         } else resources->pending_reachable_complete = true;
      } else if (live_input || std::any_of(m_gpu_paint_queue.pending.begin(),
          m_gpu_paint_queue.pending.end(), [mesh_idx, resources](const auto& item) {
              return item->needs_input_preview() && item->original_authority_stroke && item->mesh_idx == mesh_idx &&
                  item->mesh_revision == resources->mesh_revision;
          })) {
         words.clear();
         complete_input = false;
     }
    // Group geometry is derived from the same packed rejection headers used
    // by the FS. Reuse an unchanged prefix; query only new/changed tail groups.
    const uint64_t candidate_started_us = PaintProfiling::timestamp_us();
    GpuPaintPendingCandidateStats candidate_stats;
    uint64_t selected_facets = 0u, bridged_vertices = 0u;
    size_t group_count = 0u;
    try {
        const auto* tree = paint_chunk_tree(mesh_idx);
        bool complete = tree && !tree->empty() && !tree->nodes().empty() && !words.empty() &&
            tree->facet_to_chunk().size() == resources->source_facet_count &&
            resources->source_chunk_facet_texture != 0 &&
            resources->render_chunks.size() == tree->chunks().size();
        resources->pending_candidate_reason = words.empty() ? "no_input" : "source_unavailable";
        std::vector<GpuPaintPendingGroup> groups;
        std::vector<std::array<Vec3d, 8>> group_corners;
        size_t grouped_samples = 0;
        for (size_t record = 0; complete && record < words.size()/kGpuPaintPendingRecordTexels; ++record) {
            const size_t base = record * kGpuPaintPendingRecordTexels;
            if (words[base+2][3] < 2.5f) { ++grouped_samples; continue; }
            resources->pending_candidate_reason = "invalid_group";
            if (words[base+2][3] != 3.f || grouped_samples == 0u ||
                words[base][3] != float(grouped_samples)) { complete = false; break; }
            grouped_samples = 0;
            GpuPaintPendingGroup group;
            std::copy_n(words.begin() + base, kGpuPaintPendingRecordTexels, group.key.begin());
            for (int row = 0; row != 3; ++row)
                for (int col = 0; col != 3; ++col) group.frame(row,col) = words[base+4+row][col];
            const auto& low = words[base]; const auto& high = words[base+1];
            group.low = Vec3d(low[0],low[1],low[2]);
            group.high = Vec3d(high[0],high[1],high[2]);
            if ((group.low.array() > group.high.array()).any()) { complete = false; break; }
            std::array<Vec3d, 8> corners;
            auto bounds = gpu_pending_group_local_bounds(group.low, group.high, group.frame, tree->mesh_bbox(), &corners);
            if (!bounds.defined || !bounds.min.allFinite() || !bounds.max.allFinite()) {
                complete = false; break;
            }
            groups.push_back(std::move(group));
            if (groups.size() > 4096u) {
                resources->pending_candidate_reason = "group_limit";
                complete = false; break;
            }
            bounds.min = bounds.min.cwiseMax(tree->mesh_bbox().min);
            bounds.max = bounds.max.cwiseMin(tree->mesh_bbox().max);
            if (!(bounds.min.array() > bounds.max.array()).any()) group_corners.push_back(corners);
        }
        group_count = groups.size();
        if (complete && grouped_samples != 0u) {
            resources->pending_candidate_reason = "ungrouped_input";
            complete = false;
        }
        if (complete) {
            std::vector<uint8_t> selected_chunks;
            resources->pending_candidate_cache.update(*tree, resources->mesh_revision,
                resources->full_upload_count, groups, selected_chunks, candidate_stats);
            std::vector<std::pair<int, int>> ranges;
            for (size_t id = 0; id < selected_chunks.size(); ++id) {
                if (!selected_chunks[id]) continue;
                const auto& chunk = resources->render_chunks[id];
                selected_facets += chunk.facet_count;
                if (chunk.facet_count != 0)
                    ranges.emplace_back(int(chunk.first_facet*3u),
                        int((chunk.first_facet+chunk.facet_count)*3u));
            }
            gpu_paint_merge_source_ranges(ranges);
            bridged_vertices = gpu_paint_bound_source_ranges(ranges, 4096u);
            for (const auto range : ranges) {
                resources->pending_draw_first.push_back(range.first);
                resources->pending_draw_count.push_back(range.second-range.first);
            }
            resources->pending_group_local_corners.swap(group_corners);
            resources->pending_draw_ranges_complete = true;
            resources->pending_candidate_reason = (candidate_stats.coarsened_nodes || candidate_stats.reused_coarse_prefix) ?
                "bounds_budget_coarsened" :
                bridged_vertices ? "range_budget_coalesced" : "oriented_chunks";
        } else {
            resources->pending_candidate_cache.clear();
        }
    } catch (const std::bad_alloc&) {
        resources->pending_candidate_cache.clear();
        resources->pending_draw_first.clear();
        resources->pending_draw_count.clear();
        resources->pending_draw_ranges_complete = false;
        resources->pending_candidate_reason = "allocation_failed";
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_pending_candidates policy=incremental_oriented_bvh_v1"
            << " mesh_idx=" << mesh_idx << " stroke_id=" << session.stroke_id
            << " input_revision=" << resources->pending_input_revision + 1u
            << " input_records=" << words.size()/kGpuPaintPendingRecordTexels << " groups=" << group_count
            << " committed_preview_omitted=" << (m_gpu_paint_queue.pending.size() - m_gpu_paint_queue.authority_pending_count())
            << " reused_groups=" << candidate_stats.reused_groups << " queried_groups=" << candidate_stats.queried_groups
            << " cache_reset=" << PaintProfiling::bool_flag(candidate_stats.cache_reset)
            << " bounds_tests=" << candidate_stats.bounds_tests << " coarsened_nodes=" << candidate_stats.coarsened_nodes
            << " reused_coarse_prefix=" << PaintProfiling::bool_flag(candidate_stats.reused_coarse_prefix)
            << " selected_facets=" << selected_facets << " bridged_vertices=" << bridged_vertices
            << " draw_ranges=" << resources->pending_draw_first.size()
            << " complete=" << PaintProfiling::bool_flag(resources->pending_draw_ranges_complete)
            << " reason=" << resources->pending_candidate_reason
            << " committed_cache_preserved=" << PaintProfiling::bool_flag(resources->committed_frame_cache_is_input_independent())
            << " cpu_us=" << PaintProfiling::timestamp_us() - candidate_started_us;
    });
    resources->pending_input_words.swap(words);
    resources->pending_input_upload_failed = false;
    resources->pending_input_queue_revision = m_gpu_paint_queue.revision;
    resources->pending_input_live_stroke_id = live_stroke_id;
    resources->pending_input_live_sample_serial = live_sample_serial;
    ++resources->pending_input_revision;
    // A queue executor is represented by the queue's complete frozen input;
    // an original drag is represented above. Never hide an unrepresented live
    // transaction (e.g. a height stroke using its separate immediate preview).
    resources->pending_input_covers_working = complete_input && (!session.active ||
        session.mesh_idx != mesh_idx || live_input ||
        (!m_gpu_paint_queue.pending.empty() &&
         m_gpu_paint_queue.pending.front()->id == m_gpu_paint_queue.executing &&
         GpuPaintMultipartHeight::previews(*m_gpu_paint_queue.pending.front(), mesh_idx, resources->mesh_revision)));
    // Keep the verified committed color/depth baseline while pending input
    // changes. Composite/legacy caches still contain input-dependent pixels.
    // Actual reuse also checks the renderer's complete Store/view signature.
    // Queue removal is not a paint-value change. Keep an adopted Page image
    // when no new input exists; the dedicated renderer still checks the exact
    // Page identity and complete display context before restoring it.
    const bool adopted_page_without_input = resources->page_frame_snapshot.valid &&
        resources->page_frame_snapshot.committed && !session.active &&
        resources->pending_input_words.empty();
    if (!resources->committed_frame_cache_is_input_independent() && !adopted_page_without_input)
        resources->hover_frame_cache_valid = false;
}
} // namespace Slic3r::GUI
