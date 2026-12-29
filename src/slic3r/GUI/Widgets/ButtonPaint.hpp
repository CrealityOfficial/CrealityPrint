#pragma once

#include <functional>

class wxColour;
class wxDC;
class wxDataViewCtrl;
class wxWindow;
class wxRect;

namespace Slic3r::GUI {
void bind_button_paint(wxWindow& button, std::function<void(wxDC&)> paint,
                       std::function<bool()> should_paint = {});
void bind_checkbox_column(wxDataViewCtrl& view, unsigned int column);
void paint_dialog_checkbox(wxDC& dc, const wxWindow& window, const wxRect& rect, int state);
void paint_parameter_switch(wxDC& dc, wxWindow& window, bool checked, bool half_checked, const wxColour& background);
}
