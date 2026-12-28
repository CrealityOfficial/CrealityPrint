#pragma once

#include <wx/scrolwin.h>
#include <wx/textctrl.h>

namespace Slic3r::GUI::DialogStyle {

// Hidden native bars should not make wx lay out tall content at viewport height.
class ScrollView : public wxScrolledWindow
{
public:
    using wxScrolledWindow::wxScrolledWindow;
#ifdef __WXMSW__
    bool Layout() override;
#endif
};

// The view stays a child of its original parent. Add this sizer in place of
// the view so the track stays fixed while the contents move.
wxSizer* ScrollArea(wxWindow& view, bool horizontal = false);
wxTextCtrl* MultilineText(wxWindow* parent, const wxString& value, long style = wxBORDER_NONE,
                          const wxSize& size = wxDefaultSize);

#ifdef __WXMSW__
wxWindow* PresetScrollBar(wxTextCtrl& editor);
bool TextOverflows(wxTextCtrl& editor);
#endif

} // namespace Slic3r::GUI::DialogStyle
