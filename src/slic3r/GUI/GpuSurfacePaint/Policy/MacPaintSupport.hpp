#pragma once

#ifdef __APPLE__
#include <string_view>

namespace Slic3r::GUI {

// Diagnostics only. Device admission remains in GpuPaintAccelerationGate and
// the Metal backend. Keep the codes independent of translated UI strings.
enum class MacPaintIssue {
    None, Environment, NoContext, BlockedDriver, MissingInterface, ComputeLimits,
    SystemVersion, BuildSdk, NoDevice, CommandQueue, OpenGLVersion,
    ShaderLibrary, ShaderFunction, Pipeline, WorkgroupSize, ClearPipeline,
    BufferLength, Unknown
};

struct MacPaintIssueCode {
    MacPaintIssue issue;
    const char* code;
};
inline constexpr MacPaintIssueCode mac_paint_issues[] = {
    {MacPaintIssue::Environment,      "environment_disabled"},
    {MacPaintIssue::NoContext,        "no_current_context"},
    {MacPaintIssue::BlockedDriver,    "nvidia_p1000_385_69_shader_link_hang"},
    {MacPaintIssue::MissingInterface, "missing_gl_entry_point"},
    {MacPaintIssue::ComputeLimits,    "insufficient_compute_resources"},
    {MacPaintIssue::SystemVersion,    "macos_version_too_low"},
    {MacPaintIssue::BuildSdk,         "build_sdk_too_old"},
    {MacPaintIssue::NoDevice,         "metal_device_unavailable"},
    {MacPaintIssue::CommandQueue,     "metal_command_queue_failed"},
    {MacPaintIssue::OpenGLVersion,    "opengl_version_too_low"},
    {MacPaintIssue::ShaderLibrary,    "metal_library_failed"},
    {MacPaintIssue::ShaderFunction,   "metal_function_missing"},
    {MacPaintIssue::Pipeline,         "metal_pipeline_failed"},
    {MacPaintIssue::WorkgroupSize,    "metal_workgroup_limit"},
    {MacPaintIssue::ClearPipeline,    "metal_clear_pipeline_failed"},
    {MacPaintIssue::BufferLength,     "metal_buffer_limit"},
    {MacPaintIssue::Unknown,          "unknown"}
};

inline const char* mac_paint_issue_code(MacPaintIssue issue)
{
    for (const auto& entry : mac_paint_issues)
        if (entry.issue == issue) return entry.code;
    return "supported";
}

inline MacPaintIssue mac_paint_issue_from_code(std::string_view code)
{
    for (const auto& entry : mac_paint_issues)
        if (entry.code == code) return entry.issue;
    return MacPaintIssue::Unknown;
}

namespace paint_compute {
void prewarm_metal_pipelines();
int run_metal_prewarm();
// Probe a small feature shader without marking full admission as complete.
MacPaintIssue metal_preference_issue();
}

} // namespace Slic3r::GUI
#endif
