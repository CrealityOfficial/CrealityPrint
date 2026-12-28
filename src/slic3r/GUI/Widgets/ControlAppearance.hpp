#pragma once

#include <wx/window.h>

namespace Slic3r::GUI {

// wx disables a top-level window while a dialog is open, but deliberately
// leaves its native child controls looking as they did before. Match that
// behaviour for owner-drawn controls. Still honour a disabled control or
// container. Input, focus and hover checks must continue to use IsEnabled().
inline bool enabled_for_paint(const wxWindow& control)
{
#ifdef __WXMSW__
    for (auto* window = &control; window && !window->IsTopLevel(); window = window->GetParent())
        if (!window->IsThisEnabled())
            return false;
    return true;
#else
    return control.IsEnabled();
#endif
}

} // namespace Slic3r::GUI
