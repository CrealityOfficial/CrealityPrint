#include "CheckBox.hpp"
#include "imgui/checkbox_style.h"
#include "ControlAppearance.hpp"
#include "ButtonPaint.hpp"
#include "ParameterSwitchStyle.hpp"
#include "StyledDialog.hpp"

#include "../wxExtensions.hpp"
#include "../GUI_App.hpp"
#include "../GUI.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <tuple>
#include <wx/graphics.h>
#include <wx/renderer.h>
#include <wx/dcclient.h>
#include <wx/dcbuffer.h>
#ifdef __WXMSW__
#include <wx/msw/dc.h>
#include <wx/msw/wrapwin.h>
#endif
#include <wx/image.h>
#include <wx/utils.h>

#ifdef __WXGTK3__
#include "../GUI_Utils.hpp"
#endif

CheckBox::CheckBox(wxWindow *parent, int id)
    : wxBitmapToggleButton(parent, id, wxNullBitmap, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
{
    BindParameterControlFeedback(*this);
#ifdef __WXMSW__
    // Focus changes and WM_PRINTCLIENT must use the same indicator as WM_PAINT.
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    MakeOwnerDrawn();
#else
    Slic3r::GUI::bind_button_paint(*this, [this](wxDC& dc) { paint(dc); });
#endif
    Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent& e) { Refresh(false); e.Skip(); });
    Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) { Refresh(false); e.Skip(); });
    Bind(wxEVT_TOGGLEBUTTON, [this](auto& e) {
        m_half_checked = false;
        update();
        e.Skip();
        if (m_funcItemClickedCb)
            m_funcItemClickedCb();
    });
#ifdef __WXOSX__ // State not fully implement on MacOS
    Bind(wxEVT_SET_FOCUS, &CheckBox::updateBitmap, this);
    Bind(wxEVT_KILL_FOCUS, &CheckBox::updateBitmap, this);
    Bind(wxEVT_ENTER_WINDOW, &CheckBox::updateBitmap, this);
    Bind(wxEVT_LEAVE_WINDOW, &CheckBox::updateBitmap, this);
#endif

#ifdef __WXGTK3__
    Slic3r::GUI::RemoveButtonBorder(this);
#endif
    if (parent)
        SetBackgroundColour(parent->GetBackgroundColour());
    Rescale();
}

void BindParameterControlFeedback(wxWindow& window)
{
    const auto refresh = [control = &window](wxMouseEvent& event) {
        control->Refresh(false);
        event.Skip();
    };
    window.Bind(wxEVT_ENTER_WINDOW, refresh);
    window.Bind(wxEVT_LEAVE_WINDOW, refresh);
    window.Bind(wxEVT_LEFT_DOWN, refresh);
    window.Bind(wxEVT_LEFT_UP, refresh);
}

void CheckBox::SetParameterSwitch()
{
    m_parameter_switch = true;
    // Pooled fields can move between the process list and a preset editor.
    Rescale();
}

// Use exactly the same indicator for a standalone check box and a toggle
// cell. The data view still owns hit testing, keyboard input and selection.
void Slic3r::GUI::paint_dialog_checkbox(wxDC& dc, const wxWindow& window, const wxRect& rect, int state)
{
    const bool dark = wxGetApp().dark_mode();
    const bool half_checked = (state & wxCONTROL_UNDETERMINED) != 0;
    const bool checked = half_checked || (state & wxCONTROL_CHECKED);
    const bool enabled = !(state & wxCONTROL_DISABLED);
    const bool hovered = enabled && (state & wxCONTROL_CURRENT);
    const bool pressed = enabled && (state & wxCONTROL_PRESSED);
    const bool focused = enabled && (state & wxCONTROL_FOCUSED);
    const int dpi_percent = window.FromDIP(100);
    const double unit = dpi_percent / 100.0;
#ifdef __WXMSW__
    const double content_scale = 1.0;
#else
    const double content_scale = std::max(1.0, dc.GetContentScaleFactor());
#endif
    const int box_logical = std::max(1, int(std::lround(16 * unit)));
    const int pixel_size = std::max(1, int(std::lround(box_logical * content_scale)));
    const unsigned int flags =
        (dark ? 1u : 0u) | (checked ? 2u : 0u) | (half_checked ? 4u : 0u) |
        (enabled ? 8u : 0u) | (hovered ? 16u : 0u) | (pressed ? 32u : 0u) | (focused ? 64u : 0u);
    const auto key = std::make_tuple(dpi_percent, int(std::lround(content_scale * 100.0)), flags);
    static std::map<decltype(key), wxBitmap> box_cache;
    auto found = box_cache.find(key);
    if (found == box_cache.end()) {
        wxImage image(pixel_size, pixel_size, true);
        if (image.IsOk()) {
            image.InitAlpha();
            std::memset(image.GetAlpha(), 0, size_t(pixel_size) * pixel_size);
            if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(image)}) {
                const auto face = CheckboxStyle::face(dark, checked, enabled, hovered, pressed, focused);
                const auto colour = [](CheckboxStyle::Color c) { return wxColour(c.r, c.g, c.b); };
                const double scale = pixel_size / CheckboxStyle::size;
                gc->DisableOffset();
                gc->Scale(scale, scale);
                gc->SetPen(*wxTRANSPARENT_PEN);
                gc->SetBrush(wxBrush(colour(face.border)));
                gc->DrawRoundedRectangle(0, 0, 16, 16, CheckboxStyle::radius);
                if (!checked) {
                    gc->SetBrush(wxBrush(colour(face.fill)));
                    gc->DrawRoundedRectangle(1, 1, 14, 14, CheckboxStyle::radius - 1);
                } else {
                    gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(colour(face.mark), CheckboxStyle::stroke)
                                             .Cap(wxCAP_ROUND).Join(wxJOIN_ROUND)));
                    if (half_checked)
                        gc->StrokeLine(4.5, 8, 11.5, 8);
                    else {
                        const wxPoint2DDouble tick[]{{4, 8}, {7, 11}, {12, 5}};
                        gc->StrokeLines(3, tick);
                    }
                }
            }
            if (dark && !enabled) {
                // Fade the completed indicator once, including its antialiased edges.
                auto* alpha = image.GetAlpha();
                for (int i = 0; i < pixel_size * pixel_size; ++i)
                    alpha[i] = (alpha[i] * 102 + 127) / 255;
            }
            if (box_cache.size() >= 64)
                box_cache.clear();
            found = box_cache.emplace(key, wxBitmap(image, 32, content_scale)).first;
        }
    }
    if (found != box_cache.end() && found->second.IsOk())
        dc.DrawBitmap(found->second, rect.x + (rect.width - box_logical) / 2,
                      rect.y + (rect.height - box_logical) / 2, true);
}

#ifdef __WXMSW__
bool CheckBox::MSWOnDraw(WXDRAWITEMSTRUCT* item)
{
    const wxSize size = GetClientSize();
    if (size.x > 0 && size.y > 0) {
        wxDCTemp target(reinterpret_cast<const DRAWITEMSTRUCT*>(item)->hDC, size);
        wxBufferedDC dc(&target, size);
        dc.GetImpl()->SetWindow(this);
        paint(dc);
    }
    return true;
}
#endif

void CheckBox::paint(wxDC& dc)
{
    using namespace Slic3r::GUI;
    const bool dark = wxGetApp().dark_mode();
    // A pooled field can move from the right panel to a preset editor.
    if (m_parameter_switch && !preset_parameter_surface(this) && !DialogStyle::IsStyled(this)) {
        for (auto* panel = GetParent(); panel && !panel->IsTopLevel(); panel = panel->GetParent()) {
            if (panel->GetName() == "right_settings_panel") {
                paint_parameter_switch(dc, *this, GetValue(), m_half_checked, wxColour(dark ? "#292F37" : "#F6F6FA"));
                return;
            }
        }
    }
    DialogStyle::PaintControlBackground(dc, *this);
    const bool enabled = enabled_for_paint(*this);
    const wxMouseState mouse = wxGetMouseState();
    const bool hovered = IsEnabled() && GetScreenRect().Contains(mouse.GetPosition());
    const bool pressed = hovered && mouse.LeftIsDown();
    const int state = (GetValue() ? wxCONTROL_CHECKED : 0) | (m_half_checked ? wxCONTROL_UNDETERMINED : 0) |
                      (enabled ? 0 : wxCONTROL_DISABLED) | (hovered ? wxCONTROL_CURRENT : 0) |
                      (pressed ? wxCONTROL_PRESSED : 0) | (HasFocus() ? wxCONTROL_FOCUSED : 0);
    const wxString label = GetLabel();
    wxRect box = GetClientRect();
    if (!label.empty())
        box.width = FromDIP(16);
    paint_dialog_checkbox(dc, *this, box, state);
    if (!label.empty()) {
        dc.SetFont(GetFont());
        dc.SetBackgroundMode(wxTRANSPARENT);
        dc.SetTextForeground(wxColour(enabled ? (dark ? "#DBDBDB" : "#20232D")
                                               : (dark ? "#7C8794" : "#9199A6")));
        dc.DrawText(label, FromDIP(20), (box.height - dc.GetTextExtent(label).y) / 2);
    }
}

void PaintParameterSwitch(wxWindow& window, bool checked, bool half_checked, const wxColour& background)
{
    wxPaintDC dc(&window);
    Slic3r::GUI::paint_parameter_switch(dc, window, checked, half_checked, background);
}

void Slic3r::GUI::paint_parameter_switch(wxDC& dc, wxWindow& window, bool checked, bool half_checked, const wxColour& background)
{
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    if (!Slic3r::GUI::paint_settings_panel_background(dc, window)) {
        dc.SetBackground(wxBrush(background));
        dc.Clear();
    }
    const wxSize size = window.GetClientSize();
    const int dpi_percent = window.FromDIP(100);
    const double u = std::min({dpi_percent / 100.0, size.x / parameter_switch_width, size.y / parameter_switch_height});
    if (u <= 0 || size.x <= 0 || size.y <= 0)
        return;

    const bool enabled = enabled_for_paint(window);
    const bool on = checked && !half_checked;
    const bool hovered = window.IsEnabled() && window.GetScreenRect().Contains(wxGetMousePosition());
    const bool pressed = hovered && wxGetMouseState().LeftIsDown();
#ifdef __WXMSW__
    const double content_scale = 1.0;
#else
    const double content_scale = std::max(1.0, dc.GetContentScaleFactor());
#endif
    const unsigned int flags =
        (dark ? 1u : 0u) | (enabled ? 2u : 0u) | (on ? 4u : 0u) |
        (half_checked ? 8u : 0u) | (hovered ? 16u : 0u) | (pressed ? 32u : 0u);
    const bool align_left = Slic3r::GUI::in_process_parameter_list(&window);
    const auto key = std::make_tuple(size.x, size.y, dpi_percent, int(std::lround(content_scale * 100.0)), flags, align_left);
    static std::map<decltype(key), wxBitmap> switch_cache;
    auto found = switch_cache.find(key);
    if (found == switch_cache.end()) {
        const int pixel_w = std::max(1, int(std::lround(size.x * content_scale)));
        const int pixel_h = std::max(1, int(std::lround(size.y * content_scale)));
        wxImage image(pixel_w, pixel_h, true);
        if (image.IsOk()) {
            image.InitAlpha();
            std::memset(image.GetAlpha(), 0, size_t(pixel_w) * pixel_h);
            if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(image)}) {
                if (content_scale != 1.0)
                    gc->Scale(content_scale, content_scale);
                // Align the track with the input border without shrinking its click target.
                gc->Translate(align_left ? 0.0 : (size.x - parameter_switch_width * u) * 0.5,
                              (size.y - parameter_switch_height * u) * 0.5);
                gc->Scale(u, u);
                draw_parameter_switch(*gc, dark, on, half_checked, enabled, hovered, pressed);
            }
            if (switch_cache.size() >= 64)
                switch_cache.clear();
            found = switch_cache.emplace(key, wxBitmap(image, 32, content_scale)).first;
        }
    }
    if (found != switch_cache.end() && found->second.IsOk())
        dc.DrawBitmap(found->second, 0, 0, true);
}

void CheckBox::SetValue(bool value)
{
	wxBitmapToggleButton::SetValue(value);
	update();
}

void CheckBox::SetHalfChecked(bool value)
{
	m_half_checked = value;
	update();
}

void CheckBox::Rescale()
{
    using namespace Slic3r::GUI;
    const wxString label = GetLabel();
    if (m_parameter_switch && !label.empty()) {
        const wxSize text_size = GetTextExtent(label);
        SetMinSize(wxSize(FromDIP(20) + text_size.x, std::max(FromDIP(16), text_size.y)));
    } else if (m_parameter_switch && in_process_parameter_list(this)) {
        // The row layout adds its own gap after the editor.
        SetMinSize(FromDIP(wxSize(wxRound(parameter_switch_width), settings_process_input_height)));
    } else {
        SetMinSize(FromDIP(wxSize(30, 30)));
    }
    SetSize(GetMinSize());
    update();
}

void CheckBox::update()
{
#ifdef __WXOSX__
    // Native Cocoa toggles also request state bitmaps directly.
    const auto indicator = [this](int flags) {
        wxBitmap bmp;
        bmp.CreateWithLogicalSize(FromDIP(wxSize(30, 30)), GetContentScaleFactor(), 32);
        wxMemoryDC dc(bmp);
        dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        dc.Clear();
        const int value = m_half_checked ? wxCONTROL_UNDETERMINED : GetValue() ? wxCONTROL_CHECKED : 0;
        Slic3r::GUI::paint_dialog_checkbox(dc, *this, wxRect(wxPoint(), dc.GetSize()), flags | value);
        dc.SelectObject(wxNullBitmap);
        return bmp;
    };
    SetBitmapLabel(indicator(0));
    SetBitmapDisabled(indicator(wxCONTROL_DISABLED));
    SetBitmapCurrent(indicator(wxCONTROL_CURRENT));
    SetBitmapPressed(indicator(wxCONTROL_PRESSED));
    wxCommandEvent event(wxEVT_UPDATE_UI);
    updateBitmap(event);
#endif
    Refresh(false);
}

#ifdef __WXOSX__

bool CheckBox::Enable(bool enable)
{
    bool result = wxBitmapToggleButton::Enable(enable);
    if (result) {
        m_disable = !enable;
        wxCommandEvent e(wxEVT_ACTIVATE);
        updateBitmap(e);
    }
    return result;
}

wxBitmap CheckBox::DoGetBitmap(State which) const
{
    if (m_disable) {
        return wxBitmapToggleButton::DoGetBitmap(State_Disabled);
    }
    if (m_focus) {
        return wxBitmapToggleButton::DoGetBitmap(State_Current);
    }
    return wxBitmapToggleButton::DoGetBitmap(which);
}

void CheckBox::updateBitmap(wxEvent & evt)
{
    evt.Skip();
    if (evt.GetEventType() == wxEVT_ENTER_WINDOW) {
        m_hover = true;
    } else if (evt.GetEventType() == wxEVT_LEAVE_WINDOW) {
        m_hover = false;
    } else {
        if (evt.GetEventType() == wxEVT_SET_FOCUS) {
            m_focus = true;
        } else if (evt.GetEventType() == wxEVT_KILL_FOCUS) {
            m_focus = false;
        }
        wxMouseEvent e;
        if (m_hover)	
            OnEnterWindow(e);
        else
            OnLeaveWindow(e);
    }
}
	
#endif
