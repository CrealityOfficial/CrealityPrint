#pragma once

namespace Slic3r::GUI {

// An exact retained Page history move consumes no Model compatibility value.
// It may cross only the active painter's unpublished-value barrier; an actual
// close, project producer, application boundary or unfinished input still wins.
struct GpuPaintPageHistoryNavigationAdmission {
    bool painter_on = false;
    bool same_project = false;
    bool local_unpublished_page = false;
    bool coordinator_not_required = false;
    bool accepted_input_idle = false;
    bool finalization_idle = false;
    bool history_idle = false;
    bool no_close_request = false;
    bool no_conversion = false;
    bool no_scene_handoff = false;
    bool exact_page_context = false;
    bool exact_page_transition = false;
    bool within_application_boundary = false;
};

inline bool gpu_paint_unpublished_page_history_navigation_allowed(
    const GpuPaintPageHistoryNavigationAdmission& value) noexcept
{
    return value.painter_on && value.same_project && value.local_unpublished_page &&
        value.coordinator_not_required && value.accepted_input_idle &&
        value.finalization_idle && value.history_idle && value.no_close_request &&
        value.no_conversion && value.no_scene_handoff && value.exact_page_context &&
        value.exact_page_transition && value.within_application_boundary;
}

} // namespace Slic3r::GUI
