#pragma once

#include "libslic3r/Utils.hpp"

#include <functional>

class wxDC;
class wxWindow;

namespace Slic3r::GUI {
class Sidebar;

inline constexpr int settings_header_height_dip = 35;
inline constexpr int settings_material_bottom_gap_dip = 12;
inline constexpr int settings_process_row_gap_dip = 6;
inline constexpr int settings_process_section_gap_dip = 16;

// Keep the sidebar composed until the outermost layout change completes.
ScopeGuard compose_sidebar_layout(Sidebar& sidebar, bool changing = true);

// Background surfaces can share the sidebar's buffer during a live resize.
void bind_sidebar_surface_paint(wxWindow* surface, std::function<void(wxDC&)> paint);

// Protect individual process inputs when the sidebar isn't composing a frame.
void paint_parameter_control(wxWindow& control, wxDC& dc, const std::function<void(wxDC&)>& paint);
}
