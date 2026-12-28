#include "slic3r/GUI/GpuSurfacePaint/Integration/HeightFrozenDisplayPolicy.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static GpuPaintFrozenHeightDisplayInput sealed_height()
{
    GpuPaintFrozenHeightDisplayInput input;
    input.phase = GpuPaintFinalizationState::Draining;
    input.session_stroke = input.finalization_stroke = 27u;
    input.enabled = input.gizmo_active = input.scope_matches = true;
    input.session_active = input.height_operation = input.input_frozen = true;
    input.page_native = input.preview_valid = input.exact_baseline = true;
    input.background_wait = input.current_height_tool = true;
    return input;
}

static void check_frozen_operation_survives_ui_and_wait_transitions()
{
    using Reason = GpuPaintFrozenHeightDisplayReason;
    auto input = sealed_height();
    require(gpu_paint_frozen_height_display_reason(input) == Reason::Ready,
        "sealed height must use its exact immutable predecessor");
    // Selecting a later brush changes the UI, not the accepted frozen bands.
    // The previous outer tool check discarded this display before Page commit.
    input.current_height_tool = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::Ready,
        "current UI tool must not replace the accepted height operation");
    // A render-driven tick may have no background timer. Neither scheduling
    // choice changes the immutable input or permits a complete-frame ack.
    input.background_wait = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::Ready,
        "background timer state must not revoke a sealed height display");
    input.phase = GpuPaintFinalizationState::PreparingCommittedDisplay;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::Ready,
        "unpublished frozen input must survive committed-display preparation");
    require(!gpu_paint_finalization_accepts_complete_frame(input.phase),
        "frozen predecessor must not acknowledge the committed render barrier");
    input.page_published = true;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::PagePublished,
        "atomic Page publication must end frozen predecessor admission");
}

static void check_failed_or_changed_value_rejects()
{
    using Reason = GpuPaintFrozenHeightDisplayReason;
    const auto ready = sealed_height();
    auto input = ready;
    input.session_stroke++;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::StrokeMismatch,
        "a new stroke must not consume a previous frozen display");
    input = ready; input.finalization_stroke = 0u;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::StrokeMismatch,
        "missing finalization owner must reject");
    input = ready; input.exact_baseline = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::BaselineMismatch,
        "Undo or owner/receipt/revision mismatch must reject");
    input = ready; input.additional_input = true;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::AdditionalInput,
        "new accepted queued input cannot be hidden behind the frozen union");
    input = ready; input.working_failed = true;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::WorkingFailed,
        "failed or capacity-blocked work must retain the normal fail-closed route");
    input = ready; input.history_pending = true;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::HistoryPending,
        "pending history navigation must revoke predecessor display");
    input = ready; input.preview_valid = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::PreviewUnavailable,
        "missing, changed or malformed frozen bands must reject");
    input = ready; input.input_frozen = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::InputNotFrozen,
        "live input cannot use a sealed-display route");
    input = ready; input.page_native = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::InputNotFrozen,
        "non-Page input cannot use a Page display proof");
    input = ready; input.height_operation = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::DifferentOperation,
        "a non-height session cannot borrow height preview metadata");
    input = ready; input.session_active = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::InactiveSession,
        "retired session must reject");
    input = ready; input.scope_matches = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::ScopeMismatch,
        "multi-volume or non-isolated view must retain existing fallback");
    input = ready; input.enabled = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::Disabled,
        "runtime feature switch must remain effective");
    input = ready; input.gizmo_active = false;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::InactiveGizmo,
        "inactive gizmo cannot retain frozen presentation");
}

static void check_phase_barriers()
{
    using Reason = GpuPaintFrozenHeightDisplayReason;
    auto input = sealed_height();
    for (const auto phase : { GpuPaintFinalizationState::Idle,
        GpuPaintFinalizationState::CommitQueued,
        GpuPaintFinalizationState::ModelUpdateQueued,
        GpuPaintFinalizationState::ModelUpdateDispatchQueued }) {
        input.phase = phase;
        require(gpu_paint_frozen_height_display_reason(input) == Reason::DifferentPhase,
            "only unpublished drain/preparation phases may use frozen predecessor");
    }
    input.phase = GpuPaintFinalizationState::Draining;
    input.page_published = true;
    require(gpu_paint_frozen_height_display_reason(input) == Reason::PagePublished,
        "even a draining session must stop frozen display after adoption");
    require(gpu_paint_finalization_accepts_complete_frame(GpuPaintFinalizationState::ModelUpdateQueued),
        "current Page frame remains the separate publication barrier");
}

static void check_current_queue_owner()
{
    GpuPaintFrozenHeightQueueInput input;
    input.pending_count = 1u;
    input.executing_id = input.front_id = 6u;
    input.preview_owner_stroke = input.session_stroke = 27u;
    input.queued_mesh = input.session_mesh = 0;
    input.queued_mesh_revision = input.session_mesh_revision = 14u;
    require(gpu_paint_frozen_height_queue_is_current(input),
        "queue ids differ from authority stroke ids; explicit session binding proves current input");
    // Immediate adoption and native execution use the same exact binding.
    // An input-owner flag or merely being first in the queue is not proof.
    auto different = input; different.preview_owner_stroke = 0u;
    require(!gpu_paint_frozen_height_queue_is_current(different), "unbound future queue item must reject");
    different = input; different.preview_owner_stroke++;
    require(!gpu_paint_frozen_height_queue_is_current(different), "another session's preview must reject");
    different = input; different.front_id++;
    require(!gpu_paint_frozen_height_queue_is_current(different), "nonexecuting front must reject");
    different = input; different.executing_id = 0u;
    require(!gpu_paint_frozen_height_queue_is_current(different), "unstarted queue must reject");
    different = input; different.pending_count = 2u;
    require(!gpu_paint_frozen_height_queue_is_current(different), "later pending input must retain composition");
    different = input; different.queued_mesh++;
    require(!gpu_paint_frozen_height_queue_is_current(different), "another mesh must reject");
    different = input; different.queued_mesh_revision++;
    require(!gpu_paint_frozen_height_queue_is_current(different), "another mesh revision must reject");
    auto display = sealed_height();
    display.additional_input = !gpu_paint_frozen_height_queue_is_current(input);
    require(gpu_paint_frozen_height_display_reason(display) == GpuPaintFrozenHeightDisplayReason::Ready,
        "the exactly bound native executor must not reject itself as new input");
    display.additional_input = !gpu_paint_frozen_height_queue_is_current(different);
    require(gpu_paint_frozen_height_display_reason(display) == GpuPaintFrozenHeightDisplayReason::AdditionalInput,
        "different queued input must remain visible through the existing route");
}

int main()
{
    try {
        check_frozen_operation_survives_ui_and_wait_transitions();
        check_failed_or_changed_value_rejects();
        check_phase_barriers();
        check_current_queue_owner();
        std::cout << "PASS: frozen height display follows sealed session and exact unpublished Page baseline\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
