#pragma once

#include <string_view>

namespace Slic3r::GUI {

// Describe a completed device probe. This does not change device admission,
// the stored preference or the mode of an active painting session.
enum class WindowsPaintIssue {
    None, Environment, NoContext, OpenGLVersion, BlockedDriver, MissingInterface, ComputeLimits, Unknown
};

constexpr WindowsPaintIssue windows_paint_issue(bool allowed, std::string_view reason)
{
    if (!allowed) return WindowsPaintIssue::Environment;
    if (reason == "supported") return WindowsPaintIssue::None;
    if (reason == "no_current_context") return WindowsPaintIssue::NoContext;
    // On Windows the compute backend requires GLAD_GL_VERSION_4_3.
    if (reason == "compute_backend_unavailable") return WindowsPaintIssue::OpenGLVersion;
    if (reason == "nvidia_p1000_385_69_shader_link_hang") return WindowsPaintIssue::BlockedDriver;
    if (reason == "missing_gl_entry_point") return WindowsPaintIssue::MissingInterface;
    if (reason == "insufficient_compute_resources") return WindowsPaintIssue::ComputeLimits;
    return WindowsPaintIssue::Unknown;
}

} // namespace Slic3r::GUI
