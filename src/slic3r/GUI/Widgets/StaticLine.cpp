#include "StaticLine.hpp"
#include "Label.hpp"
#include "StateColor.hpp"
#include "../GUI.hpp"
#include "../GUI_App.hpp"
#include "../SidebarLayout.hpp"

#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <boost/log/trivial.hpp>

BEGIN_EVENT_TABLE(StaticLine, wxWindow)

// catch paint events
EVT_PAINT(StaticLine::paintEvent)

END_EVENT_TABLE()

StaticLine::StaticLine(wxWindow *parent, bool vertical, const wxString &label, const wxString &icon)
    : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
    , vertical(vertical)
{
    wxWindow::SetBackgroundColour(parent->GetBackgroundColour());
#ifdef __WXMSW__
    if (Slic3r::GUI::in_process_parameter_list(this)) {
        // Keep the title and icon visible through modal transitions.
        Slic3r::GUI::bind_sidebar_surface_paint(this, [this](wxDC& dc) {
            if (!Slic3r::GUI::paint_settings_panel_background(dc, *this)) {
                dc.SetBackground(wxBrush(GetBackgroundColour()));
                dc.Clear();
            }
            render(dc);
        });
    }
#endif
    this->lineColor = wxColour("#EEEEEE");
    DisableFocusFromKeyboard();
    SetFont(Label::Body_13);
    wxWindow::SetLabel(label);
    SetIcon(icon);
}

void StaticLine::SetLabel(const wxString& label)
{
    wxWindow::SetLabel(label);
    messureSize();
    Refresh();
}

bool StaticLine::SetFont(const wxFont& font)
{
    const bool changed = wxWindow::SetFont(font);
    messureSize();
    Refresh();
    return changed;
}

void StaticLine::SetIcon(const wxString &icon)
{
    if (icon.IsEmpty()) {
        this->icon = ScalableBitmap();
    } else {
        try {
            this->icon = ScalableBitmap(this, icon.ToStdString(), 18);
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "Failed to load StaticLine icon '" << icon.ToStdString() << "': " << ex.what();
            this->icon = ScalableBitmap();
        }
    }
    messureSize();
    Refresh();
}

void StaticLine::SetLineColour(wxColour color)
{
    this->lineColor = color;
}

int StaticLine::GetTextInset() const
{
    return icon.bmp().IsOk() ? icon.GetBmpWidth() + 5 : (show_rule ? 0 : FromDIP(5));
}

void StaticLine::Rescale()
{
    if (this->icon.bmp().IsOk())
        this->icon.msw_rescale();
    messureSize();
}

void StaticLine::paintEvent(wxPaintEvent& evt)
{
    wxPaintDC dc(this);
    Slic3r::GUI::paint_settings_panel_background(dc, *this);
    render(dc);
}

void StaticLine::messureSize()
{
    wxClientDC dc(this);
    wxSize textSize = dc.GetTextExtent(GetLabel());
    wxSize szContent = textSize;
    if (this->icon.bmp().IsOk()) {
        if (szContent.y > 0) {
            // BBS norrow size between text and icon
            szContent.x += 5;
        }
        wxSize szIcon = this->icon.GetBmpSize();
        szContent.x += szIcon.x;
        if (szIcon.y > szContent.y) szContent.y = szIcon.y;
    }
    if (vertical)
        szContent.y += 10;
    else {
        szContent.x += 10;
        if (!icon.bmp().IsOk())
            szContent.x += GetTextInset();
        if (!GetLabel().IsEmpty())
            szContent.y += FromDIP(2);
    }

    if(GetLabel() == " " && !vertical)//a horizontal line
        szContent.y = 3;

    SetMinSize(szContent);
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
void StaticLine::render(wxDC& dc)
{
    wxSize size = GetSize();
    wxSize textSize;
    auto   label = GetLabel();
    if(label == " ")//a horizontal line
        label.clear();

    if (!label.IsEmpty()) textSize = dc.GetTextExtent(label);
    wxRect titleRect{{0, 0}, size};
    titleRect.height = wxMax(icon.GetBmpHeight(), textSize.GetHeight());
    int contentWidth = icon.GetBmpWidth() + ((icon.bmp().IsOk() && textSize.GetWidth() > 0) ? 5 : 0) +
                textSize.GetWidth();
    if (vertical) titleRect.Deflate((size.GetWidth() - contentWidth) / 2, 0);
    if (icon.bmp().IsOk())
        dc.DrawBitmap(icon.bmp(), {0, (size.y - icon.GetBmpHeight()) / 2});
    titleRect.x += GetTextInset();
    if (!label.IsEmpty()) {
        const bool preset_editor = Slic3r::GUI::preset_parameter_surface(this) != nullptr;
        dc.SetTextForeground(preset_editor && Slic3r::GUI::wxGetApp().dark_mode() ? *wxWHITE :
            StateColor::darkModeColorFor(GetForegroundColour()));
        dc.DrawText(label, titleRect.x, (size.GetHeight() - textSize.GetHeight()) / 2);
        titleRect.x += textSize.GetWidth() + 5;
    }
    if (!show_rule)
        return;
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    const bool preset_editor = Slic3r::GUI::preset_parameter_surface(this) != nullptr;
    dc.SetPen(wxPen(preset_editor ? wxColour(dark ? "#424C59" : "#D4D7E1") :
        GetName() == "right_settings_separator" && dark ? wxColour("#343538") : StateColor::darkModeColorFor(lineColor)));
    if (vertical) {
        size.x /= 2;
        if (titleRect.y > 0) titleRect.y += 5;
        dc.DrawLine(size.x, titleRect.y, size.x, size.y);
    } else {
        size.y /= 2;
        dc.DrawLine(titleRect.x, size.y, size.x, size.y);
    }
}
