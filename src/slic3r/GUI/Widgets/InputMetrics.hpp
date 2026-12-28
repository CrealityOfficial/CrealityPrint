#pragma once

#include "../GUI.hpp"
#include <wx/window.h>
#include <algorithm>

namespace Slic3r::GUI {

inline wxSize preset_input_size(const wxWindow& window)
{
    return window.FromDIP(wxSize(120, 28));
}

// A spin arrow, a new combo selection or a DPI change can trigger a fresh
// measurement after Field has sized the control.
inline int single_line_input_height(const wxWindow& input, int editor_height)
{
    if (in_process_parameter_list(&input))
        return std::max(input.FromDIP(settings_process_input_height), editor_height + 2 * input.FromDIP(1));
    return std::max(1, editor_height + input.FromDIP(8));
}

inline constexpr int process_input_unit_inset = 10;
inline constexpr int process_choice_icon_size = 16;

} // namespace Slic3r::GUI
