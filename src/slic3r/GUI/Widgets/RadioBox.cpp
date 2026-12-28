#include "RadioBox.hpp"
#include "ControlAppearance.hpp"

#include "../wxExtensions.hpp"
#include "Label.hpp"
#include "StyledDialog.hpp"
#include "../GUI_App.hpp"

#include <algorithm>
#include <wx/graphics.h>

#ifdef __WXMSW__
#include <wx/dcbuffer.h>
#include <wx/msw/dc.h>
#include <wx/msw/wrapwin.h>
#include <wx/renderer.h>
#endif

#ifdef __WXGTK3__
#include "../GUI_Utils.hpp"
#endif

namespace Slic3r { 
namespace GUI {
StyledRadioButton::StyledRadioButton(wxWindow* parent, const wxString& label, long style, int minimum_width)
    : wxRadioButton(parent, wxID_ANY, label, wxDefaultPosition, wxDefaultSize, style)
{
    SetFont(Label::Body_13);
#ifdef __WXMSW__
    // A custom foreground enables owner drawing, including paints initiated by Windows.
    SetForegroundColour(DialogStyle::Text());
#endif
    if (minimum_width > 0)
        SetMinSize(wxSize(std::max(FromDIP(minimum_width), GetBestSize().x), -1));
}

namespace {

wxColour radio_indicator_colour(bool selected, bool enabled)
{
    const bool dark = wxGetApp().dark_mode();
    return wxColour(!enabled ? (dark ? "#7C8794" : "#9199A6")
                             : selected ? "#1FCA63" : (dark ? "#A3ADBB" : "#7A7D88"));
}

} // namespace

void StyledRadioButton::PaintIndicator(wxGraphicsContext& gc, const wxRect2DDouble& bounds, bool selected, bool enabled)
{
    const double unit = bounds.m_width / IndicatorDiameter;
    const double stroke = (selected ? 2.0 : 1.5) * unit;
    const wxColour colour = radio_indicator_colour(selected, enabled);
    gc.SetPen(gc.CreatePen(wxGraphicsPenInfo(colour, stroke)));
    gc.SetBrush(*wxTRANSPARENT_BRUSH);
    gc.DrawEllipse(bounds.m_x + stroke / 2.0, bounds.m_y + stroke / 2.0,
                   bounds.m_width - stroke, bounds.m_height - stroke);
    if (selected) {
        gc.SetPen(*wxTRANSPARENT_PEN);
        gc.SetBrush(wxBrush(colour));
        gc.DrawEllipse(bounds.m_x + 5.0 * unit, bounds.m_y + 5.0 * unit, 8.0 * unit, 8.0 * unit);
    }
}

#ifdef __WXMSW__
wxSize StyledRadioButton::DoGetBestSize() const
{
    const wxSize text = GetTextExtent(GetLabelText());
    return wxSize(FromDIP(24) + text.x + FromDIP(1), std::max(FromDIP(IndicatorDiameter), text.y + FromDIP(2)));
}

bool StyledRadioButton::MSWOnDraw(WXDRAWITEMSTRUCT* item)
{
    const auto* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(item);
    const wxSize size = GetClientSize();
    if (size.x <= 0 || size.y <= 0)
        return true;

    wxDCTemp target(draw->hDC, size);
    wxBufferedDC dc(&target, size);
    // Unlike wxBufferedPaintDC, the temporary owner-draw DC has no window.
    // Attach it before selecting the font so wxMSW uses this monitor's DPI.
    dc.GetImpl()->SetWindow(this);
    dc.SetBackground(wxBrush(DialogStyle::Surface()));
    dc.Clear();

    const bool selected = GetValue();
    const bool enabled = Slic3r::GUI::enabled_for_paint(*this);
    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(dc)}) {
        const double diameter = IndicatorDiameter * FromDIP(100) / 100.0;
        PaintIndicator(*gc, wxRect2DDouble(0, (size.y - diameter) / 2.0, diameter, diameter), selected, enabled);
    }

    wxFont font = GetFont();
    font.WXAdjustToPPI(GetDPI());
    dc.SetFont(font);
    dc.SetTextForeground(enabled ? DialogStyle::Text() : radio_indicator_colour(selected, enabled));
    const wxString label = GetLabelText();
    const wxSize text = dc.GetTextExtent(label);
    const wxPoint position(FromDIP(24), (size.y - text.y) / 2);
    dc.DrawText(label, position);
    if ((draw->itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) {
        wxRect focus(position, text);
        focus.Inflate(1);
        wxRendererNative::Get().DrawFocusRect(this, dc, focus);
    }
    return true;
}
#endif

RadioBox::RadioBox(wxWindow *parent)
    : wxBitmapToggleButton(parent, wxID_ANY, wxNullBitmap, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE), m_on(this, "radio_on", 18), m_off(this, "radio_off", 18)
{
    // SetBackgroundStyle(wxBG_STYLE_TRANSPARENT);
    if (parent) SetBackgroundColour(parent->GetBackgroundColour());
    // Bind(wxEVT_TOGGLEBUTTON, [this](auto& e) { update(); e.Skip(); });

#ifdef __WXGTK3__
    RemoveButtonBorder(this);
#endif

    SetSize(m_on.GetBmpSize());
    SetMinSize(m_on.GetBmpSize());
    update();
}

void RadioBox::SetValue(bool value)
{
    wxBitmapToggleButton::SetValue(value);
    update();
}

bool RadioBox::GetValue()
{
    return wxBitmapToggleButton::GetValue();
}


void RadioBox::Rescale()
{
    m_on.msw_rescale();
    m_off.msw_rescale();
    SetSize(m_on.GetBmpSize());
    SetMinSize(m_on.GetBmpSize());
    update();
}

void RadioBox::SetHovered(bool hovered)
{
    if (m_hovered == hovered)
        return;
    m_hovered = hovered;
    update();
}

void RadioBox::update()
{
    const auto& icon = GetValue() ? m_on : m_off;
    if (m_hovered && IsEnabled())
        SetBitmap(create_scaled_bitmap(icon.name() + (wxGetApp().dark_mode() ? "_hover_dark" : "_hover"), this, icon.px_cnt()));
    else
        SetBitmap(icon.bmp());
}

}
}

