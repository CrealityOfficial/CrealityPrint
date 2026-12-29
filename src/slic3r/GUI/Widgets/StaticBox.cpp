#include "StaticBox.hpp"
#include "ControlAppearance.hpp"
#include "imgui/control_feedback.h"
#include "StyledDialog.hpp"
#include "ComboBox.hpp"
#include "../GUI.hpp"
#include "../GUI_App.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <tuple>
#include <wx/utils.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/image.h>

BEGIN_EVENT_TABLE(StaticBox, wxWindow)

// catch paint events
//EVT_ERASE_BACKGROUND(StaticBox::eraseEvent)
EVT_PAINT(StaticBox::paintEvent)

END_EVENT_TABLE()

/*
 * Called by the system of by wxWidgets when the panel needs
 * to be redrawn. You can also trigger this call by
 * calling Refresh()/Update().
 */

StaticBox::StaticBox()
    : state_handler(this)
    , radius(8)
{
    border_color = StateColor(
        std::make_pair(0xF0F0F1, (int) StateColor::Disabled), 
        std::make_pair(0x303A3C, (int) StateColor::Normal));
}

StaticBox::StaticBox(wxWindow* parent,
                   wxWindowID      id,
                   const wxPoint & pos,
                   const wxSize &  size, long style)
    : StaticBox()
{
    Create(parent, id, pos, size, style);
}

bool StaticBox::Create(wxWindow* parent, wxWindowID id, const wxPoint& pos, const wxSize& size, long style)
{
    if (style & wxBORDER_NONE)
        border_width = 0;
    wxWindow::Create(parent, id, pos, size, style);
    state_handler.attach({&border_color, &background_color, &background_color2});
    state_handler.update_binds();
    SetBackgroundColour(GetParentBackgroundColor(parent));
    return true;
}

void StaticBox::SetCornerFlags(int flags)
{
    cornerFlags = flags;
    Refresh();
}

void StaticBox::SetCornerRadius(double radius)
{
    this->radius = radius;
    Refresh();
}

void StaticBox::SetBorderWidth(int width)
{
    border_width = width;
    Refresh();
}

void StaticBox::SetBorderColor(StateColor const &color)
{
    border_color = color;
    state_handler.update_binds();
    Refresh();
}

void StaticBox::SetBorderColorNormal(wxColor const &color)
{
    border_color.setColorForStates(color, 0);
    Refresh();
}

void StaticBox::SetBackgroundColor(StateColor const &color)
{
    background_color = color;
    state_handler.update_binds();
    Refresh();
}

void StaticBox::SetBackgroundColorNormal(wxColor const &color)
{
    background_color.setColorForStates(color, 0);
    Refresh();
}

void StaticBox::SetBackgroundColor2(StateColor const &color)
{
    background_color2 = color;
    state_handler.update_binds();
    Refresh();
}

int StaticBox::GetState()
{
    return state_handler.states();
}

wxColor StaticBox::GetParentBackgroundColor(wxWindow* parent)
{
    if (auto box = dynamic_cast<StaticBox*>(parent)) {
        if (box->background_color.count() > 0) {
            if (box->background_color2.count() == 0)
                return Slic3r::GUI::settings_panel_background(parent, box->background_color.defaultColor());
            auto s = box->background_color.defaultColor();
            auto e = box->background_color2.defaultColor();
            int r = (s.Red() + e.Red()) / 2;
            int g = (s.Green() + e.Green()) / 2;
            int b = (s.Blue() + e.Blue()) / 2;
            return Slic3r::GUI::settings_panel_background(parent, wxColor(r, g, b));
        }
    }
    if (parent)
        return Slic3r::GUI::settings_panel_background(parent, parent->GetBackgroundColour());
    return *wxWHITE;
}

void StaticBox::eraseEvent(wxEraseEvent& evt)
{
    // for transparent background, but not work
#ifdef __WXMSW__
    wxDC *dc = evt.GetDC();
    wxSize size = GetSize();
    wxClientDC dc2(GetParent());
    dc->Blit({0, 0}, size, &dc2, GetPosition());
#endif
}

void StaticBox::paintEvent(wxPaintEvent& evt)
{
    // depending on your system you may need to look at double-buffered dcs
    wxPaintDC dc(this);
    const wxString& name = GetName();
    if ((name == "right_settings_header" || name == "right_settings_material_header") &&
        Slic3r::GUI::paint_settings_panel_background(dc, *this))
        return;
    render(dc);
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
namespace {

const wxWindow* settings_panel_for_input(const wxWindow* window)
{
    for (; window && !window->IsTopLevel(); window = window->GetParent())
        if (window->GetName() == "right_settings_panel" || window->GetName() == "preset_editor_parameter_surface" ||
            window->GetName() == "preset_editor_printer_filters")
            return window;
    return Slic3r::GUI::DialogStyle::IsStyled(window) ? window : nullptr;
}

wxColour blend_input_colour(const wxColour& base, const wxColour& overlay, double opacity)
{
    const auto channel = [opacity](int from, int to) {
        return static_cast<unsigned char>(std::lround(from + (to - from) * opacity));
    };
    return wxColour(channel(base.Red(), overlay.Red()), channel(base.Green(), overlay.Green()),
                    channel(base.Blue(), overlay.Blue()));
}

} // namespace

void StaticBox::UseToolbarButtonFeedback()
{
    if (m_toolbar_feedback)
        return;
    m_toolbar_feedback = true;
#ifdef __WXMSW__
    // Compose the background, hover highlight and icon in one small window.
    // Buffering their shared sidebar would also composite the scroll view.
    SetDoubleBuffered(true);
    // render() paints the panel background together with the icon. Erasing it
    // separately can leave an empty button visible during modal transitions.
    SetBackgroundStyle(wxBG_STYLE_PAINT);
#else
    Slic3r::GUI::bind_settings_panel_background(*this);
#endif
    Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) {
        Refresh(false);
        event.Skip();
    });
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
        if (!HasCapture())
            m_toolbar_pressed = false;
        Refresh(false);
        event.Skip();
    });
    Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
        m_toolbar_pressed = IsEnabled();
        Refresh(false);
        // Some toolbar actions open a modal window on mouse down.
        Update();
        event.Skip();
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
        m_toolbar_pressed = false;
        Refresh(false);
        event.Skip();
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& event) {
        m_toolbar_pressed = false;
        Refresh(false);
        event.Skip();
    });
}

void StaticBox::renderToolbarButtonFeedback(wxDC& dc)
{
    if (!m_toolbar_feedback || !IsEnabled())
        return;

    const wxMouseState mouse = wxGetMouseState();
    const wxRect rect = GetClientRect();
    if (!rect.Contains(ScreenToClient(mouse.GetPosition())) || (mouse.LeftIsDown() && !m_toolbar_pressed))
        return;

    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
        const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(Slic3r::GUI::toolbar_button_feedback_colour(dark, m_toolbar_pressed && mouse.LeftIsDown())));
        gc->DrawRoundedRectangle(rect.x, rect.y, rect.width, rect.height, radius);
    }
}

void StaticBox::trackInputStates()
{
    static const StateColor input_states(std::make_pair(0ul,
        int(StateColor::Pressed | StateColor::Focused | StateColor::Hovered)));
    state_handler.attach(input_states);
    state_handler.update_binds();
}

bool StaticBox::is_light_disabled_settings_input() const
{
    return !Slic3r::GUI::enabled_for_paint(*this) && !Slic3r::GUI::wxGetApp().dark_mode() && settings_panel_for_input(this);
}

wxColour StaticBox::disabledInputTextColour()
{
    return wxColour(Slic3r::GUI::wxGetApp().dark_mode() ? "#7C8794" : "#9199A6");
}

wxColour StaticBox::inputTextColour(const wxColour& normal) const
{
    if (!Slic3r::GUI::enabled_for_paint(*this) && settings_panel_for_input(this))
        return disabledInputTextColour();
    return normal;
}

namespace {

// Shared by native settings editors and read-only values drawn in the option row.
struct InputFrame {
    bool dark;
    bool dark_process;
    wxColour backdrop;
    bool enabled = false;
    bool light_preset_search = false;
    bool focused = false;
    bool hovered = false;
    bool pressed = false;

    inline static const wxColour process_fill_top{"#1C2128"};
    inline static const wxColour process_fill_bottom{"#232A32"};

    wxColour surface_state(wxColour base) const
    {
        if (!enabled)
            return blend_input_colour(backdrop, dark ? base : wxColour("#D4D9E2"), 0.4);
        if (hovered && !pressed && !focused) {
            const auto tint = ControlFeedback::hover(dark);
            return blend_input_colour(base, wxColour(tint.color.r, tint.color.g, tint.color.b), tint.alpha / 255.0);
        }
        return base;
    }

    wxColour editor_background() const
    {
        if (dark_process)
            return surface_state(blend_input_colour(process_fill_top, process_fill_bottom, 0.5));
        return surface_state(wxColour(dark ? "#212830" : "#FBFCFD"));
    }

    bool draw(wxDC& dc, const wxRect& box, int dpi_percent, const wxRect& editor_rect,
              const wxColour& editor_bg) const;
};

} // namespace

void StaticBox::renderInput(wxDC& dc, wxWindow* editor, const wxColour& editor_ink)
{
    const wxWindow* panel = settings_panel_for_input(this);
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    const bool enabled = Slic3r::GUI::enabled_for_paint(*this);
    const bool themed = panel != nullptr;
    const bool dark_process = dark && themed && (Slic3r::GUI::in_process_parameter_list(this) ||
        Slic3r::GUI::preset_parameter_surface(this) || panel->GetName() == "preset_editor_printer_filters");
    const int states = state_handler.states();
    auto* dropdown = dynamic_cast<ComboBox*>(this);
    const bool editing = editor && editor->IsShown() && editor->HasFocus();
    InputFrame frame{dark, dark_process, GetParentBackgroundColor(GetParent())};
    frame.enabled = enabled;
    frame.light_preset_search = !dark && GetName() == "preset_editor_search";
    frame.focused = themed && enabled && (editing ||
        (dropdown ? dropdown->is_drop_down() : (states & StateColor::Focused) != 0));
    frame.hovered = themed && enabled && (states & StateColor::Hovered);
    frame.pressed = frame.hovered && (states & StateColor::Pressed) && wxGetMouseState().LeftIsDown();
    const wxColour editor_bg = themed ? frame.editor_background()
        : Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(states));
    if (editor) {
        const bool background_changed = editor->GetBackgroundColour() != editor_bg;
        if (background_changed)
            editor->SetBackgroundColour(editor_bg);
        const wxColour ink = inputTextColour(editor_ink);
        const bool ink_changed = panel && editor->GetForegroundColour() != ink;
        if (ink_changed)
            editor->SetForegroundColour(ink);
        if (background_changed || ink_changed)
            editor->Refresh();
    }

    if (!themed) {
        render(dc);
        return;
    }

    if (!Slic3r::GUI::paint_settings_panel_background(dc, *this)) {
        dc.SetBackground(wxBrush(frame.backdrop));
        dc.Clear();
    }
    const bool inline_editor = editor && editor->IsShown() && !editor->HasFlag(wxTE_MULTILINE);
    const wxRect editor_rect = inline_editor ? editor->GetRect() : wxRect();
    if (!frame.draw(dc, wxRect(GetClientSize()), FromDIP(100), editor_rect, editor_bg))
        render(dc);
}

bool StaticBox::drawDisabledInputFrame(wxDC& dc, wxWindow& parent, const wxRect& box, const wxRect& editor_rect)
{
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    const bool process = Slic3r::GUI::in_process_parameter_list(&parent) ||
                         Slic3r::GUI::preset_parameter_surface(&parent);
    const InputFrame frame{dark, dark && process, GetParentBackgroundColor(&parent)};
    return frame.draw(dc, box, parent.FromDIP(100), editor_rect, frame.editor_background());
}

bool InputFrame::draw(wxDC& dc, const wxRect& box, int dpi_percent, const wxRect& editor_rect,
                      const wxColour& editor_bg) const
{
    const wxSize size = box.GetSize();
    const double u = dpi_percent / 100.0;
    if (size.x <= 2*u || size.y <= 2*u)
        return false;

    const bool inline_editor = !editor_rect.IsEmpty();
#ifdef __WXMSW__
    // On wxMSW, GetClientSize() and FromDIP() are already in physical pixels and
    // wxBitmap(wxImage, 32, scale) ignores scale, so offscreen raster scale must stay 1.0.
    const double content_scale = 1.0;
#else
    const double content_scale = std::max(1.0, dc.GetContentScaleFactor());
#endif
    const int scale_x100 = int(std::lround(content_scale * 100.0));
    const unsigned long flags =
        (dark ? 1u : 0u) |
        (dark_process ? 2u : 0u) |
        (light_preset_search ? 4u : 0u) |
        (enabled ? 8u : 0u) |
        (focused ? 16u : 0u) |
        (hovered ? 32u : 0u) |
        (pressed ? 64u : 0u) |
        (inline_editor ? 128u : 0u);
    const auto key = std::make_tuple(
        size.x, size.y, dpi_percent, scale_x100, flags,
        enabled ? 0u : static_cast<unsigned int>(backdrop.GetRGB()),
        inline_editor ? editor_rect.y : 0,
        inline_editor ? editor_rect.height : 0,
        inline_editor ? static_cast<unsigned int>(editor_bg.GetRGB()) : 0u);

    using InputFrameKey = decltype(key);
    static std::map<InputFrameKey, wxBitmap> frame_cache;
    auto found = frame_cache.find(key);
    if (found == frame_cache.end()) {
        const int pixel_w = std::max(1, int(std::lround(size.x * content_scale)));
        const int pixel_h = std::max(1, int(std::lround(size.y * content_scale)));
        wxImage image(pixel_w, pixel_h, true);
        if (image.IsOk()) {
            image.InitAlpha();
            std::memset(image.GetAlpha(), 0, size_t(pixel_w) * pixel_h);
            if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(image)}) {
                if (content_scale != 1.0)
                    gc->Scale(content_scale, content_scale);
                const double radius = 4*u;
                gc->SetPen(*wxTRANSPARENT_PEN);
                wxColour edge_top(dark ? "#151B22" : "#C5D1DC");
                wxColour edge_bottom(dark ? (dark_process ? "#4B5563" : "#45505D") : "#E4EBF2");
                if (!enabled) {
                    edge_top = surface_state(edge_top);
                    edge_bottom = surface_state(edge_bottom);
                } else if (pressed || focused) {
                    const wxColour brand("#1FCA63");
                    const double brand_opacity = ControlFeedback::field_border_alpha(dark, pressed, focused) / 255.0;
                    edge_top = blend_input_colour(edge_top, brand, brand_opacity);
                    edge_bottom = blend_input_colour(edge_bottom, brand, brand_opacity);
                }
                gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, 0, size.y, edge_top, edge_bottom));
                gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);
                const wxColour fill_top = surface_state(dark_process ? process_fill_top : wxColour(dark ? "#1C2229" : "#F8FAFC"));
                const wxColour fill_bottom = surface_state(dark_process ? process_fill_bottom : wxColour(dark ? "#262D36" : "#FFFFFF"));
                const double fill_height = size.y - 2*u;
                wxGraphicsGradientStops fill(fill_top, fill_bottom);
                const double editor_top = inline_editor ? std::clamp((editor_rect.y - u) / fill_height, 0.0, 1.0) : 1.0;
                const double editor_bottom = inline_editor ? std::clamp((editor_rect.y + editor_rect.height - u) / fill_height, 0.0, 1.0) : 0.0;
                if ((dark || enabled) && fill_height > 5*u) {
                    const wxColour shadow = dark ? *wxBLACK : light_preset_search ? wxColour("#687386") : wxColour(82, 107, 133);
                    const int shadow_alpha = dark ? (enabled ? 38 : 15) : light_preset_search ? 26 : 31;
                    const wxColour highlight = dark ? *wxWHITE : wxColour(82, 107, 133);
                    const int highlight_alpha = dark ? (enabled ? 13 : 5) : 3;
                    // Fold the inset shadow and bottom highlight into the fill gradient.
                    fill.SetStartColour(blend_input_colour(fill_top, shadow, shadow_alpha / 255.0));
                    for (int i = 1; i <= (dark ? 4 : 3); ++i) {
                        const double position = i*u / fill_height;
                        if (position >= editor_top)
                            break;
                        const wxColour base = blend_input_colour(fill_top, fill_bottom, position);
                        const double alpha = dark ? shadow_alpha * (1.0 - i / 4.0) : (shadow_alpha >> i);
                        fill.Add(blend_input_colour(base, shadow, alpha / 255.0), position);
                    }
                    const double highlight_start = 1.0 - u / fill_height;
                    if (highlight_start > editor_bottom)
                        fill.Add(blend_input_colour(fill_top, fill_bottom, highlight_start), highlight_start);
                    fill.SetEndColour(blend_input_colour(fill_bottom, highlight, highlight_alpha / 255.0));
                }
                if (editor_top < editor_bottom) {
                    // Match the native editor's solid background across the unit label.
                    // Keep the inset shadow and highlight above and below the editor.
                    if (editor_top == 0.0)
                        fill.SetStartColour(editor_bg);
                    else
                        fill.Add(editor_bg, editor_top);
                    if (editor_bottom == 1.0)
                        fill.SetEndColour(editor_bg);
                    else
                        fill.Add(editor_bg, editor_bottom);
                }
                gc->SetBrush(gc->CreateLinearGradientBrush(0, u, 0, size.y - u, fill));
                gc->DrawRoundedRectangle(u, u, size.x - 2*u, fill_height, radius - u);
            }
            if (frame_cache.size() >= 64)
                frame_cache.clear();
            found = frame_cache.emplace(key, wxBitmap(image, 32, content_scale)).first;
        }
    }
    if (found == frame_cache.end() || !found->second.IsOk())
        return false;
    dc.DrawBitmap(found->second, box.x, box.y, true);
    return true;
}

void StaticBox::render(wxDC& dc)
{
    if (m_toolbar_feedback && Slic3r::GUI::paint_settings_panel_background(dc, *this))
        return;

#ifdef __WXMSW__
    if (radius == 0) {
        doRender(dc);
        return;
    }

	wxSize size = GetSize();
    if (size.x <= 0 || size.y <= 0)
        return;
    wxMemoryDC memdc(&dc);
    if (!memdc.IsOk()) {
        doRender(dc);
        return;
    }
    wxBitmap bmp(size.x, size.y);
    memdc.SelectObject(bmp);
    //memdc.Blit({0, 0}, size, &dc, {0, 0});
    memdc.SetBackground(wxBrush(Slic3r::GUI::settings_panel_background(this, GetBackgroundColour())));
    memdc.Clear();
    {
        wxGCDC dc2(memdc);
        doRender(dc2);
    }

    memdc.SelectObject(wxNullBitmap);
	dc.DrawBitmap(bmp, 0, 0);
#else
    doRender(dc);
#endif
}

void StaticBox::doRender(wxDC& dc)
{
    wxSize size = GetSize();
    int states = state_handler.states();
    if (m_toolbar_feedback) {
        // StateColor also treats focus as hover for the legacy green border.
        states &= ~(StateColor::Hovered | StateColor::Pressed | StateColor::Focused);
    }
    if (auto* dropdown = dynamic_cast<ComboBox*>(this); dropdown && !dropdown->is_drop_down())
        states &= ~StateColor::Focused;
    if (background_color2.count() == 0) {
        if ((border_width && border_color.count() > 0) || background_color.count() > 0) {
            wxRect rc(0, 0, size.x - border_width*2, size.y - border_width*2);
            if (border_width && border_color.count() > 0) {
                if (dc.GetContentScaleFactor() == 1.0) {
                    int d  = floor(border_width / 2.0);
                    int d2 = floor(border_width - 1);
                    rc.x += d;
                    rc.width -= d2;
                    rc.y += d;
                    rc.height -= d2;
                } else {
                    int d  = 1;
                    rc.x += d;
                    rc.width -= d;
                    rc.y += d;
                    rc.height -= d;
                }
                dc.SetPen(wxPen(border_color.colorForStates(states), border_width));
            } else {
                dc.SetPen(wxPen(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(states))));
            }
            if (background_color.count() > 0)
                dc.SetBrush(wxBrush(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(states))));
            else
                dc.SetBrush(wxBrush(Slic3r::GUI::settings_panel_background(this, GetBackgroundColour())));

            // 绘制圆角矩形
            if (cornerFlags == 0xF) { // 所有角都是圆角
                rc.width += border_width * 2;
                rc.height += border_width * 2;
                dc.DrawRoundedRectangle(rc, radius - border_width);
            } else {
                int r = radius - border_width;
                dc.SetBrush(*wxTRANSPARENT_BRUSH);
                // 左上角
                if (cornerFlags & 0x1) {
                    dc.DrawArc(rc.x + r, rc.y, rc.x, rc.y + r, rc.x + r, rc.y + r);
                }

                // 左边
                dc.DrawLine(rc.x, rc.y + r * (cornerFlags & 0x1), rc.x, rc.y + rc.height - r * ((cornerFlags & 0x2) ? 1 : 0));

                // 左下角
                if (cornerFlags & 0x2) {
                    dc.DrawArc(rc.x, rc.y + rc.height - r, rc.x + r, rc.y + rc.height,
                               rc.x + r,
                               rc.y + rc.height - r);
                }

                // 下边
                dc.DrawLine(rc.x + r * ((cornerFlags & 0x2) ? 1 : 0), rc.y + rc.height,
                            rc.x + rc.width - r * ((cornerFlags & 0x4) ? 1 : 0),
                            rc.y + rc.height);

                // 右下角
                 if (cornerFlags & 0x4) {
                     dc.DrawArc(rc.x + rc.width - r, rc.y + rc.height, rc.x + rc.width, rc.y + rc.height - r, rc.x + rc.width - r,
                                rc.y + rc.height - r);
                 }
                 
                 // 右边
                 dc.DrawLine(rc.x + rc.width, rc.y + rc.height - r * ((cornerFlags & 0x4) ? 1 : 0), rc.x + rc.width,
                             rc.y + r * ((cornerFlags & 0x8) ? 1 : 0));

                 // 右上角
                 if (cornerFlags & 0x8) {
                     dc.DrawArc(rc.x + rc.width, rc.y + r, rc.x + rc.width - r, rc.y, rc.x + rc.width - r, rc.y + r);
                 }

                // 上边
                 dc.DrawLine(rc.x + rc.width - r * ((cornerFlags & 0x8) ? 1 : 0), rc.y, rc.x + r * ((cornerFlags & 0x1) ? 1 : 0), rc.y);
            }
        }
    }
    else {
        wxColor start = Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(states));
        wxColor stop = Slic3r::GUI::settings_panel_background(this, background_color2.colorForStates(states));
        int r = start.Red(), g = start.Green(), b = start.Blue();
        int dr = (int) stop.Red() - r, dg = (int) stop.Green() - g, db = (int) stop.Blue() - b;
        int lr = 0, lg = 0, lb = 0;
        for (int y = 0; y < size.y; ++y) {
            dc.SetPen(wxPen(wxColor(r, g, b)));
            dc.DrawLine(0, y, size.x, y);
            lr += dr; while (lr >= size.y) { ++r, lr -= size.y; } while (lr <= -size.y) { --r, lr += size.y; }
            lg += dg; while (lg >= size.y) { ++g, lg -= size.y; } while (lg <= -size.y) { --g, lg += size.y; }
            lb += db; while (lb >= size.y) { ++b, lb -= size.y; } while (lb <= -size.y) { --b, lb += size.y; }
        }
    }
}
