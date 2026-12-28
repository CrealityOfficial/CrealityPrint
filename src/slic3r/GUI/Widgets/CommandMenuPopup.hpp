#pragma once

#include <wx/defs.h>

#ifdef __WXMSW__
class wxFont;
class wxMenu;
class wxRect;
class wxWindow;

namespace Slic3r::GUI {

// Show an existing wxMenu below a screen-space toolbar anchor.
void ShowCommandMenu(wxWindow& owner, wxMenu& menu, const wxRect& anchor, const wxFont& label_font);

} // namespace Slic3r::GUI
#endif
