#ifndef slic3r_GUI_GpuPaintHeightFrozenDisplayPolicy_hpp_
#define slic3r_GUI_GpuPaintHeightFrozenDisplayPolicy_hpp_

#include "FinalizationPolicy.hpp"

namespace Slic3r::GUI {

enum class GpuPaintFrozenHeightDisplayReason : uint8_t {
    Ready = 0,
    Disabled,
    InactiveGizmo,
    ScopeMismatch,
    InactiveSession,
    StrokeMismatch,
    DifferentOperation,
    DifferentPhase,
    PagePublished,
    InputNotFrozen,
    WorkingFailed,
    HistoryPending,
    AdditionalInput,
    PreviewUnavailable,
    BaselineMismatch
};

struct GpuPaintFrozenHeightQueueInput {
    uint64_t pending_count = 0u;
    uint64_t executing_id = 0u;
    uint64_t front_id = 0u;
    uint64_t preview_owner_stroke = 0u;
    uint64_t session_stroke = 0u;
    uint64_t queued_mesh_revision = 0u;
    uint64_t session_mesh_revision = 0u;
    int queued_mesh = -1;
    int session_mesh = -1;
};

// Both immediate-input adoption and native queue execution explicitly bind
// the preview owner at their unique session creation/adoption boundary.
inline bool gpu_paint_frozen_height_queue_is_current(
    const GpuPaintFrozenHeightQueueInput& input) noexcept
{
    return input.pending_count == 1u && input.executing_id != 0u &&
        input.front_id == input.executing_id && input.session_stroke != 0u &&
        input.preview_owner_stroke == input.session_stroke &&
        input.queued_mesh >= 0 && input.queued_mesh == input.session_mesh &&
        input.queued_mesh_revision == input.session_mesh_revision;
}

// Scheduling and the currently selected UI tool do not prove the accepted
// operation. A sealed HeightRange keeps using its immutable predecessor plus
// the entire frozen band union until the atomic Page handoff. The renderer
// separately checks the exact camera/context and complete compact coverage.
struct GpuPaintFrozenHeightDisplayInput {
    GpuPaintFinalizationState phase = GpuPaintFinalizationState::Idle;
    uint64_t session_stroke = 0u;
    uint64_t finalization_stroke = 0u;
    bool enabled = false;
    bool gizmo_active = false;
    bool scope_matches = false;
    bool session_active = false;
    bool height_operation = false;
    bool input_frozen = false;
    bool page_native = false;
    bool page_published = false;
    bool working_failed = false;
    bool history_pending = false;
    bool additional_input = false;
    bool preview_valid = false;
    bool exact_baseline = false;
    // Diagnostic context, deliberately independent of frozen-input ownership.
    bool background_wait = false;
    bool current_height_tool = false;
};

inline GpuPaintFrozenHeightDisplayReason gpu_paint_frozen_height_display_reason(
    const GpuPaintFrozenHeightDisplayInput& input) noexcept
{
    using Reason = GpuPaintFrozenHeightDisplayReason;
    if (!input.enabled) return Reason::Disabled;
    if (!input.gizmo_active) return Reason::InactiveGizmo;
    if (!input.scope_matches) return Reason::ScopeMismatch;
    if (!input.session_active) return Reason::InactiveSession;
    if (input.session_stroke == 0u || input.session_stroke != input.finalization_stroke)
        return Reason::StrokeMismatch;
    if (!input.height_operation) return Reason::DifferentOperation;
    if (input.phase != GpuPaintFinalizationState::Draining &&
        input.phase != GpuPaintFinalizationState::PreparingCommittedDisplay)
        return Reason::DifferentPhase;
    if (input.page_published) return Reason::PagePublished;
    if (!input.input_frozen || !input.page_native) return Reason::InputNotFrozen;
    if (input.working_failed) return Reason::WorkingFailed;
    if (input.history_pending) return Reason::HistoryPending;
    if (input.additional_input) return Reason::AdditionalInput;
    if (!input.preview_valid) return Reason::PreviewUnavailable;
    if (!input.exact_baseline) return Reason::BaselineMismatch;
    return Reason::Ready;
}

inline const char* gpu_paint_frozen_height_display_reason_name(
    GpuPaintFrozenHeightDisplayReason reason) noexcept
{
    switch (reason) {
    case GpuPaintFrozenHeightDisplayReason::Ready: return "ready";
    case GpuPaintFrozenHeightDisplayReason::Disabled: return "disabled";
    case GpuPaintFrozenHeightDisplayReason::InactiveGizmo: return "inactive_gizmo";
    case GpuPaintFrozenHeightDisplayReason::ScopeMismatch: return "scope_mismatch";
    case GpuPaintFrozenHeightDisplayReason::InactiveSession: return "inactive_session";
    case GpuPaintFrozenHeightDisplayReason::StrokeMismatch: return "stroke_mismatch";
    case GpuPaintFrozenHeightDisplayReason::DifferentOperation: return "different_operation";
    case GpuPaintFrozenHeightDisplayReason::DifferentPhase: return "different_phase";
    case GpuPaintFrozenHeightDisplayReason::PagePublished: return "page_published";
    case GpuPaintFrozenHeightDisplayReason::InputNotFrozen: return "input_not_frozen";
    case GpuPaintFrozenHeightDisplayReason::WorkingFailed: return "working_failed";
    case GpuPaintFrozenHeightDisplayReason::HistoryPending: return "history_pending";
    case GpuPaintFrozenHeightDisplayReason::AdditionalInput: return "additional_input";
    case GpuPaintFrozenHeightDisplayReason::PreviewUnavailable: return "preview_unavailable";
    case GpuPaintFrozenHeightDisplayReason::BaselineMismatch: return "baseline_mismatch";
    }
    return "unknown";
}

} // namespace Slic3r::GUI

#endif
