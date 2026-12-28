#include "BBLTopbar.hpp"
#include "Widgets/ControlAppearance.hpp"

#ifdef __WXGTK__
#include <gtk/gtk.h>
#endif
#include "wx/artprov.h"
#include "wx/aui/framemanager.h"
#include "wx/display.h"
#include "I18N.hpp"
#include "GUI_App.hpp"
#include "CxAgentEndpointPolicy.hpp"
#include "GUI.hpp"
#include "GUI_Colors.hpp"
#include "wxExtensions.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "WebViewDialog.hpp"
#include "PartPlate.hpp"

#include <boost/log/trivial.hpp>
#include <boost/log/core.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <algorithm>
#include <functional>
#include <memory>
#include <cmath>
#include <chrono>
#include <wx/timer.h>
#include <vector>
#include <wx/graphics.h>
#include <memory>
#include <cctype>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <wx/dcgraph.h>
#include <wx/utils.h>
#include "Notebook.hpp"
#include "libslic3r/common_header/common_header.h"
#include "AnalyticsDataUploadManager.hpp"
#include "simple/MCPChatPanel.hpp"
#include "Widgets/PopupWindow.hpp"
#include "Widgets/PopupListStyle.hpp"
#include "Widgets/CommandMenuPopup.hpp"
#include <wx/weakref.h>
#include "slic3r/Utils/Http.hpp"
#include <wx/dcbuffer.h>
#include <wx/mstream.h>
#include <atomic>

// The action SVGs include different amounts of padding. Keep the visible
// artwork close to 16 DIP inside each 24 DIP control.
constexpr int TOPBAR_CONTROL_SIZE_DIP = 24;
constexpr int TOPBAR_ICON_SIZE = 16;
constexpr int TOPBAR_ACTION_ICON_SIZE = TOPBAR_CONTROL_SIZE_DIP;
constexpr int TOPBAR_ROUND_ICON_SIZE = 22;
constexpr int TOPBAR_UPLOAD_ICON_SIZE = 20;
constexpr int TOPBAR_LOGO_SIZE = 20;
constexpr int TOPBAR_SEPARATOR_HEIGHT = 20;

#if defined(__WIN32__) || defined(__WXGTK__)
#define BBL_TOPBAR_HAS_WINDOW_BUTTONS 1
#endif

#define TOPBAR_TITLE_RIGHT_PADDING 8

static long HOME_BTN_CODE_CHECKED = 12124;
static long HOME_BTN_CODE_UNCHECKED = 12125;
#ifndef CXAGENT_PROD_API_BASE_URL
#define CXAGENT_PROD_API_BASE_URL "https://cxagent.crealitycloud.cn"
#endif
#ifndef CXAGENT_DEV_API_BASE_URL
#define CXAGENT_DEV_API_BASE_URL "https://cxagent-dev.crealitycloud.cn"
#endif
static const char* CXAGENT_PROD_API_BASE = CXAGENT_PROD_API_BASE_URL;
static const char* CXAGENT_DEV_API_BASE = CXAGENT_DEV_API_BASE_URL;
static const char* CXAGENT_API_BASE_BEFORE_DEV_KEY = "cxagent_api_base_before_dev";

using namespace Slic3r;
using Slic3r::GUI::LightTheme;

#ifdef __WXGTK__
static bool topbar_is_wayland_session()
{
    const char* gdk_backend     = ::getenv("GDK_BACKEND");
    const char* wayland_display = ::getenv("WAYLAND_DISPLAY");
    const char* session_type    = ::getenv("XDG_SESSION_TYPE");
    return (gdk_backend != nullptr && ::strstr(gdk_backend, "wayland") != nullptr) ||
        ((gdk_backend == nullptr || *gdk_backend == '\0') &&
         ((wayland_display && *wayland_display) ||
          (session_type && ::strcmp(session_type, "wayland") == 0)));
}
#endif

#if defined(__WIN32__)
static bool topbar_should_draw_window_buttons() { return true; }
#elif defined(__WXGTK__)
static bool topbar_should_draw_window_buttons() { return topbar_is_wayland_session(); }
#endif

#ifdef __WXGTK__
// GNOME (libadwaita) style window controls. On Wayland the top bar draws its own minimize, maximize and
// close buttons; with the Windows-like icons and the green hover frame they were the one part of the
// window that did not look like any other GNOME app. They are now drawn like libadwaita's: a 24 px circle
// filled with the text colour at 10% (15% hovered, 30% pressed) and a symbolic glyph, and the buttons
// shown are the ones GNOME's button layout lists, in its order.

// The window control tools that GNOME's "gtk-decoration-layout" (Settings > Windows > Titlebar Buttons,
// org.gnome.desktop.wm.preferences button-layout) asks for, in its order. GTK reads it through the
// settings portal, so this also works inside the Flatpak.
static std::vector<int> gnome_window_control_ids(int minimize_id, int maximize_id, int close_id)
{
    gchar* layout = nullptr;
    if (GtkSettings* settings = gtk_settings_get_default())
        g_object_get(settings, "gtk-decoration-layout", &layout, nullptr);
    const std::string text = layout != nullptr ? layout : "menu:minimize,maximize,close";
    g_free(layout);

    std::vector<int> ids;
    std::string      token;
    auto flush = [&]() {
        const int id = token == "minimize" ? minimize_id : token == "maximize" ? maximize_id : token == "close" ? close_id : 0;
        if (id != 0 && std::find(ids.begin(), ids.end(), id) == ids.end())
            ids.push_back(id);
        token.clear();
    };
    for (const char c : text) {
        if (c == ',' || c == ':')
            flush();
        else if (!std::isspace(static_cast<unsigned char>(c)))
            token += c;
    }
    flush();
    if (ids.empty())
        ids.push_back(close_id); // a window always keeps a way to close it
    return ids;
}

// The tools only reserve room for the 24 px circle plus the gap libadwaita leaves between controls; the art
// provider draws the button itself.
static wxSize gnome_window_control_size(wxWindow* wnd)
{
    return wnd->FromDIP(wxSize(32, 24));
}

static wxBitmap gnome_window_control_placeholder(wxWindow* wnd)
{
    const wxSize size = gnome_window_control_size(wnd);
    wxImage image(size);
    image.InitAlpha();
    std::memset(image.GetAlpha(), 0, size_t(size.x) * size_t(size.y));
    return wxBitmap(image);
}

// Draws one window control in `rect`. `kind` is 'n' (minimize), 'x' (maximize), 'r' (restore) or 'c' (close).
static void draw_gnome_window_control(wxDC& dc, wxWindow* wnd, const wxRect& rect, char kind, int state)
{
    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
    if (!gc)
        return;
    gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

    // libadwaita: window_fg_color is #ffffff in dark mode and rgba(0, 0, 6, 0.8) in light mode.
    const bool          dark = Slic3r::GUI::wxGetApp().dark_mode();
    const unsigned char red  = dark ? 255 : 0;
    const unsigned char blue = dark ? 255 : 6;
    int                 fill = 26; // 10%
    if (state & wxAUI_BUTTON_STATE_PRESSED)
        fill = 77; // 30%
    else if (state & wxAUI_BUTTON_STATE_HOVER)
        fill = 38; // 15%

    const double cx = rect.x + rect.width / 2.0;
    const double cy = rect.y + rect.height / 2.0;
    const double d  = wnd->FromDIP(24);
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->SetBrush(gc->CreateBrush(wxBrush(wxColour(red, red, blue, fill))));
    gc->DrawEllipse(cx - d / 2, cy - d / 2, d, d);

    // The glyph lives in a 16x16 box, like the symbolic icons.
    const double u  = wnd->FromDIP(16) / 16.0;
    const double ox = cx - 8 * u;
    const double oy = cy - 8 * u;
    auto X = [&](double v) { return ox + v * u; };
    auto Y = [&](double v) { return oy + v * u; };
    gc->SetBrush(*wxTRANSPARENT_BRUSH);
    gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(wxColour(red, red, blue, dark ? 255 : 204))
                                 .Width(1.5 * u)
                                 .Cap(wxCAP_ROUND)
                                 .Join(wxJOIN_ROUND)));

    wxGraphicsPath path = gc->CreatePath();
    switch (kind) {
    case 'n': // minimize
        path.MoveToPoint(X(4.5), cy);
        path.AddLineToPoint(X(11.5), cy);
        break;
    case 'x': // maximize: a square
        path.AddRoundedRectangle(X(4.5), Y(4.5), 7 * u, 7 * u, 1 * u);
        break;
    case 'r': // restore: a smaller square with another one behind it
        path.AddRoundedRectangle(X(4.5), Y(6.5), 5 * u, 5 * u, 1 * u);
        path.MoveToPoint(X(6.5), Y(6.5));
        path.AddLineToPoint(X(6.5), Y(4.5));
        path.AddLineToPoint(X(11.5), Y(4.5));
        path.AddLineToPoint(X(11.5), Y(9.5));
        path.AddLineToPoint(X(9.5), Y(9.5));
        break;
    default: // close: a cross
        path.MoveToPoint(X(5), Y(5));
        path.AddLineToPoint(X(11), Y(11));
        path.MoveToPoint(X(11), Y(5));
        path.AddLineToPoint(X(5), Y(11));
        break;
    }
    gc->StrokePath(path);
}
#endif

#ifdef __WXGTK__
static bool begin_wayland_frame_move(wxFrame* frame, wxMouseEvent& event)
{
    if (!topbar_is_wayland_session() || frame == nullptr || frame->GetHandle() == nullptr)
        return false;

    GtkWidget* widget = GTK_WIDGET(frame->GetHandle());
    GtkWidget* toplevel = gtk_widget_get_toplevel(widget);
    if (!GTK_IS_WINDOW(toplevel))
        return false;

    const wxPoint mouse_pos = ::wxGetMousePosition();
    gtk_window_begin_move_drag(GTK_WINDOW(toplevel), 1, mouse_pos.x, mouse_pos.y,
                               static_cast<guint32>(event.GetTimestamp()));
    return true;
}
#endif

namespace {
constexpr int TOPBAR_HOME_SLOT_DIP = 59;
// Preserve the spacing between icon centres as their hit targets grow.
constexpr int TOPBAR_ACTION_GAP_DIP = 36 - TOPBAR_CONTROL_SIZE_DIP;
constexpr int TOPBAR_GROUP_GAP_DIP = 26 - TOPBAR_CONTROL_SIZE_DIP / 2;
constexpr int TOPBAR_FILE_PADDING_DIP = 6;
constexpr int TOPBAR_FILE_ICON_SIZE_DIP = 20;
constexpr int TOPBAR_TITLE_GAP_DIP = 8;
constexpr int NAVIGATION_ICON_SIZE_DIP = 22;
constexpr int NAVIGATION_STAR_SIZE_DIP = 16;
constexpr int NAVIGATION_BUTTON_MIN_WIDTH_DIP = 100;
constexpr int COMPACT_BUTTON_MIN_WIDTH_DIP = 64;
constexpr int COMPACT_MIN_GAP_DIP = 4;
constexpr int NAVIGATION_BUTTON_RADIUS_DIP = 8;
constexpr int TOPBAR_HOME_WIDTH_DIP = 40;
constexpr int TOPBAR_HOME_HEIGHT_DIP = TOPBAR_NAVIGATION_HEIGHT_DIP;

wxFont topbar_label_font(const wxFont& base, wxWindow* wnd, int height_dip);

wxBitmap upload_action_bitmap(wxWindow* window, bool disabled = false)
{
    const wxBitmap original = create_scaled_bitmap(disabled ? "topbar_action_upload_disabled" : "topbar_action_upload",
                                                     window, TOPBAR_UPLOAD_ICON_SIZE);
    if (wxGetApp().dark_mode() || !original.IsOk())
        return original;
    wxImage image = original.ConvertToImage();
    if (!image.IsOk())
        return original;
    // The disabled SVG already applies 40% opacity.
    const wxColour color("#414550");
    unsigned char* pixels = image.GetData();
    const size_t size = static_cast<size_t>(image.GetWidth()) * image.GetHeight() * 3;
    for (size_t i = 0; i < size; i += 3) {
        pixels[i] = color.Red();
        pixels[i + 1] = color.Green();
        pixels[i + 2] = color.Blue();
    }
    wxBitmap result(image);
    result.SetScaleFactor(original.GetScaleFactor());
    return result;
}

wxColour toolbar_separator_colour()
{
    return wxGetApp().dark_mode() ? wxColour(55, 55, 57) : wxColour(225, 228, 233);
}

// Keep the one-pixel edge outside the toolbar's item painting. A native child
// moves with its parent and requires neither a floating window nor a resize timer.
void add_toolbar_edge(wxWindow* parent, bool vertical, int vertical_boundary_dip = -1)
{
    auto* edge = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    edge->SetBackgroundStyle(wxBG_STYLE_PAINT);
    edge->SetBackgroundColour(toolbar_separator_colour());
    edge->Bind(wxEVT_PAINT, [edge](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(edge);
        dc.SetBackground(wxBrush(toolbar_separator_colour()));
        dc.Clear();
    });
    edge->Bind(wxEVT_SYS_COLOUR_CHANGED, [edge](wxSysColourChangedEvent& event) {
        edge->SetBackgroundColour(toolbar_separator_colour());
        edge->Refresh();
        event.Skip();
    });
    const auto position = [parent, edge, vertical, vertical_boundary_dip]() {
        if (parent->IsBeingDeleted()) return;
        const wxSize size = parent->GetClientSize();
        if (vertical) {
            const int boundary = vertical_boundary_dip >= 0 ? parent->FromDIP(vertical_boundary_dip) : size.x;
            edge->SetSize(std::max(0, std::min(size.x, boundary) - 1), 0, 1, std::max(0, size.y));
        } else {
            edge->SetSize(0, std::max(0, size.y - 1), std::max(0, size.x), 1);
        }
        edge->Raise();
    };
    parent->Bind(wxEVT_SIZE, [position](wxSizeEvent& event) {
        position();
        event.Skip();
    });
    position();
}

wxColour title_bar_base_colour(bool dark)
{
    return dark ? wxColour("#20242A") : wxColour("#F4F5F9");
}

void draw_topbar_background(wxDC& dc, const wxRect& rect, bool dark)
{
    const wxColour base = title_bar_base_colour(dark);
    if (!dark) {
        dc.GradientFillLinear(rect, *wxWHITE, base, wxSOUTH);
        return;
    }

    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(base));
    dc.DrawRectangle(rect);
}

void draw_navigation_button_highlight(wxDC& dc, const wxRect& rect, int radius,
                                      bool dark, bool selected, bool pressed = false)
{
    if (rect.width < 2 || rect.height < 2)
        return;

    const wxColour base = title_bar_base_colour(dark);
    const wxColour overlay = pressed ? wxColour("#1FCA63") : (dark ? *wxWHITE : *wxBLACK);
    const double opacity = pressed ? (dark ? 0.14 : 0.10) : (dark ? 0.06 : 0.04);
    const auto blend = [opacity](int background, int foreground) {
        return int(std::lround(background * (1.0 - opacity) + foreground * opacity));
    };
    const wxColour hover_colour(blend(base.Red(), overlay.Red()), blend(base.Green(), overlay.Green()), blend(base.Blue(), overlay.Blue()));
    if (!selected) {
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(hover_colour));
        dc.DrawRoundedRectangle(rect, radius);
        return;
    }

    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
    if (!gc) {
        dc.SetPen(wxPen(wxColour("#1FCA63")));
        dc.SetBrush(wxBrush(hover_colour));
        dc.DrawRoundedRectangle(rect, radius);
        return;
    }

    wxGraphicsGradientStops fill_stops(wxColour(0x3F, 0xE5, 0x81, 51),
        dark ? wxColour(0x20, 0xAE, 0x58, 51) : wxColour(0x1F, 0xCA, 0x63, 51));
    fill_stops.Add(dark ? wxColour(0x1F, 0xCA, 0x63, 51) : wxColour(0x8C, 0xEA, 0xB1, 51), 0.5f);

    const wxColour brand("#1FCA63");
    wxGraphicsGradientStops border_stops(brand, dark ? wxColour("#1B6E3C") : brand);
    border_stops.Add(dark ? wxColour(0x21, 0x98, 0x50, 0) : wxColour(0x1F, 0xCA, 0x63, 0), 1.0f / 3.0f);
    border_stops.Add(dark ? wxColour(0x1C, 0x79, 0x41, 0) : wxColour(0x1F, 0xCA, 0x63, 0), 2.0f / 3.0f);
    wxGraphicsPenInfo border(brand, 1.0);
    // Project onto the diagonal in normalized button coordinates: both
    // off-diagonal corners land at the transparent middle stop.
    const double w = rect.width, h = rect.height;
    const double factor = 2.0 * w * h / (w * w + h * h);
    const double end_x = factor * h, end_y = factor * w;
    gc->Translate(rect.x, rect.y);
    border.LinearGradient(0, 0, end_x, end_y, border_stops);
    gc->SetPen(gc->CreatePen(border));
    gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, end_x, end_y, fill_stops));
    // Keep the one-pixel stroke inside the button bounds.
    gc->DrawRoundedRectangle(0.5, 0.5, rect.width - 1, rect.height - 1, radius - 0.5);
}

// A one-item menu keeps the library reachable when its full tab no longer fits.
class FilamentMenuPopup final : public PopupWindow
{
public:
    FilamentMenuPopup(wxWindow* anchor, std::function<void()> select)
        : PopupWindow(anchor, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS), m_select(std::move(select))
    {
        m_label = _L("Filament Library");
        if (m_label == "Filament Library")
            m_label = _L("Filaments");
        SetName(m_label);
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
#ifdef __WXMSW__
        m_layered = PopupListStyle::EnableRoundedPopup(*this, true);
#endif
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            if (m_layered) {
                wxPaintDC dc(this);
                return;
            }
            wxAutoBufferedPaintDC dc(this);
            Render(dc, false);
        });
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent&) { m_hovered = true; Repaint(); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) { m_hovered = false; Repaint(); });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
            m_pressed = GetClientRect().Contains(event.GetPosition());
            Repaint();
        });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
            if (m_pressed && GetClientRect().Contains(event.GetPosition()))
                Select();
            m_pressed = false;
        });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
            switch (event.GetKeyCode()) {
            case WXK_ESCAPE: Dismiss(); break;
            case WXK_UP: case WXK_DOWN: m_hovered = true; Repaint(); break;
            case WXK_RETURN: case WXK_NUMPAD_ENTER: case WXK_SPACE: Select(); break;
            default: event.Skip(); break;
            }
        });
    }

    void Open()
    {
        auto* anchor = GetParent();
        m_hovered = m_pressed = false;
        SetFont(topbar_label_font(Label::Body_14, anchor, 14));
        const int gap = anchor->FromDIP(4);
        const wxSize size(std::max(anchor->FromDIP(100), GetTextExtent(m_label).x + anchor->FromDIP(16)),
                          anchor->FromDIP(32));
        const wxRect rect = anchor->GetScreenRect();
        const wxPoint origin(rect.x - gap, rect.y);
        // Position() adds both offsets to the anchor's top-left corner.
        const wxSize offset(0, rect.height + gap);
        SetSize(size);
        Position(origin, offset);
        if (!m_layered)
            PopupListStyle::Shape(*this, Radius());
        Popup(this);
        // Native popup creation can change the monitor DPI on first show.
        SetSize(size);
        Position(origin, offset);
        if (!m_layered)
            PopupListStyle::Shape(*this, Radius());
        Repaint();
    }

private:
    int Radius() const { return GetParent()->FromDIP(PopupListStyle::frame_radius); }

    void Render(wxDC& dc, bool composite_corners)
    {
        const bool dark = wxGetApp().dark_mode();
        const wxColour fill = dark ? wxColour("#20242A") : wxColour("#FBFBFD");
        const wxColour border = dark ? wxColour("#3B434E") : wxColour("#C5D1DC");
        PopupListStyle::PaintFrame(dc, *this, *GetParent(), Radius(), fill, border, composite_corners);
        if (m_hovered)
            PopupListStyle::PaintRow(dc, *GetParent(), GetClientRect().Deflate(FromDIP(2)),
                                     PopupListStyle::HoverColour(m_pressed));
        dc.SetFont(GetFont());
        dc.SetTextForeground(dark ? wxColour("#EEEEEE") : PopupListStyle::TextColour());
        dc.DrawLabel(m_label, GetClientRect(), wxALIGN_CENTER);
    }

    void Repaint()
    {
#ifdef __WXMSW__
        if (m_layered) {
            if (PopupListStyle::PresentRoundedPopup(*this, Radius(), [this](wxDC& dc) { Render(dc, true); }))
                return;
            m_layered = false;
            PopupListStyle::EnableRoundedPopup(*this, false);
            PopupListStyle::Shape(*this, Radius());
        }
#endif
        Refresh(false);
    }

    void Select()
    {
        Dismiss();
        if (GetParent()->IsEnabled())
            m_select();
    }

    wxString m_label;
    std::function<void()> m_select;
    bool m_layered{false};
    bool m_hovered{false};
    bool m_pressed{false};
};

void draw_filament_chevrons(wxDC& dc, const wxSize& size, const wxColour& colour)
{
    const double scale = double(size.y) / TOPBAR_FILAMENT_MENU_SIZE_DIP;
    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
    if (!gc) {
        dc.DrawLabel(wxString::FromUTF8("\xc2\xbb"), wxRect(wxPoint(), size), wxALIGN_CENTER);
        return;
    }
    gc->Translate(size.x * 0.5, size.y * 0.5);
    gc->Scale(scale, scale);
    gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(colour, 1.4).Cap(wxCAP_ROUND).Join(wxJOIN_ROUND)));
    auto path = gc->CreatePath();
    for (double x : {-4.0, 0.5}) {
        path.MoveToPoint(x, -3.5);
        path.AddLineToPoint(x + 3.5, 0.0);
        path.AddLineToPoint(x, 3.5);
    }
    gc->StrokePath(path);
}

bool topbar_drag_threshold_reached(wxWindow* frame, const wxPoint& delta)
{
    return std::abs(delta.x) >= wxMax(1, wxSystemSettings::GetMetric(wxSYS_DRAG_X, frame)) ||
           std::abs(delta.y) >= wxMax(1, wxSystemSettings::GetMetric(wxSYS_DRAG_Y, frame));
}

// Keep Button's keyboard handling for the page navigation.
class NavigationButton : public Button
{
public:
    NavigationButton(wxWindow* parent, const wxString& text, const std::string& icon, int id)
        : Button(parent, text, "", wxBORDER_NONE, 0, id), m_icon(this, icon, NAVIGATION_ICON_SIZE_DIP),
          m_active_svg(this, icon + "_active", NAVIGATION_ICON_SIZE_DIP),
          m_disabled_svg(this, icon, NAVIGATION_ICON_SIZE_DIP, true)
    {
        SetToolTip(text);
        SetName(text);
        SetBorderWidth(0);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) {
            m_hovered = true;
            m_hover_suppressed = false;
            Refresh();
            event.Skip();
        });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
            m_hovered = false;
            Refresh();
            event.Skip();
        });
        // Keyboard activation also uses Button's press and release events.
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) { Refresh(false); event.Skip(); });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) { Refresh(false); event.Skip(); });
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& event) { Refresh(false); event.Skip(); });
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            const bool dark = wxGetApp().dark_mode();
            const wxSize size = GetClientSize();
            // Sample the same vertical gradient as the toolbar and the gaps between tabs.
            const auto* tabs = GetParent();
            const int top = tabs->GetPosition().y + GetPosition().y;
            draw_topbar_background(dc, wxRect(0, -top, size.x, tabs->GetParent()->GetClientSize().y), dark);

            const bool enabled = enabled_for_paint(*this);
            const bool hovered = IsEnabled() && m_hovered && !m_hover_suppressed;
            const bool selected = enabled && m_active;
            const bool pressed = enabled && HasCapture() && (m_hovered || !wxGetMouseState().LeftIsDown());
            if (selected || hovered || pressed || (m_menu && m_menu->IsShown())) {
                draw_navigation_button_highlight(dc, GetClientRect(), FromDIP(NAVIGATION_BUTTON_RADIUS_DIP),
                                                 dark, selected && !pressed, pressed);
            }
            dc.SetFont(GetFont());
            const wxColour text_color = dark
                ? (!enabled ? wxColour("#777777") : selected ? wxColour("#15C059") : wxColour("#EEEEEE"))
                : LightTheme::color(!enabled ? LightTheme::Role::TextDisabled :
                    selected ? LightTheme::Role::Brand : LightTheme::Role::TextPrimary);
            dc.SetTextForeground(text_color);
            if (m_filament_menu) {
                draw_filament_chevrons(dc, size, text_color);
                return;
            }

            const wxSize text_size = m_icons_only ? wxSize(0, 0) : dc.GetTextExtent(GetLabel());
            const int icon_span = IconSpan();
            const int x = (size.x - icon_span - text_size.x) / 2;
            if (icon_span > 0) {
                const wxBitmap& bitmap = !enabled ? m_disabled_svg.bmp() : (selected ? m_active_svg.bmp() : m_icon.bmp());
                // The main sparkle sits below the SVG centre. Align it with the adjacent glyphs.
                const int y = (size.y - m_icon.GetBmpHeight()) / 2 - (m_icons_only ? 0 : FromDIP(1));
                if (bitmap.IsOk())
                    dc.DrawBitmap(bitmap, x, y, true);
            }
            if (!m_icons_only)
                dc.DrawText(GetLabel(), x + icon_span, (size.y - text_size.y) / 2);
        });
    }

    void SetLayout(TopbarLayout layout, int compact_width)
    {
        CloseMenu();
        const bool menu = GetId() == MainFrame::tpFilamentMgr && topbar_filament_menu(layout);
        if (m_filament_menu != menu) {
            m_filament_menu = menu;
            if (menu)
                UnsetToolTip();
            else
                SetToolTip(GetLabel());
        }
        m_icons_only = layout == TopbarLayout::Overflow;
        const int icon_size = !m_icons_only && GetId() == MainFrame::tpAICreation ? NAVIGATION_STAR_SIZE_DIP : NAVIGATION_ICON_SIZE_DIP;
        if (m_icon.px_cnt() != icon_size) {
            m_icon = ScalableBitmap(this, m_icon.name(), icon_size);
            m_active_svg = ScalableBitmap(this, m_active_svg.name(), icon_size);
            m_disabled_svg = ScalableBitmap(this, m_icon.name(), icon_size, true);
        }
        int width;
        if (m_filament_menu)
            width = FromDIP(TOPBAR_FILAMENT_MENU_SIZE_DIP);
        else if (m_icons_only)
            width = FromDIP(36);
        else {
            const int content_width = IconSpan() + GetTextExtent(GetLabel()).x;
            width = layout == TopbarLayout::Compact
                ? std::max(compact_width, content_width + FromDIP(8))
                : std::max(FromDIP(NAVIGATION_BUTTON_MIN_WIDTH_DIP), content_width + FromDIP(24));
        }
        wxWindow::SetMinSize(wxSize(width, FromDIP(TOPBAR_NAVIGATION_HEIGHT_DIP)));
        Refresh(false);
    }

    void ActivateLibrary(const std::function<void()>& select)
    {
        if (!m_filament_menu) {
            select();
            return;
        }
        if (!m_menu) {
            m_menu = new FilamentMenuPopup(this, select);
            m_menu->Bind(wxEVT_SHOW, [this](wxShowEvent& event) { Refresh(false); event.Skip(); });
        }
        if (m_menu->IsShown())
            m_menu->Dismiss();
        else
            m_menu->Open();
    }

    void CloseMenu()
    {
        if (m_menu && m_menu->IsShown())
            m_menu->Dismiss();
    }

    void SetActive(bool active)
    {
        m_active = active;
        SetSelected(active);
        Refresh();
    }

    void SuppressHoverUntilReenter()
    {
        m_hover_suppressed = true;
        Refresh();
    }

    void RescaleNavigation()
    {
        SetFont(Label::Head_14);
        m_icon.msw_rescale();
        m_active_svg.msw_rescale();
        m_disabled_svg.msw_rescale();
        Refresh();
    }

private:
    int IconSpan() const
    {
        if (!m_icon.bmp().IsOk())
            return 0;
        if (m_icons_only)
            return m_icon.GetBmpWidth();
        return GetId() == MainFrame::tpAICreation ? m_icon.GetBmpWidth() + FromDIP(4) : 0;
    }

    ScalableBitmap m_icon;
    ScalableBitmap m_active_svg, m_disabled_svg;
    FilamentMenuPopup* m_menu{nullptr};
    bool m_filament_menu{false};
    bool m_icons_only{false};
    bool m_active{false};
    bool m_hovered{false};
    bool m_hover_suppressed{false};
};
} // namespace

class ButtonsCtrl : public wxControl
{
public:
    // BBS
    explicit ButtonsCtrl(BBLTopbar* parent);
    ~ButtonsCtrl() {}

    void SetSelection(int sel);
    void SuppressHoverUntilReenter(int index);
    int GetSelection();
    bool InsertPage(int n, const wxString& text, bool bSelect = false, const std::string& bmp_name = "", const std::string& inactive_bmp_name = "");
    void RefreshColor();
    void SetLayout(TopbarLayout layout, int extra_per_tab);
    int CompactExtra(int spare) const;
    int GetExtraPerTab() const { return m_extra_per_tab; }
    void SetDevMode(bool dev_mode);
    bool IsDevMode() const { return m_dev_mode; }
private:
    void ApplyButtonStyle(int index, bool selected);
    void PostPageSelection(int id);

    BBLTopbar*       m_event_target;
    wxBoxSizer*      m_sizer;
    std::map<int, NavigationButton*> m_mapPageButtons;
    int                  m_selection{-1};
    std::vector<int>     m_button_order;
    int                  m_extra_per_tab{0};
    bool                 m_dev_mode{false};
    int                  m_last_enabled{-1};
    // ModeSizer*                      m_mode_sizer {nullptr};
};

namespace {

bool cxagent_hidden_switch_enabled()
{
    return !boost::iequals(std::string(PROJECT_VERSION_EXTRA), "Release");
}

bool cxagent_config_is_dev()
{
    auto* cfg = Slic3r::GUI::wxGetApp().app_config;
    return cfg && cfg->get("cxagent_api_base") == CXAGENT_DEV_API_BASE;
}

std::string cxagent_config_api_base()
{
    auto* cfg = Slic3r::GUI::wxGetApp().app_config;
    return cfg ? cfg->get("cxagent_api_base") : std::string();
}

std::string cxagent_restore_api_base()
{
    auto* cfg = Slic3r::GUI::wxGetApp().app_config;
    if (!cfg)
        return CXAGENT_PROD_API_BASE;

    const std::string saved_api_base = cfg->get(CXAGENT_API_BASE_BEFORE_DEV_KEY);
    return Slic3r::GUI::cxagent_api_base_for_region(
        saved_api_base.empty() ? CXAGENT_PROD_API_BASE : saved_api_base,
        cfg->get("region"));
}

void set_cxagent_config_api_base(const std::string& api_base, bool clear_saved_api_base = false)
{
    auto* cfg = Slic3r::GUI::wxGetApp().app_config;
    if (!cfg)
        return;

    cfg->set("cxagent_api_base", api_base);
    if (clear_saved_api_base) {
        cfg->erase("app", CXAGENT_API_BASE_BEFORE_DEV_KEY);
        cfg->set_dirty();
    }
    cfg->save();
}

void set_active_cxagent_api_base(const std::string& api_base, bool clear_saved_api_base = false)
{
    if (auto* panel = Slic3r::GUI::GetActiveAIChatPanel())
        panel->SetCxAgentApiBaseAndReload(api_base);
    else
        set_cxagent_config_api_base(api_base);

    if (clear_saved_api_base) {
        if (auto* cfg = Slic3r::GUI::wxGetApp().app_config) {
            cfg->erase("app", CXAGENT_API_BASE_BEFORE_DEV_KEY);
            cfg->set_dirty();
            cfg->save();
        }
    }
}

void save_cxagent_api_base_before_dev()
{
    auto* cfg = Slic3r::GUI::wxGetApp().app_config;
    if (!cfg || cfg->has(CXAGENT_API_BASE_BEFORE_DEV_KEY))
        return;

    std::string api_base = cxagent_config_api_base();
    if (api_base.empty())
        api_base = CXAGENT_PROD_API_BASE;
    if (api_base != CXAGENT_DEV_API_BASE) {
        cfg->set(CXAGENT_API_BASE_BEFORE_DEV_KEY, api_base);
        cfg->save();
    }
}

} // namespace

wxDECLARE_EVENT(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED, wxCommandEvent);

ButtonsCtrl::ButtonsCtrl(BBLTopbar* parent)
    : wxControl(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxTAB_TRAVERSAL | wxCLIP_CHILDREN),
      m_event_target(parent)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        const bool dark = wxGetApp().dark_mode();
        draw_topbar_background(dc, wxRect(0, -GetPosition().y, GetClientSize().x, GetParent()->GetClientSize().y), dark);
    });
    m_sizer = new wxBoxSizer(wxHORIZONTAL);
    SetSizer(m_sizer);
    Bind(wxEVT_MOVE, [this](wxMoveEvent& event) {
        const auto it = m_mapPageButtons.find(MainFrame::tpFilamentMgr);
        if (it != m_mapPageButtons.end())
            it->second->CloseMenu();
        event.Skip();
    });
    Bind(wxEVT_SYS_COLOUR_CHANGED, [this](wxSysColourChangedEvent&) { RefreshColor(); });
    Bind(wxEVT_IDLE, [this](wxIdleEvent& event) {
        // Refresh only for actual changes to the navigation controls.
        const int enabled = enabled_for_paint(*this) ? 1 : 0;
        if (m_last_enabled != enabled) {
            m_last_enabled = enabled;
            for (const auto& entry : m_mapPageButtons)
                entry.second->Refresh();
        }
        event.Skip();
    });
}
int ButtonsCtrl::GetSelection() { return m_selection; }
void ButtonsCtrl::ApplyButtonStyle(int index, bool selected)
{
    const auto it = m_mapPageButtons.find(index);
    if (it != m_mapPageButtons.end())
        it->second->SetActive(selected);
}

void ButtonsCtrl::SetDevMode(bool dev_mode)
{
    m_dev_mode = dev_mode;
    ApplyButtonStyle(MainFrame::tp3DEditor, m_selection == MainFrame::tp3DEditor);
    Refresh();
    Update();
}

void ButtonsCtrl::SetSelection(int sel)
{
    if (m_selection == sel)
        return;
    ApplyButtonStyle(m_selection, false);
    const auto it = m_mapPageButtons.find(sel);
    m_selection = it == m_mapPageButtons.end() ? -1 : sel;
    if (it != m_mapPageButtons.end()) {
        ApplyButtonStyle(sel, true);
        it->second->SetFocus();
    }
}

void ButtonsCtrl::SuppressHoverUntilReenter(int index)
{
    const auto it = m_mapPageButtons.find(index);
    if (it == m_mapPageButtons.end())
        return;
    auto* button = it->second;
    if (button->HasCapture())
        button->ReleaseMouse();
    button->SuppressHoverUntilReenter();
}

void ButtonsCtrl::RefreshColor()
{
    for (const auto& entry : m_mapPageButtons) {
        entry.second->RescaleNavigation();
        ApplyButtonStyle(entry.first, entry.first == m_selection);
    }
    Refresh();
}

int ButtonsCtrl::CompactExtra(int spare) const
{
    // Each text tab is followed by one gap, including the gap before the library menu.
    return spare / std::max(1, int(m_button_order.size()) - 1);
}

void ButtonsCtrl::SetLayout(TopbarLayout layout, int extra_per_tab)
{
    m_extra_per_tab = extra_per_tab;
    const int min_gap = FromDIP(COMPACT_MIN_GAP_DIP);
    const int normal_gap = FromDIP(TOPBAR_NAVIGATION_GAP_DIP);
    // Restore the normal gaps first. Keep the tight layout available for long translations.
    const int gap = layout == TopbarLayout::Compact ? std::min(normal_gap, min_gap + extra_per_tab) : normal_gap;
    const int compact_width = std::min(FromDIP(NAVIGATION_BUTTON_MIN_WIDTH_DIP),
                                       FromDIP(COMPACT_BUTTON_MIN_WIDTH_DIP) + std::max(0, extra_per_tab - (normal_gap - min_gap)));
    m_sizer->Clear(false);
    for (int id : m_button_order) {
        if (id != m_button_order.front())
            m_sizer->AddSpacer(gap);
        auto* button = m_mapPageButtons.at(id);
        button->SetLayout(layout, compact_width);
        m_sizer->Add(button, 0, wxALIGN_CENTER_VERTICAL);
    }
    SetMinSize(m_sizer->GetMinSize());
    Layout();
    Refresh(false);
}

void ButtonsCtrl::PostPageSelection(int id)
{
    wxCommandEvent event(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED);
    event.SetId(id);
    wxPostEvent(m_event_target, event);
}

bool ButtonsCtrl::InsertPage(
    int index, const wxString& text, bool bSelect /* = false*/, const std::string& bmp_name /* = ""*/, const std::string& inactive_bmp_name)
{
    auto* btn = new NavigationButton(this, text, bmp_name, index);
    auto activate_page = [this, btn]() {
        int id = btn->GetId();
        if (cxagent_hidden_switch_enabled()) {
            static int prepare_click_count = 0;
            static long long last_prepare_click_ms = 0;
            const long long now_ms = wxGetUTCTimeMillis().GetValue();

            if (id == MainFrame::tp3DEditor) {
                prepare_click_count = (now_ms - last_prepare_click_ms <= 3000) ? prepare_click_count + 1 : 1;
                last_prepare_click_ms = now_ms;
                if (prepare_click_count >= 5) {
                    prepare_click_count = 0;
                    const bool dev_mode = !IsDevMode();
                    if (dev_mode)
                        save_cxagent_api_base_before_dev();
                    const std::string api_base = dev_mode ? CXAGENT_DEV_API_BASE : cxagent_restore_api_base();
                    set_active_cxagent_api_base(api_base, !dev_mode);
                    SetDevMode(dev_mode);
                    BOOST_LOG_TRIVIAL(info) << "[BBLTopbar] CxAgent dev mode "
                                            << (dev_mode ? "enabled" : "disabled")
                                            << ", api_base="
                                            << api_base;
                }
            } else {
                prepare_click_count = 0;
                last_prepare_click_ms = 0;
            }
        }

        PostPageSelection(id);
    };
    // Defer all page actions until release so a drag cannot open a page or popup.
    btn->Bind(wxEVT_BUTTON, [btn, activate_page](wxCommandEvent&) {
        if (btn->GetId() == MainFrame::tpFilamentMgr)
            btn->ActivateLibrary(activate_page);
        else
            activate_page();
    });
#if defined(__WXMSW__) || defined(__WXGTK__)
    btn->Bind(wxEVT_LEFT_DOWN, &BBLTopbar::OnMouseLeftDown, m_event_target);
    btn->Bind(wxEVT_LEFT_DCLICK, &BBLTopbar::OnMouseLeftDown, m_event_target);
    btn->Bind(wxEVT_MOTION, &BBLTopbar::OnMouseMotion, m_event_target);
    btn->Bind(wxEVT_LEFT_UP, &BBLTopbar::OnMouseLeftUp, m_event_target);
    btn->Bind(wxEVT_MOUSE_CAPTURE_LOST, &BBLTopbar::OnMouseCaptureLost, m_event_target);
#endif
    m_mapPageButtons[index] = btn;
    ApplyButtonStyle(index, false);
    btn->RescaleNavigation();

    m_button_order.push_back(index);

    if (bSelect)
    {
        this->SetSelection(index);
    }

    return true;
}




enum CUSTOM_ID
{
    ID_TOP_MENU_TOOL = 3100,
    ID_LOGO,
    ID_TOP_FILE_MENU,
    ID_TOP_DROPDOWN_MENU,
    ID_TITLE,
    ID_MODEL_STORE,
    ID_PUBLISH,
    ID_CALIB,
    ID_PREFERENCES,
    ID_CONFIG_RELATE,
    ID_DOWNMANAGER,
    ID_LOGIN,
    ID_FEEDBACK_BTN,
    ID_TOOL_BAR = 3200,
    ID_AMS_NOTEBOOK,
    ID_UPLOAD3MF,
    ID_MINBTN,
    //CX
    ID_3D = 4000,
    ID_PREVIEW,
    ID_DEVICE
};

class BBLTopbarArt : public wxAuiDefaultToolBarArt
{
public:
    enum BTNSTYPE {
        NORMAL,
        CHECKED,
    };

public:
#if wxCHECK_VERSION(3, 3, 0)
    wxSize GetToolSize(wxReadOnlyDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item) override;
#else
    wxSize GetToolSize(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item) override;
#endif
    virtual void DrawLabel(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item, const wxRect& rect) wxOVERRIDE;
    virtual void DrawBackground(wxDC& dc, wxWindow* wnd, const wxRect& rect) wxOVERRIDE;
    virtual void DrawButton(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item, const wxRect& rect) wxOVERRIDE;
    virtual void DrawSeparator(wxDC& dc, wxWindow* wnd, const wxRect& _rect) wxOVERRIDE;
};

namespace {
bool is_topbar_window_control(int id)
{
    return id == ID_MINBTN || id == wxID_MAXIMIZE_FRAME || id == wxID_CLOSE_FRAME;
}

bool is_topbar_action_icon(int id)
{
    return id == ID_TOP_DROPDOWN_MENU || id == wxID_SAVE || id == wxID_UNDO ||
           id == wxID_REDO || id == ID_UPLOAD3MF || id == ID_LOGIN ||
           id == ID_FEEDBACK_BTN || is_topbar_window_control(id);
}

void draw_topbar_button_feedback(wxGraphicsContext& gc, const wxRect& rect, double radius, const wxColour& colour)
{
    if (!colour.IsOk() || rect.width < 2 || rect.height < 2)
        return;

    gc.SetAntialiasMode(wxANTIALIAS_DEFAULT);
    gc.SetPen(*wxTRANSPARENT_PEN);
    gc.SetBrush(wxBrush(colour));
    gc.DrawRoundedRectangle(rect.x, rect.y, rect.width, rect.height, radius);
}

wxString topbar_login_label()
{
    if (I18N::is_chinese())
        return wxString(L"\u7acb\u5373\u767b\u5f55");
    if (wxGetApp().current_language_code().BeforeFirst('_') == "zh")
        return _L("Log in now");
    return _L("Log in");
}

wxString topbar_logout_label()
{
    return I18N::is_chinese() ? wxString(L"\u9000\u51fa\u767b\u5f55") : _L("Log out");
}

wxString topbar_expired_label()
{
    return I18N::is_chinese() ? wxString(L"登录状态已过期") : _L("Login status expired");
}

wxString topbar_relogin_label()
{
    return I18N::is_chinese() ? wxString(L"重新登录") : _L("Log in again");
}

wxColour topbar_expired_colour(bool dark)
{
    return wxColour(dark ? "#FF6767" : "#E33445");
}

constexpr int AccountPopupAvatarDip = 34;
constexpr int ExpiredAvatarRingDip = 2;

wxBitmap topbar_avatar_bitmap(wxWindow* window, const wxImage& original, int size_dip, int size_px = 0)
{
    if (!original.IsOk())
        return create_scaled_bitmap(wxGetApp().dark_mode() ? "topbar_account_login" : "topbar_account_login_light", window, size_dip);
    const int side = std::min(original.GetWidth(), original.GetHeight());
    wxImage image = original.GetSubImage(wxRect((original.GetWidth() - side) / 2,
                                               (original.GetHeight() - side) / 2, side, side));
    const int size = size_px > 0 ? size_px : window->FromDIP(size_dip);
    image.Rescale(size, size, wxIMAGE_QUALITY_HIGH);
    if (!image.HasAlpha())
        image.InitAlpha();
    // Preserve source alpha and antialias the circular edge at the target DPI.
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double dx = x + 0.5 - size * 0.5;
            const double dy = y + 0.5 - size * 0.5;
            const double coverage = std::max(0.0, std::min(1.0, size * 0.5 - std::sqrt(dx * dx + dy * dy)));
            image.SetAlpha(x, y, static_cast<unsigned char>(image.GetAlpha(x, y) * coverage));
        }
    }
    wxBitmap bitmap(image);
#ifdef __WXMSW__
    bitmap.SetScaleFactor(window->GetDPIScaleFactor());
#endif
    return bitmap;
}

void draw_topbar_avatar(wxGraphicsContext* gc, const wxBitmap& bitmap,
                        double x, double y, int size, bool border,
                        const wxColour& border_colour = wxColour("#E1E4E9"), double border_width = 1.0)
{
    if (!bitmap.IsOk())
        return;
    // The avatar is already filtered at its draw size. Keep it on the pixel grid.
    const wxInterpolationQuality quality = gc->GetInterpolationQuality();
    const bool draw_at_native_size = bitmap.GetWidth() == size && bitmap.GetHeight() == size;
    if (draw_at_native_size)
        gc->SetInterpolationQuality(wxINTERPOLATION_NONE);
    gc->DrawBitmap(bitmap, x, y, size, size);
    if (draw_at_native_size)
        gc->SetInterpolationQuality(quality);
    if (border) {
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(border_colour).Width(border_width)));
        // Keep the entire stroke inside the avatar's bounds at the target DPI.
        gc->DrawEllipse(x + border_width * 0.5, y + border_width * 0.5,
                        size - border_width, size - border_width);
    }
}

wxFont topbar_label_font(const wxFont& base, wxWindow* wnd, int height_dip)
{
    wxFont font = base;
#ifdef __WXMSW__
    // wxMSW adjusts fonts to the drawing DC's DPI. Feeding FromDIP() pixels
    // into SetPixelSize() makes that adjustment apply the DPI scale twice.
    // Keep the size in points: a DIP is 1/96 inch, a point is 1/72 inch.
    font.SetFractionalPointSize(height_dip * 72.0 / 96.0);
    font.WXAdjustToPPI(wnd->GetDPI());
#elif defined(__WXGTK__)
    // Pango's pixel-height fit includes font leading, shrinking the visible glyphs.
    // Specify the design em in points and let GTK apply the desktop font DPI.
    font.SetFractionalPointSize(height_dip * 72.0 / 96.0);
#else
    font.SetPixelSize(wxSize(0, wnd->FromDIP(height_dip)));
#endif
    return font;
}

// Raster metrics are in physical pixels. Cocoa window geometry and mouse input
// use points, so the popup converts them at the native window boundary.
struct TopbarAccountPopupMetrics
{
    static constexpr double IdFontSize = 11.0;

    double scale;
    int padding;
    wxSize size;
    wxRect card;
    wxRect avatar;
    wxRect nickname;
    wxRect account_id;
    wxRect action;
    int px(double value) const { return static_cast<int>(std::lround(value * scale)); }

    static TopbarAccountPopupMetrics ForScale(double scale, int id_text_width = 0)
    {
        TopbarAccountPopupMetrics m;
        m.scale = std::max(0.5, scale);
        m.padding = static_cast<int>(std::ceil(15.0 * m.scale));
        const int inset = m.px(11);
        const int text_inset = m.px(51);
        const int card_width = std::clamp(id_text_width + text_inset + inset + m.px(2), m.px(191), m.px(231));
        m.card = wxRect(m.padding, m.padding, card_width, m.px(94));
        m.size = wxSize(m.card.width + 2 * m.padding, m.card.height + 2 * m.padding);
        const int left = m.card.x + inset;
        const int text_left = m.card.x + text_inset;
        const int right = m.card.x + m.card.width - inset;
        // Center the avatar against the two text rows.
        const int avatar_size = m.px(AccountPopupAvatarDip);
        m.avatar = wxRect(left, m.card.y + (m.px(11) + m.px(45) - avatar_size) / 2, avatar_size, avatar_size);
        m.nickname = wxRect(text_left, m.padding + m.px(11), right - text_left, m.px(18));
        m.account_id = wxRect(text_left, m.padding + m.px(29), right - text_left, m.px(16));
        m.action = wxRect(left, m.padding + m.px(53), right - left, m.px(30));
        return m;
    }
};

TopbarAccountPopupMetrics topbar_account_metrics(double scale, const wxString& label, double font_size, const wxString& font_face)
{
    // Use the same unscaled bitmap surface and font as the popup renderer.
    wxBitmap buffer(1, 1, 24);
    wxMemoryDC dc(buffer);
    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc)
        return TopbarAccountPopupMetrics::ForScale(scale);
    gc->SetFont(gc->CreateFont(font_size * scale, font_face, wxFONTFLAG_DEFAULT, *wxBLACK));
    wxDouble width, height;
    gc->GetTextExtent(label, &width, &height);
    return TopbarAccountPopupMetrics::ForScale(scale, static_cast<int>(std::ceil(width)));
}

double topbar_account_card_coverage(const TopbarAccountPopupMetrics& m, int x, int y, double inset = 0.0)
{
    const double radius = std::max(0.0, 8.0 * m.scale - inset);
    const double dx = std::abs(x + 0.5 - (m.card.x + m.card.width * 0.5)) -
                      (m.card.width * 0.5 - inset - radius);
    const double dy = std::abs(y + 0.5 - (m.card.y + m.card.height * 0.5)) -
                      (m.card.height * 0.5 - inset - radius);
    const double ox = std::max(0.0, dx), oy = std::max(0.0, dy);
    const double distance = std::sqrt(ox * ox + oy * oy) + std::min(0.0, std::max(dx, dy)) - radius;
    return std::max(0.0, std::min(1.0, 0.5 - distance));
}

wxImage topbar_account_shadow_image(const wxSize& card, double scale, bool dark, int& padding)
{
    // A 10 DIP box-shadow blur uses a Gaussian with sigma 5 DIP and zero spread.
    const double sigma = std::max(0.5, 5.0 * scale);
    padding = static_cast<int>(std::ceil(3.0 * sigma));
    const int width = card.x + 2 * padding;
    const int height = card.y + 2 * padding;
    const double radius = 8.0 * scale;
    std::vector<double> mask(width * height), horizontal(width * height), blurred(width * height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const double dx = std::abs(x + 0.5 - width * 0.5) - (card.x * 0.5 - radius);
            const double dy = std::abs(y + 0.5 - height * 0.5) - (card.y * 0.5 - radius);
            const double outside_x = std::max(0.0, dx), outside_y = std::max(0.0, dy);
            const double distance = std::sqrt(outside_x * outside_x + outside_y * outside_y) +
                                    std::min(0.0, std::max(dx, dy)) - radius;
            mask[y * width + x] = std::max(0.0, std::min(1.0, 0.5 - distance));
        }
    }
    std::vector<double> kernel(2 * padding + 1);
    double sum = 0.0;
    for (int i = -padding; i <= padding; ++i) {
        kernel[i + padding] = std::exp(-0.5 * i * i / (sigma * sigma));
        sum += kernel[i + padding];
    }
    for (double& weight : kernel)
        weight /= sum;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int i = -padding; i <= padding; ++i)
                if (x + i >= 0 && x + i < width)
                    horizontal[y * width + x] += mask[y * width + x + i] * kernel[i + padding];
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int i = -padding; i <= padding; ++i)
                if (y + i >= 0 && y + i < height)
                    blurred[y * width + x] += horizontal[(y + i) * width + x] * kernel[i + padding];
    wxImage image(width, height);
    image.InitAlpha();
    image.SetRGB(wxRect(0, 0, width, height), dark ? 0 : 118, dark ? 0 : 142, dark ? 0 : 171);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            const size_t index = y * width + x;
            image.SetAlpha(x, y, static_cast<unsigned char>(std::lround(
                255.0 * (dark ? 0.50 : 0.25) * blurred[index])));
        }
    return image;
}

wxString topbar_account_fit_text(wxGraphicsContext* gc, const wxString& text, double width)
{
    wxDouble measured_width, measured_height;
    gc->GetTextExtent(text, &measured_width, &measured_height);
    if (measured_width <= width)
        return text;
    wxString result = text;
    while (!result.empty()) {
        result.RemoveLast();
        const wxString candidate = result + "...";
        gc->GetTextExtent(candidate, &measured_width, &measured_height);
        if (measured_width <= width)
            return candidate;
    }
    return wxString();
}

wxImage topbar_account_popup_image(const TopbarAccountPopupMetrics& m, const wxImage& shadow,
                                   const wxString& nickname, const wxString& account_id_label,
                                   const wxString& action_label,
                                   const wxString& font_face, const wxBitmap& avatar,
                                   const wxBitmap& logout_icon, bool dark, bool hovered, bool expired)
{
    // The memory bitmap has scale factor 1. Font sizes below are explicitly in
    // physical pixels, so neither wxDC nor a popup DPI change can scale them twice.
    wxBitmap buffer(m.size.x, m.size.y, 24);
    {
        wxMemoryDC dc(buffer);
        const wxColour background = dark ? wxColour("#313131") : *wxWHITE;
        dc.SetBackground(wxBrush(background));
        dc.Clear();
        if (auto* gc = wxGraphicsContext::Create(dc)) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            const wxColour avatar_border = expired ? topbar_expired_colour(dark)
                : wxColour(dark ? "#373739" : "#E1E4E9");
            const double avatar_border_width = (expired ? ExpiredAvatarRingDip : 1) * m.scale;
            draw_topbar_avatar(gc, avatar, m.avatar.x, m.avatar.y, m.avatar.width, true, avatar_border, avatar_border_width);

            const wxColour text_colour = dark ? *wxWHITE : wxColour("#1D2129");
            const wxColour secondary_text = dark ? wxColour("#DBDBDB") : wxColour("#4E5969");
            const auto draw_text = [&](const wxString& text, const wxRect& rect, double size, const wxColour& colour) {
                gc->SetFont(gc->CreateFont(size * m.scale, font_face, wxFONTFLAG_DEFAULT, colour));
                const wxString label = topbar_account_fit_text(gc, text, rect.width);
                wxDouble width, height;
                gc->GetTextExtent(label, &width, &height);
                gc->DrawText(label, rect.x, rect.y + (rect.height - height) * 0.5);
            };
            if (expired) {
                draw_text(nickname, wxRect(m.nickname.x, m.avatar.y, m.nickname.width, m.avatar.height), 12.0, text_colour);
            } else {
                draw_text(nickname, m.nickname, 12.0, text_colour);
                draw_text(account_id_label, m.account_id, TopbarAccountPopupMetrics::IdFontSize, secondary_text);
            }

            const wxColour action_background = expired ? (hovered ? wxColour("#0C9747") : LightTheme::color(LightTheme::Role::Brand))
                : dark ? wxColour(hovered ? "#414143" : "#2B2B2B") : wxColour(hovered ? "#E5E6EB" : "#F3F4F6");
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(action_background));
            gc->DrawRoundedRectangle(m.action.x, m.action.y, m.action.width, m.action.height, 4.0 * m.scale);
            const wxColour action_text = expired ? wxColour("#041B0D") : secondary_text;
            gc->SetFont(gc->CreateFont(12.0 * m.scale, font_face, wxFONTFLAG_DEFAULT, action_text));
            const int icon_size = logout_icon.IsOk() ? m.px(20) : 0;
            const int icon_and_gap = icon_size > 0 ? icon_size + m.px(4) : 0;
            const wxString label = topbar_account_fit_text(gc, action_label, m.action.width - icon_and_gap - m.px(16));
            wxDouble text_width, text_height;
            gc->GetTextExtent(label, &text_width, &text_height);
            const double x = m.action.x + (m.action.width - icon_and_gap - text_width) * 0.5;
            if (icon_size)
                gc->DrawBitmap(logout_icon, x, m.action.y + (m.action.height - icon_size) * 0.5, icon_size, icon_size);
            gc->DrawText(label, x + icon_and_gap, m.action.y + (m.action.height - text_height) * 0.5);
            delete gc;
        }
    }
    wxImage image = buffer.ConvertToImage();
    image.InitAlpha();
    auto* rgb = image.GetData();
    const auto* shadow_rgb = shadow.GetData();
    const auto* shadow_alpha = shadow.GetAlpha();
    const wxColour border = dark ? wxColour("#505052") : wxColour("#E1E4E9");
    const unsigned char border_rgb[] = {border.Red(), border.Green(), border.Blue()};
    for (int y = 0; y < m.size.y; ++y) {
        for (int x = 0; x < m.size.x; ++x) {
            const size_t i = y * m.size.x + x;
            const double coverage = topbar_account_card_coverage(m, x, y);
            const double inner_coverage = topbar_account_card_coverage(m, x, y, m.scale);
            // Form the inset stroke from two concentric masks. A GDI+ centered
            // pen has a half-pixel offset that makes top/left edges look thicker.
            // Reuse the outer mask for shadow occlusion, avoiding a second
            // antialias pass that dims the border and creates a halo at corners.
            const double border_coverage = std::max(0.0, coverage - inner_coverage);
            const double shadow_weight = shadow_alpha[i] / 255.0 * (1.0 - coverage);
            const double alpha = coverage + shadow_weight;
            for (int channel = 0; channel < 3; ++channel)
                rgb[i * 3 + channel] = alpha > 0.0 ? static_cast<unsigned char>(std::lround(
                    (rgb[i * 3 + channel] * inner_coverage + border_rgb[channel] * border_coverage +
                     shadow_rgb[i * 3 + channel] * shadow_weight) / alpha)) : 0;
            image.SetAlpha(x, y, static_cast<unsigned char>(std::lround(alpha * 255.0)));
        }
    }
    return image;
}

class TopbarAccountPopup : public PopupWindow
{
public:
    TopbarAccountPopup(wxWindow* owner, const wxString& nickname, const wxString& account_id,
                       const wxImage& avatar, bool expired, std::function<void()> action)
        : m_owner(owner), m_nickname(expired ? topbar_expired_label() : nickname),
          m_account_id_label(expired ? wxString() : "ID: " + (account_id.empty() ? wxString::FromUTF8("\xE2\x80\x94") : account_id)),
          m_action_label(expired ? topbar_relogin_label() : topbar_logout_label()),
          m_avatar_image(avatar), m_action(std::move(action)), m_expired(expired)
    {
        int style = wxBORDER_NONE | wxPU_CONTAINS_CONTROLS | wxWANTS_CHARS;
#ifdef __WXOSX__
        // The bitmap supplies the alpha for both the card and its surrounding shadow.
        SetBackgroundStyle(wxBG_STYLE_TRANSPARENT);
#elif !defined(__WXMSW__)
        style |= wxFRAME_SHAPED;
#endif
        Create(owner, style);
#ifndef __WXOSX__
        SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
        SetName(expired ? m_nickname + " " + m_action_label : m_nickname + " " + m_account_id_label + " " + m_action_label);
#ifdef __WXMSW__
        const HWND window = reinterpret_cast<HWND>(GetHandle());
        ::SetWindowLongPtr(window, GWL_EXSTYLE, ::GetWindowLongPtr(window, GWL_EXSTYLE) | WS_EX_LAYERED);
#endif
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
#ifdef __WXMSW__
            wxPaintDC dc(this);
            Present();
#else
#ifdef __WXOSX__
            wxPaintDC dc(this);
#else
            wxAutoBufferedPaintDC dc(this);
            dc.SetBackground(wxBrush(m_owner->GetBackgroundColour()));
            dc.Clear();
#endif
            wxBitmap bitmap(Render());
            bitmap.SetScaleFactor(ClientToRasterScale());
#ifdef __WXOSX__
            if (auto* gc = dc.GetGraphicsContext()) {
                // Replace the alpha on repaint so the shadow does not accumulate.
                const auto previous = gc->GetCompositionMode();
                gc->SetCompositionMode(wxCOMPOSITION_SOURCE);
                dc.DrawBitmap(bitmap, 0, 0, true);
                gc->SetCompositionMode(previous);
                return;
            }
#endif
            dc.DrawBitmap(bitmap, 0, 0, true);
#endif
        });
        Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
        Bind(wxEVT_MOTION, [this](wxMouseEvent& event) { SetHovered(m_metrics.action.Contains(ToRaster(event.GetPosition()))); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) { SetHovered(false); });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) {
            const wxPoint position = ToRaster(event.GetPosition());
            if (!m_metrics.card.Contains(position)) { Dismiss(); return; }
            m_pressed = m_metrics.action.Contains(position);
            if (m_pressed && !HasCapture())
                CaptureMouse();
        });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) {
            const bool activate = m_pressed && m_metrics.action.Contains(ToRaster(event.GetPosition()));
            m_pressed = false;
            if (HasCapture())
                ReleaseMouse();
            if (activate)
                InvokeAction();
        });
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) { m_pressed = false; });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
            if (event.GetKeyCode() == WXK_ESCAPE)
                Dismiss();
            else if (event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_SPACE)
                InvokeAction();
            else
                event.Skip();
        });
#ifdef __WXMSW__
        Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
            event.Skip();
            CallAfter([this] {
                RebuildMetrics();
                if (IsShown()) { PositionAtAnchor(); Present(); }
            });
        });
#endif
        RebuildMetrics();
    }

    void PopupAt(const wxRect& screen_anchor)
    {
        m_anchor = screen_anchor;
        RebuildMetrics();
        PositionAtAnchor();
        Popup();
    }

    void Popup(wxWindow* focus = nullptr) override
    {
        PopupWindow::Popup(focus ? focus : this);
        // Showing a wxPopupWindow can deliver its first monitor-DPI notification.
        // Reapply owner-derived physical dimensions after that native transition.
        RebuildMetrics();
        PositionAtAnchor();
        Present();
    }

    void Dismiss() override
    {
        m_pressed = false;
        if (HasCapture())
            ReleaseMouse();
        PopupWindow::Dismiss();
    }

    bool ProcessLeftDown(wxMouseEvent& event) override
    {
        if (!m_metrics.card.Contains(ToRaster(ScreenToClient(wxGetMousePosition())))) {
            Dismiss();
            return true;
        }
        return PopupWindow::ProcessLeftDown(event);
    }

    void UpdateAvatar(const wxImage& avatar)
    {
        m_avatar_image = avatar;
        RebuildBitmaps();
        Present();
    }

private:
    double OwnerScale() const
    {
#ifdef __WXMSW__
        return double(get_dpi_for_window(m_owner)) / DPI_DEFAULT;
#else
        return m_owner->GetDPIScaleFactor();
#endif
    }

    double ClientToRasterScale() const
    {
#ifdef __WXOSX__
        return m_metrics.scale;
#else
        return 1.0;
#endif
    }

    wxPoint ToRaster(wxPoint point) const
    {
        const double scale = ClientToRasterScale();
        return {int(std::floor(point.x * scale)), int(std::floor(point.y * scale))};
    }

    wxSize PopupSize() const
    {
        const double scale = ClientToRasterScale();
        return {int(std::lround(m_metrics.size.x / scale)), int(std::lround(m_metrics.size.y / scale))};
    }

    void RebuildBitmaps()
    {
        m_avatar = topbar_avatar_bitmap(m_owner, m_avatar_image, AccountPopupAvatarDip, m_metrics.avatar.width);
        // Rendering takes place on a 1:1 memory surface with explicit pixel bounds.
        m_avatar.SetScaleFactor(1.0);
        if (!m_expired) {
            m_icon = create_scaled_bitmap(wxGetApp().dark_mode() ? "topbar_logout" : "topbar_logout_light", m_owner, 20);
            if (m_icon.IsOk())
                m_icon.SetScaleFactor(1.0);
        }
    }

    void RebuildMetrics()
    {
        const double scale = OwnerScale();
        const bool dark = wxGetApp().dark_mode();
        const bool rebuild = !m_shadow.IsOk() || scale != m_metrics.scale || dark != m_dark;
        if (rebuild) {
            m_dark = dark;
            m_metrics = topbar_account_metrics(scale, m_expired ? m_nickname : m_account_id_label,
                m_expired ? 12.0 : TopbarAccountPopupMetrics::IdFontSize, m_owner->GetFont().GetFaceName());
            int padding = 0;
            m_shadow = topbar_account_shadow_image(m_metrics.card.GetSize(), m_metrics.scale, m_dark, padding);
            RebuildBitmaps();
        }

        const wxSize size = PopupSize();
        const bool size_changed = GetSize() != size;
        if (size_changed)
            SetSize(size);
#if !defined(__WXMSW__) && !defined(__WXOSX__)
        if (rebuild || size_changed) {
            // wx builds the native shape mask at the current window size.
            const double raster_scale = ClientToRasterScale();
            if (auto* gc = wxGraphicsContext::Create()) {
                wxGraphicsPath shape = gc->CreatePath();
                shape.AddRoundedRectangle(m_metrics.card.x / raster_scale, m_metrics.card.y / raster_scale,
                    m_metrics.card.width / raster_scale, m_metrics.card.height / raster_scale, m_metrics.px(8) / raster_scale);
                SetShape(shape);
                delete gc;
            }
        }
#endif
    }

    void PositionAtAnchor()
    {
        wxRect anchor = m_anchor;
        if (auto* toolbar = dynamic_cast<wxAuiToolBar*>(m_owner)) {
            const wxRect tool = toolbar->GetToolRect(ID_LOGIN);
            anchor = wxRect(toolbar->ClientToScreen(tool.GetTopLeft()), tool.GetSize());
        }
        const double raster_scale = ClientToRasterScale();
        const int padding = int(std::lround(m_metrics.padding / raster_scale));
        const wxSize size = PopupSize();
        int x = anchor.x - padding;
        int y = anchor.GetBottom() + 1 + int(std::lround(m_metrics.px(4) / raster_scale)) - padding;
        const int display_index = wxDisplay::GetFromPoint(anchor.GetBottomLeft());
        if (display_index != wxNOT_FOUND) {
            const wxRect area = wxDisplay(static_cast<unsigned>(display_index)).GetClientArea();
            x = std::max(area.x, std::min(x, area.GetRight() - size.x + 1));
            y = std::max(area.y, std::min(y, area.GetBottom() - size.y + 1));
        }
        SetPosition(wxPoint(x, y));
    }

    wxImage Render() const
    {
        return topbar_account_popup_image(m_metrics, m_shadow, m_nickname, m_account_id_label, m_action_label,
                                          m_owner->GetFont().GetFaceName(), m_avatar, m_icon, m_dark, m_hovered, m_expired);
    }

    void Present()
    {
        if (!IsShown())
            return;
#ifdef __WXMSW__
        const wxImage image = Render();
        BITMAPINFO info = {};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = m_metrics.size.x;
        info.bmiHeader.biHeight = -m_metrics.size.y;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        HDC dc = ::CreateCompatibleDC(nullptr);
        if (!dc)
            return;
        void* pixels = nullptr;
        HBITMAP dib = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!dib) { ::DeleteDC(dc); return; }
        auto* bgra = static_cast<unsigned char*>(pixels);
        const auto* rgb = image.GetData();
        const auto* alpha = image.GetAlpha();
        for (int i = 0; i < m_metrics.size.x * m_metrics.size.y; ++i) {
            const unsigned a = alpha[i];
            bgra[i * 4] = (rgb[i * 3 + 2] * a + 127) / 255;
            bgra[i * 4 + 1] = (rgb[i * 3 + 1] * a + 127) / 255;
            bgra[i * 4 + 2] = (rgb[i * 3] * a + 127) / 255;
            bgra[i * 4 + 3] = a;
        }
        HGDIOBJ previous = ::SelectObject(dc, dib);
        const wxPoint position = GetScreenPosition();
        POINT destination = {position.x, position.y}, source = {0, 0};
        SIZE size = {m_metrics.size.x, m_metrics.size.y};
        BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!::UpdateLayeredWindow(reinterpret_cast<HWND>(GetHandle()), nullptr, &destination, &size,
                                    dc, &source, 0, &blend, ULW_ALPHA))
            BOOST_LOG_TRIVIAL(warning) << "Account popup alpha presentation failed: " << ::GetLastError();
        ::SelectObject(dc, previous);
        ::DeleteObject(dib);
        ::DeleteDC(dc);
#else
        Refresh();
#endif
    }

    void SetHovered(bool hovered)
    {
        if (m_hovered != hovered) {
            m_hovered = hovered;
            Present();
        }
    }

    void InvokeAction()
    {
        Dismiss();
        m_action();
    }

    wxWindow* m_owner;
    wxString m_nickname;
    wxString m_account_id_label;
    wxString m_action_label;
    wxImage m_avatar_image;
    wxBitmap m_avatar;
    wxBitmap m_icon;
    wxImage m_shadow;
    TopbarAccountPopupMetrics m_metrics = TopbarAccountPopupMetrics::ForScale(1.0);
    wxRect m_anchor;
    std::function<void()> m_action;
    bool m_expired{false};
    bool m_dark{false};
    bool m_hovered{false};
    bool m_pressed{false};
};

}

struct TopbarAvatarDownload
{
    std::atomic<bool> complete{false};
    std::atomic<bool> cancelled{false};
    std::string key;
    std::string body;
};

#if wxCHECK_VERSION(3, 3, 0)
wxSize BBLTopbarArt::GetToolSize(wxReadOnlyDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item)
#else
wxSize BBLTopbarArt::GetToolSize(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item)
#endif
{
    const int padding = wnd->FromDIP(2 * static_cast<wxAuiToolBar*>(wnd)->GetToolBorderPadding());
    wxSize target;
    if (item.GetId() == ID_TOP_FILE_MENU) {
        dc.SetFont(Label::Body_14);
        const int padding_x = wnd->FromDIP(TOPBAR_FILE_PADDING_DIP);
        // The 20 DIP file SVG includes its gap before the label.
        const int content_width = wnd->FromDIP(TOPBAR_FILE_ICON_SIZE_DIP) + dc.GetTextExtent(item.GetLabel()).x;
        target = wxSize(content_width + 2 * padding_x, wnd->FromDIP(TOPBAR_CONTROL_SIZE_DIP));
    }
    else if (item.GetId() == ID_LOGO)
        target = wnd->FromDIP(wxSize(TOPBAR_HOME_SLOT_DIP, TOPBAR_HOME_HEIGHT_DIP));
#ifdef __WXGTK__
    else if (is_topbar_window_control(item.GetId()))
        target = gnome_window_control_size(wnd);
#endif
    else if (is_topbar_action_icon(item.GetId()))
        target = wnd->FromDIP(wxSize(TOPBAR_CONTROL_SIZE_DIP, TOPBAR_CONTROL_SIZE_DIP));
    else
        return wxAuiDefaultToolBarArt::GetToolSize(dc, wnd, item);
    // wxAuiToolBar adds border padding to the art provider's requested size.
    return wxSize(wxMax(1, target.x - padding), wxMax(1, target.y - padding));
}

void BBLTopbarArt::DrawLabel(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item, const wxRect& rect)
{
    dc.SetFont(m_font);
#ifdef __WINDOWS__
    dc.SetTextForeground(Slic3r::GUI::wxGetApp().dark_mode() ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary));
#elif __linux__
    dc.SetTextForeground(Slic3r::GUI::wxGetApp().dark_mode() ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary));
#else
    dc.SetTextForeground(*wxWHITE);
#endif

    int textWidth = 0, textHeight = 0;
    dc.GetTextExtent(item.GetLabel(), &textWidth, &textHeight);

    wxRect clipRect = rect;
    clipRect.width -= wnd->FromDIP(1);
    dc.SetClippingRegion(clipRect);

    int textX, textY;
    if (textWidth < rect.GetWidth()) {
        textX = rect.x + wnd->FromDIP(1) + (rect.width - textWidth) / 2;
    }
    else {
        textX = rect.x + wnd->FromDIP(1);
    }
    textY = rect.y + (rect.height - textHeight) / 2;
    dc.DrawText(item.GetLabel(), textX, textY);
    dc.DestroyClippingRegion();
}

void BBLTopbarArt::DrawBackground(wxDC& dc, wxWindow*, const wxRect& rect)
{
    draw_topbar_background(dc, rect, wxGetApp().dark_mode());
}

void BBLTopbarArt::DrawButton(wxDC& dc, wxWindow* wnd, const wxAuiToolBarItem& item, const wxRect& rect)
{
#ifdef __WXGTK__
    if (is_topbar_window_control(item.GetId())) {
        const auto* frame = dynamic_cast<wxTopLevelWindow*>(wxGetTopLevelParent(wnd));
        const char  kind  = item.GetId() == ID_MINBTN ? 'n' :
                            item.GetId() == wxID_CLOSE_FRAME ? 'c' :
                            (frame != nullptr && frame->IsMaximized()) ? 'r' : 'x';
        draw_gnome_window_control(dc, wnd, rect, kind, item.GetState());
        return;
    }
#endif
    const bool dark = wxGetApp().dark_mode();
    const int state = item.GetState();
    const bool disabled = (state & wxAUI_BUTTON_STATE_DISABLED) != 0;
    const wxPoint pointer = wnd->ScreenToClient(wxGetMousePosition());
    const bool hovered = !disabled && (state & wxAUI_BUTTON_STATE_HOVER) && rect.Contains(pointer);
    const bool pressed = !disabled && ((state & wxAUI_BUTTON_STATE_PRESSED) ||
        static_cast<const BBLTopbar*>(wnd)->IsActionPressed(rect, pointer));
    const wxColour feedback = !disabled && (pressed || hovered || item.IsSticky())
        ? toolbar_button_feedback_colour(dark, pressed) : wxNullColour;
    const int feedback_radius = wnd->FromDIP(4);

    if (item.GetId() == ID_TOP_FILE_MENU) {
        if (feedback.IsOk()) {
            if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)})
                draw_topbar_button_feedback(*gc, rect, feedback_radius, feedback);
        }

        const int x = rect.x + wnd->FromDIP(TOPBAR_FILE_PADDING_DIP);
        const wxBitmap icon = item.GetCurrentBitmapFor(wnd);
        if (icon.IsOk())
            dc.DrawBitmap(icon, x, rect.y + (rect.height - icon.GetScaledSize().y) / 2, true);
        dc.SetFont(Label::Body_14);
        dc.SetTextForeground(disabled ? wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT) :
            (dark ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary)));
        dc.DrawText(item.GetLabel(), x + wnd->FromDIP(TOPBAR_FILE_ICON_SIZE_DIP),
                    rect.y + (rect.height - dc.GetTextExtent(item.GetLabel()).y) / 2);
        return;
    }
    if (item.GetId() == ID_LOGIN && wxGetApp().get_user().bLogin) {
        const wxBitmap icon = item.GetCurrentBitmapFor(wnd);
        if (wxGraphicsContext* gc = wxGraphicsContext::CreateFromUnknownDC(dc)) {
            draw_topbar_button_feedback(*gc, rect, feedback_radius, feedback);
            const int icon_size = wnd->FromDIP(TOPBAR_CONTROL_SIZE_DIP);
            const int icon_x = rect.x + (rect.width - icon_size) / 2;
            const int icon_y = rect.y + (rect.height - icon_size) / 2;
            const bool expired = wxGetApp().login_session_expired();
            const wxColour outline = topbar_expired_colour(dark);
            const double ring_width = std::max(1, wnd->FromDIP(ExpiredAvatarRingDip));
            draw_topbar_avatar(gc, icon, icon_x, icon_y, icon_size, expired, outline, ring_width);
            if (expired) {
                const double interior = icon_size - 2.0 * ring_width;
                gc->SetPen(*wxTRANSPARENT_PEN);
                gc->SetBrush(wxBrush(wxColour(0, 0, 0, 132)));
                gc->DrawEllipse(icon_x + ring_width, icon_y + ring_width, interior, interior);

                // Keep the red mark legible on light or red parts of the avatar photo.
                const double center_x = icon_x + icon_size * 0.5;
                const double stem_width = icon_size * 0.14;
                const double dot_size = icon_size * 0.155;
                gc->SetPen(gc->CreatePen(wxGraphicsPenInfo(wxColour(20, 17, 20, 232)).Width(icon_size * 0.045)));
                gc->SetBrush(wxBrush(outline));
                gc->DrawRoundedRectangle(center_x - stem_width * 0.5, icon_y + icon_size * 0.21,
                                         stem_width, icon_size * 0.42, stem_width * 0.5);
                gc->DrawEllipse(center_x - dot_size * 0.5, icon_y + icon_size * 0.70, dot_size, dot_size);
            }
            delete gc;
            return;
        }
    }

    int textWidth = 0, textHeight = 0;

    if (m_flags & wxAUI_TB_TEXT)
    {
        dc.SetFont(m_font);
        int tx, ty;

        dc.GetTextExtent(wxT("ABCDHgj"), &tx, &textHeight);
        textWidth = 0;
        dc.GetTextExtent(item.GetLabel(), &textWidth, &ty);
    }

    int bmpX = 0, bmpY = 0;
    int textX = 0, textY = 0;

    wxBitmap bmp;
    if (HOME_BTN_CODE_CHECKED == item.GetUserData()) {
        bmp = item.GetState() == wxAUI_BUTTON_STATE_NORMAL
                  ? item.GetBitmapFor(wnd)
                  : item.GetHoverBitmapBundle().GetBitmapFor(wnd);
    } 
    else {
        // Resolve the bitmap against the window currently being painted. With
        // wxWidgets 3.3, the legacy getters may use a stale DPI context and
        // return an invalid bitmap while a toolbar item is pressed.
        bmp = item.GetCurrentBitmapFor(wnd);
    }
   
    const wxSize bmpSize = bmp.IsOk() ? bmp.GetScaledSize() : wxSize(0, 0);

    if (m_textOrientation == wxAUI_TBTOOL_TEXT_BOTTOM)
    {
        bmpX = rect.x +
            (rect.width / 2) -
            (bmpSize.x / 2);

        bmpY = rect.y +
            ((rect.height - textHeight) / 2) -
            (bmpSize.y / 2);

        textX = rect.x + (rect.width / 2) - (textWidth / 2) + wnd->FromDIP(1);
        textY = rect.y + rect.height - textHeight - wnd->FromDIP(1);
    }
    else if (m_textOrientation == wxAUI_TBTOOL_TEXT_RIGHT)
    {
        bmpX = rect.x + wnd->FromDIP(3);

        bmpY = rect.y +
            (rect.height / 2) -
            (bmpSize.y / 2);

        textX = bmpX + wnd->FromDIP(3) + bmpSize.x;
        textY = rect.y +
            (rect.height / 2) -
            (textHeight / 2);
    }

    if (is_topbar_window_control(item.GetId())) {
        // The window glyphs are centred at (10.5, 9.5) in their 18 x 18 SVGs.
        bmpX = rect.x + wxRound(rect.width * 0.5 - bmpSize.x * 10.5 / 18);
        bmpY = rect.y + wxRound(rect.height * 0.5 - bmpSize.y * 9.5 / 18);
    } else if (item.GetId() == ID_LOGO || is_topbar_action_icon(item.GetId())) {
        bmpX = rect.x + (rect.width - bmpSize.x) / 2;
        bmpY = rect.y + (rect.height - bmpSize.y) / 2;
    }

    if (item.GetId() == ID_LOGO) {
        const bool enabled = !(item.GetState() & wxAUI_BUTTON_STATE_DISABLED);
        const wxColour brand("#1FCA63");
        const wxSize highlight_size = wnd->FromDIP(wxSize(TOPBAR_HOME_WIDTH_DIP, TOPBAR_HOME_HEIGHT_DIP));
        const wxRect highlight_rect(rect.x + (rect.width - highlight_size.x) / 2,
                                    rect.y + (rect.height - highlight_size.y) / 2,
                                    highlight_size.x, highlight_size.y);
        {
            std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)};
            if (enabled && (state & wxAUI_BUTTON_STATE_CHECKED)) {
                const wxColour background = title_bar_base_colour(dark);
                auto blend = [](int foreground, int base) { return (foreground * 40 + base * 60 + 50) / 100; };
                const wxColour selected_fill(blend(brand.Red(), background.Red()), blend(brand.Green(), background.Green()),
                                             blend(brand.Blue(), background.Blue()));
                if (gc) {
                    draw_topbar_button_feedback(*gc, highlight_rect, feedback_radius, selected_fill);
                } else {
                    dc.SetPen(*wxTRANSPARENT_PEN);
                    dc.SetBrush(wxBrush(selected_fill));
                    dc.DrawRoundedRectangle(highlight_rect, feedback_radius);
                }
            }
            if (gc)
                draw_topbar_button_feedback(*gc, highlight_rect, feedback_radius, feedback);
        }
        if (bmp.IsOk())
            dc.DrawBitmap(bmp, bmpX, bmpY, true);
        return;
    }

    if (feedback.IsOk()) {
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)})
            draw_topbar_button_feedback(*gc, rect, feedback_radius, feedback);
    } else if (!disabled && (state & wxAUI_BUTTON_STATE_CHECKED)) {
        dc.SetPen(wxPen(StateColor::darkModeColorFor("#009688")));
        dc.DrawRectangle(rect);
    }

    if (bmp.IsOk())
        dc.DrawBitmap(bmp, bmpX, bmpY, true);

    // set the item's text color based on if it is disabled
#ifdef __WINDOWS__
    dc.SetTextForeground(Slic3r::GUI::wxGetApp().dark_mode() ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary));
#elif __linux__
    dc.SetTextForeground(Slic3r::GUI::wxGetApp().dark_mode() ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary));
#else
    dc.SetTextForeground(*wxWHITE);
#endif
    if (item.GetState() & wxAUI_BUTTON_STATE_DISABLED)
    {
        dc.SetTextForeground(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    }

    if ((m_flags & wxAUI_TB_TEXT) && !item.GetLabel().empty())
    {
        dc.DrawText(item.GetLabel(), textX, textY);
    }
}

void BBLTopbarArt::DrawSeparator(wxDC& dc, wxWindow* wnd, const wxRect& rect)
{
    const bool horizontal = (m_flags & wxAUI_TB_VERTICAL) == 0;
    const int length = wnd->FromDIP(TOPBAR_SEPARATOR_HEIGHT);
    const wxSize size = horizontal ? wxSize(1, length) : wxSize(length, 1);
    const wxRect line(rect.x + (rect.width - size.x) / 2,
                      rect.y + (rect.height - size.y) / 2, size.x, size.y);
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(toolbar_separator_colour()));
    dc.DrawRectangle(line);
}

BBLTopbar::BBLTopbar(wxFrame* parent) 
    : wxAuiToolBar(parent, ID_TOOL_BAR, wxDefaultPosition, wxSize(-1, TOPBAR_HEIGHT_DIP), wxAUI_TB_TEXT | wxAUI_TB_HORZ_TEXT | wxAUI_TB_NO_AUTORESIZE)
{ 
    Init(parent);
}

static wxFrame* topbarParent = NULL;

wxBEGIN_EVENT_TABLE(BBLTopbar, wxAuiToolBar)
    EVT_MOTION(BBLTopbar::OnMouseMotion)
    EVT_LEAVE_WINDOW(BBLTopbar::OnMouseLeave)
wxEND_EVENT_TABLE()

BBLTopbar::BBLTopbar(wxWindow* pwin, wxFrame* parent)
    : wxAuiToolBar(pwin, ID_TOOL_BAR, wxDefaultPosition, wxSize(-1, TOPBAR_HEIGHT_DIP), wxAUI_TB_TEXT | wxAUI_TB_HORZ_TEXT | wxAUI_TB_NO_AUTORESIZE)
{
    Init(parent);
    topbarParent = parent;
}

void BBLTopbar::Init(wxFrame* parent) 
{
    m_calib_item = nullptr;
    m_tabCtrol = nullptr;

    const bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
    SetBackgroundColour(title_bar_base_colour(is_dark));
    SetArtProvider(new BBLTopbarArt());
    add_toolbar_edge(this, false);
    add_toolbar_edge(this, true, TOPBAR_HOME_SLOT_DIP);
    SetMargins(0, FromDIP(TOPBAR_GROUP_GAP_DIP), 0, 0);
    SetToolBorderPadding(FromDIP(2));
    SetToolPacking(0);
    SetToolSeparation(1);
#ifdef __WXGTK__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
#endif
    m_frame = parent;
    m_skip_popup_file_menu = false;
    m_skip_popup_dropdown_menu = false;
    m_skip_popup_calib_menu    = false;

    wxInitAllImageHandlers();
    //auto  = [=](int x) {return x * em_unit(this) / 10; };
    //this->SetMargins(wxSize(10, 10));
    m_spacer_items.clear();
    auto addDipSpacer = [this](int logical_px) {
        wxAuiToolBarItem* item = this->AddSpacer(FromDIP(logical_px));
        if (item) m_spacer_items.emplace_back(item, logical_px);
        return item;
    };
    auto addDipSeparator = [&]() {
        addDipSpacer(TOPBAR_GROUP_GAP_DIP);
        AddSeparator();
        addDipSpacer(TOPBAR_GROUP_GAP_DIP);
    };
    wxBitmap logo_bitmap = create_scaled_bitmap(is_dark ? "topbar_home" : "topbar_home_light", this, TOPBAR_LOGO_SIZE);
    wxBitmap logo_bitmap_checked = create_scaled_bitmap("topbar_home_hover", this, TOPBAR_LOGO_SIZE);
    logo_item   = this->AddTool(ID_LOGO, "", logo_bitmap);
    logo_item->SetHoverBitmap(logo_bitmap_checked);

    // The logo cell shares the left navigation rail's width and center.
#ifndef __APPLE__
    addDipSpacer(TOPBAR_GROUP_GAP_DIP);
    wxBitmap file_bitmap = create_scaled_bitmap(is_dark ? "file_down" : "file_down_light", this, TOPBAR_FILE_ICON_SIZE_DIP);
    m_file_menu_item = this->AddTool(ID_TOP_FILE_MENU, _L("File"), file_bitmap, wxEmptyString, wxITEM_NORMAL);

    SetFont(Label::Body_14);
    this->SetForegroundColour(is_dark ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::NavigationBackground));

    addDipSpacer(TOPBAR_ACTION_GAP_DIP);
    wxBitmap dropdown_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_more" : "topbar_action_more_light", this, TOPBAR_ACTION_ICON_SIZE);
    m_dropdown_menu_item = this->AddTool(ID_TOP_DROPDOWN_MENU, "", dropdown_bitmap, _L("More"));
    addDipSeparator();
#else
    // On macOS the home cell's right edge already separates it from Save.
    addDipSpacer(TOPBAR_GROUP_GAP_DIP);
#endif
/*   wxBitmap open_bitmap = create_scaled_bitmap(is_dark ? "open_file" : "open_file_light" , this, (TOPBAR_ICON_SIZE));
    tool_item            = this->AddTool(wxID_OPEN, "", open_bitmap, _L("Open Project"));*/

    wxBitmap save_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_save" : "topbar_action_save_light", this, TOPBAR_ACTION_ICON_SIZE);
    wxBitmap save_inactive_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_save_disabled" : "topbar_action_save_light_disabled", this, TOPBAR_ACTION_ICON_SIZE);
    m_save_project_item = this->AddTool(wxID_SAVE, "", save_bitmap, _L("Save the project file"));
    m_save_project_item->SetDisabledBitmap(save_inactive_bitmap);

    addDipSeparator();

    //m_preference_item = this->AddTool(ID_PREFERENCES, "", create_scaled_bitmap(is_dark ? "preferences" : "preferences_light", this, (TOPBAR_ICON_SIZE)), _L("Preferences"));

#ifdef __APPLE__
    addDipSpacer(TOPBAR_GROUP_GAP_DIP);
    this->AddTool(ID_CONFIG_RELATE, "", create_scaled_bitmap(is_dark ? "config_relate" : "config_relate_light", nullptr, TOPBAR_ICON_SIZE), _L("Relations"));
    auto item = this->FindTool(ID_CONFIG_RELATE);
    if (item)
    {
        wxBitmap bitmap("");
        item->SetDisabledBitmap(bitmap);
    }
    addDipSpacer(TOPBAR_GROUP_GAP_DIP);
#endif

    wxBitmap undo_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_undo" : "topbar_action_undo_light", this, TOPBAR_ACTION_ICON_SIZE);
    wxBitmap undo_inactive_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_undo_disabled" : "topbar_action_undo_light_disabled", this, TOPBAR_ACTION_ICON_SIZE);
    m_undo_item                   = this->AddTool(wxID_UNDO, "", undo_bitmap, _L("Undo"));   
    m_undo_item->SetDisabledBitmap(undo_inactive_bitmap);

    addDipSpacer(TOPBAR_ACTION_GAP_DIP);

    wxBitmap redo_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_redo" : "topbar_action_redo_light", this, TOPBAR_ACTION_ICON_SIZE);
    wxBitmap redo_inactive_bitmap = create_scaled_bitmap(is_dark ? "topbar_action_redo_disabled" : "topbar_action_redo_light_disabled", this, TOPBAR_ACTION_ICON_SIZE);
    m_redo_item                   = this->AddTool(wxID_REDO, "", redo_bitmap, _L("Redo"));
    m_redo_item->SetDisabledBitmap(redo_inactive_bitmap);

    addDipSeparator();
    m_upload_btn = AddTool(ID_UPLOAD3MF, wxEmptyString,
        upload_action_bitmap(this),
        _L("Upload to CrealityCloud"));
    m_upload_btn->SetDisabledBitmap(upload_action_bitmap(this, true));
    EnableTool(ID_UPLOAD3MF, false);

    // The fixed slot keeps a short filename visible even when the stretch spacers shrink.
    addDipSpacer(TOPBAR_TITLE_GAP_DIP);
    m_title_spacer_item = AddSpacer(0);
    AddStretchSpacer(1);

    ButtonsCtrl* pCtr = new ButtonsCtrl(this);
    pCtr->InsertPage(MainFrame::tpAICreation, _L("AI Creation"), false, "navigation_tools");
    pCtr->InsertPage(MainFrame::tpOnlineModel, _L("Online Models"), false, "navigation_online_models");

    pCtr->InsertPage(MainFrame::tp3DEditor, _L("Prepare"), false, "navigation_prepare");
    pCtr->InsertPage(MainFrame::tpPreview, _L("Preview"), false, "navigation_preview");
    pCtr->InsertPage(MainFrame::tpDeviceMgr, _L("Device"), false, "navigation_device");
    pCtr->InsertPage(MainFrame::tpFilamentMgr, _L("Filament Library"), false, "navigation_filament");
    if (!cxagent_hidden_switch_enabled() && cxagent_config_is_dev())
        set_cxagent_config_api_base(cxagent_restore_api_base(), true);
    pCtr->SetDevMode(cxagent_hidden_switch_enabled() && cxagent_config_is_dev());
    pCtr->RefreshColor();
    m_tabCtrol = pCtr;
    m_tabs_item = AddControl(pCtr);
    AddStretchSpacer(1);

    // Gaps act as the caption immediately. Buttons wait for a drag threshold.
#if defined(__WXMSW__) || defined(__WXGTK__)
    pCtr->Bind(wxEVT_LEFT_DOWN, &BBLTopbar::OnMouseLeftDown, this);
    pCtr->Bind(wxEVT_LEFT_DCLICK, &BBLTopbar::OnMouseLeftDClock, this);
#endif

    this->Bind(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED, [this](wxCommandEvent& evt) {
        SetSelection(static_cast<size_t>(evt.GetId()));
        
        wxCommandEvent e = wxCommandEvent(wxCUSTOMEVT_NOTEBOOK_SEL_CHANGED);
        e.SetId(evt.GetId());
        
        wxPostEvent(wxGetApp().tab_panel(), e);
        });

    addDipSpacer(TOPBAR_GROUP_GAP_DIP);
    m_account_item = AddTool(ID_LOGIN, wxEmptyString,
        create_scaled_bitmap(is_dark ? "topbar_account_login" : "topbar_account_login_light", this, TOPBAR_ROUND_ICON_SIZE), topbar_login_label());
    m_feedback_gap = AddSpacer(0);

    {
        wxBitmap feedback_bitmap = create_scaled_bitmap(is_dark ? "user_feedback" : "user_feedback_light", this, TOPBAR_ROUND_ICON_SIZE);
        wxBitmap feedback_disable_bitmap = create_scaled_bitmap("user_feedback_disable", this, TOPBAR_ROUND_ICON_SIZE);
        wxBitmap feedback_hover_bitmap = create_scaled_bitmap("user_feedback_hover", this, TOPBAR_ROUND_ICON_SIZE);
        m_feedback_item = this->AddTool(ID_FEEDBACK_BTN, "", feedback_bitmap, _L("User Feedback"));
        m_feedback_item->SetDisabledBitmap(feedback_disable_bitmap);
        m_feedback_item->SetHoverBitmap(feedback_hover_bitmap);
    }

#ifdef BBL_TOPBAR_HAS_WINDOW_BUTTONS
#ifdef __WXGTK__
    maximize_btn = nullptr;
    if (topbar_should_draw_window_buttons()) {
        // GNOME style: the buttons the desktop's layout asks for, in its order, drawn by BBLTopbarArt.
        const wxBitmap placeholder = gnome_window_control_placeholder(this);
        for (const int id : gnome_window_control_ids(ID_MINBTN, wxID_MAXIMIZE_FRAME, wxID_CLOSE_FRAME)) {
            wxAuiToolBarItem* control = this->AddTool(id, "", placeholder);
            if (id == wxID_MAXIMIZE_FRAME)
                maximize_btn = control;
        }
    }
#else
    if (topbar_should_draw_window_buttons()) {
        addDipSeparator();
        wxBitmap iconize_bitmap = create_scaled_bitmap(is_dark ? "topbar_min" : "topbar_min_light", this, TOPBAR_ACTION_ICON_SIZE);
        wxAuiToolBarItem* iconize_btn    = this->AddTool(ID_MINBTN, "", iconize_bitmap);

        addDipSpacer(TOPBAR_ACTION_GAP_DIP);
        maximize_bitmap = create_scaled_bitmap(is_dark ? "topbar_max" : "topbar_max_light", this, TOPBAR_ACTION_ICON_SIZE);
        window_bitmap = create_scaled_bitmap(is_dark ? "topbar_win" : "topbar_win_light", this, TOPBAR_ACTION_ICON_SIZE);
        if (m_frame->IsMaximized()) {
            maximize_btn = this->AddTool(wxID_MAXIMIZE_FRAME, "", window_bitmap);
        }
        else {
            maximize_btn = this->AddTool(wxID_MAXIMIZE_FRAME, "", maximize_bitmap);
        }

        addDipSpacer(TOPBAR_ACTION_GAP_DIP);
        wxBitmap close_bitmap = create_scaled_bitmap(is_dark ? "topbar_close" : "topbar_close_light", this, TOPBAR_ACTION_ICON_SIZE);
        wxAuiToolBarItem* close_btn    = this->AddTool(wxID_CLOSE_FRAME, "", close_bitmap, wxString("Models"));
        //AddDipSpacer(this, 5);
    }
#endif // __WXGTK__
#endif

    m_toolbar_h = parent->FromDIP(TOPBAR_HEIGHT_DIP);
    const int client_w = parent->GetClientSize().GetWidth();
    UpdateResponsiveLayout(client_w, true);
    SetSize(client_w, m_toolbar_h);
    
    this->Bind(wxEVT_MOUSE_CAPTURE_LOST, &BBLTopbar::OnMouseCaptureLost, this);
    this->Bind(wxEVT_MENU_CLOSE, &BBLTopbar::OnMenuClose, this);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnFileToolItem, this, ID_TOP_FILE_MENU);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnDropdownToolItem, this, ID_TOP_DROPDOWN_MENU);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnCalibToolItem, this, ID_CALIB);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnUpload3mf, this, ID_UPLOAD3MF);
    Bind(wxEVT_UPDATE_UI, [this](wxUpdateUIEvent& event) {
        const auto* plater = wxGetApp().plater();
        event.Enable(plater != nullptr && !plater->model().objects.empty() &&
                     (m_tabCtrol == nullptr || enabled_for_paint(*m_tabCtrol)));
    }, ID_UPLOAD3MF);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnIconize, this, ID_MINBTN);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnFullScreen, this, wxID_MAXIMIZE_FRAME);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnCloseFrame, this, wxID_CLOSE_FRAME);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnFeedback, this, ID_FEEDBACK_BTN);
    this->Bind(wxEVT_LEFT_DCLICK, &BBLTopbar::OnMouseLeftDClock, this);
    #if defined(WIN32) || defined(__WXGTK__)
    this->Bind(wxEVT_LEFT_DOWN, &BBLTopbar::OnMouseLeftDown, this);
    this->Bind(wxEVT_LEFT_UP, &BBLTopbar::OnMouseLeftUp, this);
    #endif
    //this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnOpenProject, this, wxID_OPEN);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnSaveProject, this, wxID_SAVE);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnRedo, this, wxID_REDO);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnUndo, this, wxID_UNDO);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnModelStoreClicked, this, ID_MODEL_STORE);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnPublishClicked, this, ID_PUBLISH);
    //this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnPreferences, this, ID_PREFERENCES);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnConfigRelate, this, ID_CONFIG_RELATE);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnLogo, this, ID_LOGO);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnDownMgr, this, ID_DOWNMANAGER);
    this->Bind(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, &BBLTopbar::OnLogin, this, ID_LOGIN);

    this->Bind(wxEVT_SIZE, &BBLTopbar::OnWindowResize, this);

    //Creality: relations
    // int mode = wxGetApp().app_config->get("role_type") != "0";
    // update_mode(mode);
    m_top_menu.Bind(
        wxEVT_MENU,
        [=](auto& e) {
            wxGetApp().open_config_relate();
            wxGetApp().plater()->get_current_canvas3D()->force_set_focus();
        },
        ID_CONFIG_RELATE);

    UpdateAccount(true);
    m_account_timer.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { UpdateAccount(); }, m_account_timer.GetId());
    m_account_timer.Start(500);
    ScheduleFileNameDisplayUpdate();
}

BBLTopbar::~BBLTopbar()
{
    m_account_timer.Stop();
    CloseAccountPopup();
    if (m_avatar_download)
        m_avatar_download->cancelled.store(true, std::memory_order_relaxed);
    if (m_avatar_worker.joinable())
        m_avatar_worker.join();
    m_file_menu_item = nullptr;
    m_dropdown_menu_item = nullptr;
    m_file_menu = nullptr;
}

void BBLTopbar::OnOpenProject(wxAuiToolBarEvent& event)
{
    MainFrame* main_frame = dynamic_cast<MainFrame*>(m_frame);
    Plater* plater = main_frame->plater();
    plater->load_project();
}

void BBLTopbar::show_publish_button(bool show)
{
    //this->EnableTool(m_publish_item->GetId(), show);
    //Refresh();
}

void BBLTopbar::OnSaveProject(wxAuiToolBarEvent& event)
{
    MainFrame* main_frame = dynamic_cast<MainFrame*>(m_frame);
    if (!main_frame || !main_frame->can_save())
        return;
    Plater* plater = main_frame->plater();
    plater->save_project(false, FT_PROJECT);
    EnableSaveItem(false);
}

void BBLTopbar::EnableSaveItem(bool enable)
{
    if (m_save_project_item && GetToolEnabled(m_save_project_item->GetId()) != enable) {
        this->EnableTool(m_save_project_item->GetId(), enable);
        Refresh();
    }
}
void BBLTopbar::EnableUndoItem(bool enable)
{
    if (m_undo_item && GetToolEnabled(m_undo_item->GetId()) != enable) {
        this->EnableTool(m_undo_item->GetId(), enable);
        Refresh();
    }
}

void BBLTopbar::EnableRedoItem(bool enable)
{
    if (m_redo_item && GetToolEnabled(m_redo_item->GetId()) != enable) {
        this->EnableTool(m_redo_item->GetId(), enable);
        Refresh();
    }
}
void BBLTopbar::OnUndo(wxAuiToolBarEvent& event)
{
    MainFrame* main_frame = dynamic_cast<MainFrame*>(m_frame);
    Plater* plater = main_frame->plater();
    plater->undo();
}

void BBLTopbar::OnRedo(wxAuiToolBarEvent& event)
{
    MainFrame* main_frame = dynamic_cast<MainFrame*>(m_frame);
    Plater* plater = main_frame->plater();
    plater->redo();
}

void BBLTopbar::EnableUpload3mf()
{
    if (m_upload_btn == nullptr)
        return;
    const auto* plater = wxGetApp().plater();
    const bool enabled = plater != nullptr && !plater->model().objects.empty() &&
                         (m_tabCtrol == nullptr || enabled_for_paint(*m_tabCtrol));
    if (GetToolEnabled(ID_UPLOAD3MF) != enabled) {
        EnableTool(ID_UPLOAD3MF, enabled);
        Refresh(false);
    }
}
bool BBLTopbar::GetSaveProjectItemEnabled()
{
    if(nullptr != m_save_project_item)
        return GetToolEnabled(m_save_project_item->GetId());
    return true;
}
void BBLTopbar::EnableUndoRedoItems()
{
    this->EnableTool(m_undo_item->GetId(), true);
    this->EnableTool(m_redo_item->GetId(), true);
    this->EnableTool(m_save_project_item->GetId(), true);
    if (nullptr!= m_calib_item)
        this->EnableTool(m_calib_item->GetId(), true);
    Refresh();
}

void BBLTopbar::DisableUndoRedoItems()
{
    this->EnableTool(m_undo_item->GetId(), false);
    this->EnableTool(m_redo_item->GetId(), false);
    this->EnableTool(m_save_project_item->GetId(), false);
    if (nullptr != m_calib_item)
        this->EnableTool(m_calib_item->GetId(), false);
    Refresh();
}

void BBLTopbar::DisableGuideModeItems()
{
    bool res = this->GetToolEnabled(logo_item->GetId());
    if (!res) {
        logo_item->SetUserData(0);   
    }
       
    res = this->GetToolEnabled(m_file_menu_item->GetId());
    if (!res) {
        m_file_menu_item->SetUserData(0);
    }
    
    res = this->GetToolEnabled(m_dropdown_menu_item->GetId());
    if (!res) {
        m_dropdown_menu_item->SetUserData(0);
    }
    if(tool_item)
    {
        res = this->GetToolEnabled(tool_item->GetId());
        if (!res) {
            tool_item->SetUserData(0);
        }
    }

    res = this->GetToolEnabled(m_save_project_item->GetId());
    if (!res) {
        m_save_project_item->SetUserData(0);
    }

    //res = this->GetToolEnabled(m_preference_item->GetId());
    //if (!res) {
    //    m_preference_item->SetUserData(0);
    //}

    res = this->GetToolEnabled(m_undo_item->GetId());
    if (!res) {
        m_undo_item->SetUserData(0);
    }
    
    res = this->GetToolEnabled(m_redo_item->GetId());
    if (!res) {
        m_redo_item->SetUserData(0);
    }

    this->EnableTool(logo_item->GetId(), false);
    this->EnableTool(m_file_menu_item->GetId(), false);
    this->EnableTool(m_dropdown_menu_item->GetId(), false);
    if(tool_item)
        this->EnableTool(tool_item->GetId(), false);
    this->EnableTool(m_save_project_item->GetId(), false);
    //this->EnableTool(m_preference_item->GetId(), false);
    this->EnableTool(m_undo_item->GetId(), false);
    this->EnableTool(m_redo_item->GetId(), false);
    m_tabCtrol->Enable(false);
    m_title_enabled = false;
    if (m_upload_btn)
        EnableTool(ID_UPLOAD3MF, false);

    Refresh();
}


#ifdef __APPLE__
void BBLTopbar::DisableGuideModeItemsMac()
{
    // Only touch the row buttons and tab control to avoid mac-specific crashes.
    if (tool_item)
        this->EnableTool(tool_item->GetId(), false); // Open project
    if (m_save_project_item)
        this->EnableTool(m_save_project_item->GetId(), false); // Save project
    if (m_preference_item)
        this->EnableTool(m_preference_item->GetId(), false); // Preferences
    if (m_undo_item)
        this->EnableTool(m_undo_item->GetId(), false); // Undo
    if (m_redo_item)
        this->EnableTool(m_redo_item->GetId(), false); // Redo
    if (m_tabCtrol)
        m_tabCtrol->Enable(false); // Tabs: Prepare/Preview/Device
    Refresh();
}

void BBLTopbar::EnableGuideModeItemsMac()
{
    if (tool_item)
        this->EnableTool(tool_item->GetId(), true);
    if (m_save_project_item)
        this->EnableTool(m_save_project_item->GetId(), true);
    if (m_preference_item)
        this->EnableTool(m_preference_item->GetId(), true);
    if (m_undo_item)
        this->EnableTool(m_undo_item->GetId(), true);
    if (m_redo_item)
        this->EnableTool(m_redo_item->GetId(), true);
    if (m_tabCtrol)
        m_tabCtrol->Enable(true);
    Refresh();
}
#endif

void BBLTopbar::EnableGuideModeItems()
{
    if (logo_item->GetUserData() != 0)
        logo_item->SetUserData(-1);
    if (m_file_menu_item->GetUserData() != 0)
        m_file_menu_item->SetUserData(-1);
    if (m_dropdown_menu_item->GetUserData() != 0)
        m_dropdown_menu_item->SetUserData(-1);
    if (tool_item&&tool_item->GetUserData() != 0)
        tool_item->SetUserData(-1);
    if (m_save_project_item->GetUserData() != 0)
        m_save_project_item->SetUserData(-1);
    //if (m_preference_item->GetUserData() != 0)
    //    m_preference_item->SetUserData(-1);
    if (m_undo_item->GetUserData() != 0)
        m_undo_item->SetUserData(-1);
    if (m_redo_item->GetUserData() != 0)
        m_redo_item->SetUserData(-1);

    this->EnableTool(logo_item->GetId(), true);
    this->EnableTool(m_file_menu_item->GetId(), true);
    this->EnableTool(m_dropdown_menu_item->GetId(), true);
    if(tool_item)
        this->EnableTool(tool_item->GetId(), true);
    this->EnableTool(m_save_project_item->GetId(), true);
    //this->EnableTool(m_preference_item->GetId(), true);
    this->EnableTool(m_undo_item->GetId(), true);
    this->EnableTool(m_redo_item->GetId(), true);

    m_tabCtrol->Enable(true);
    m_title_enabled = true;
    EnableUpload3mf();

    Refresh();
}

void BBLTopbar::DisableTabs()
{
    if (m_tabCtrol)
        m_tabCtrol->Enable(false);
    Refresh();
}
void BBLTopbar::EnableTabs()
{
    if (m_tabCtrol)
        m_tabCtrol->Enable(true);
    Refresh();
}

void BBLTopbar::SaveNormalRect()
{
    m_normalRect = m_frame->GetRect();
}

void BBLTopbar::ShowCalibrationButton(bool show)
{
    if (nullptr != m_calib_item)
        m_calib_item->GetSizerItem()->Show(show);

    m_sizer->Layout();
    if (!show && nullptr != m_calib_item)
        m_calib_item->GetSizerItem()->SetDimension({-1000, 0}, {0, 0});
    Refresh();
}

void BBLTopbar::SetSelection(size_t index)
{
    // Reflect the selected page only. Calling OnLogo here would re-enter a vetoed tab change.
    const bool home = index == MainFrame::tpHome;
#if !CUSTOM_CXCLOUD
    if (home)
        return;
#endif
    if (auto* item = FindTool(ID_LOGO)) {
        const int state = item->GetState();
        if (home || item->GetUserData() == HOME_BTN_CODE_CHECKED || (state & wxAUI_BUTTON_STATE_CHECKED)) {
            item->SetUserData(home ? HOME_BTN_CODE_CHECKED : HOME_BTN_CODE_UNCHECKED);
            item->SetState(home ? state | wxAUI_BUTTON_STATE_CHECKED : state & ~wxAUI_BUTTON_STATE_CHECKED);
            RefreshRect(GetToolRect(ID_LOGO), false);
        }
    }
    if (auto* buttons = dynamic_cast<ButtonsCtrl*>(m_tabCtrol))
        buttons->SetSelection(home ? -1 : static_cast<int>(index));
}

void BBLTopbar::update_mode(int mode)
{
    if (mode == 0) 
    {
#ifdef __APPLE__
        this->EnableTool(ID_CONFIG_RELATE, false);
        this->GetParent()->Layout();
        return;
#endif
        m_top_menu.Remove(ID_CONFIG_RELATE);
        m_relationsItem = NULL;
    } 
    else if (mode == 1) 
    {
#ifdef __APPLE__
        this->EnableTool(ID_CONFIG_RELATE, true);
        this->GetParent()->Layout();
        return;
#endif
        if (m_relationsItem)
            return;

        bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
        m_top_menu.Remove(ID_CONFIG_RELATE);
        m_relationsItem = m_top_menu.Append(ID_CONFIG_RELATE, _L("Relations"));
        //m_relationsItem->SetBitmap(create_scaled_bitmap(is_dark ? "config_relate" : "config_relate_light", this, TOPBAR_ICON_SIZE));   
    }
}

void BBLTopbar::OnModelStoreClicked(wxAuiToolBarEvent& event)
{
    //GUI::wxGetApp().load_url(wxString(wxGetApp().app_config->get_web_host_url() + MODEL_STORE_URL));
}

void BBLTopbar::OnPublishClicked(wxAuiToolBarEvent& event)
{
    if (!wxGetApp().getAgent()) {
        BOOST_LOG_TRIVIAL(info) << "publish: no agent";
        return;
    }

    //no more check
    //if (GUI::wxGetApp().plater()->model().objects.empty()) return;

#ifdef ENABLE_PUBLISHING
    wxGetApp().plater()->show_publish_dialog();
#endif
    wxGetApp().open_publish_page_dialog();
}

void BBLTopbar::OnPreferences(wxAuiToolBarEvent& evt) 
{ 
    wxGetApp().open_preferences();
    wxGetApp().plater()->get_current_canvas3D()->force_set_focus();
}

void BBLTopbar::OnConfigRelate(wxAuiToolBarEvent& evt)
{
    wxGetApp().open_config_relate();
    wxGetApp().plater()->get_current_canvas3D()->force_set_focus();
}
    
void BBLTopbar::OnLogo(wxAuiToolBarEvent& evt) 
{ 
#if CUSTOM_CXCLOUD
    if (evt.GetId() == ID_LOGO) {
        AnalyticsEventPayload payload;
        payload.type = AnalyticsDataEventType::ANALYTICS_TAB_HOME;
        AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
    }
    wxGetApp().mainframe->select_tab(MainFrame::tpHome);
#endif
}

void BBLTopbar::OnDownMgr(wxAuiToolBarEvent& evt) {}

void BBLTopbar::CloseAccountPopup()
{
    if (m_account_popup) {
        m_account_popup->Dismiss();
        m_account_popup->Destroy();
        m_account_popup = nullptr;
    }
}

void BBLTopbar::UpdateAccount(bool force)
{
    if (!m_account_item || m_responsive_layout_busy)
        return;
    const auto& user = wxGetApp().get_user();
    const bool logged_in = user.bLogin;
    const bool expired = logged_in && wxGetApp().login_session_expired();
    const std::string user_id = logged_in ? user.userId : std::string();
    const std::string name = logged_in ? user.nickName : std::string();
    const std::string url = logged_in ? user.avatar : std::string();
    const std::string key = user_id + "\n" + url;
    const bool account_changed = logged_in != m_account_logged_in || expired != m_account_expired ||
                                 user_id != m_account_id || name != m_account_name || url != m_account_avatar_url;
    bool redraw = force || account_changed;
    if (account_changed) {
        CloseAccountPopup();
        if (user_id != m_account_id || url != m_account_avatar_url || !logged_in) {
            m_account_avatar = wxImage();
            if (m_avatar_download)
                m_avatar_download->cancelled.store(true, std::memory_order_relaxed);
        }
        m_account_logged_in = logged_in;
        m_account_expired = expired;
        m_account_id = user_id;
        m_account_name = name;
        m_account_avatar_url = url;
        if (!logged_in)
            m_avatar_requested_key.clear();
    }
    if (m_avatar_download && m_avatar_download->complete.load(std::memory_order_acquire)) {
        if (m_avatar_worker.joinable())
            m_avatar_worker.join();
        if (logged_in && m_avatar_download->key == key && !m_avatar_download->body.empty()) {
            wxMemoryInputStream stream(m_avatar_download->body.data(), m_avatar_download->body.size());
            wxImage image(stream, wxBITMAP_TYPE_ANY);
            if (image.IsOk()) {
                m_account_avatar = image;
                if (auto* popup = dynamic_cast<TopbarAccountPopup*>(m_account_popup))
                    popup->UpdateAvatar(image);
                redraw = true;
            }
        }
        m_avatar_download.reset();
    }
    if (logged_in && !url.empty() && !m_avatar_download && m_avatar_requested_key != key &&
        (url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0)) {
        m_avatar_requested_key = key;
        m_avatar_download = std::make_shared<TopbarAvatarDownload>();
        m_avatar_download->key = key;
        auto result = m_avatar_download;
        // Workers own only their result, never UI pointers or account credentials.
        m_avatar_worker = std::thread([result, url]() {
            try {
                Slic3r::Http::get(url).timeout_connect(3).timeout_max(5).size_limit(2 * 1024 * 1024)
                    .on_progress([result](Slic3r::Http::Progress, bool& cancel) {
                        cancel = result->cancelled.load(std::memory_order_relaxed);
                    })
                    .on_complete([result](std::string body, unsigned) { result->body = std::move(body); })
                    .perform_sync();
            } catch (...) {
                // The supplied user icon remains visible if the image is unavailable.
            }
            result->complete.store(true, std::memory_order_release);
        });
    }
    if (!redraw)
        return;
    m_account_item->SetShortHelp(expired ? topbar_expired_label()
        : logged_in ? from_u8(name.empty() ? user_id : name) : topbar_login_label());
    const wxBitmap bitmap = logged_in ? topbar_avatar_bitmap(this, m_account_avatar, TOPBAR_CONTROL_SIZE_DIP) :
        create_scaled_bitmap(wxGetApp().dark_mode() ? "topbar_account_login" : "topbar_account_login_light", this, TOPBAR_ROUND_ICON_SIZE);
    m_account_item->SetBitmap(bitmap);
    m_account_item->SetHoverBitmap(bitmap);
    if (force || account_changed) {
        UpdateResponsiveLayout(GetClientSize().GetWidth(), true);
        ScheduleFileNameDisplayUpdate();
    }
    Refresh();
}

void BBLTopbar::OnLogin(wxAuiToolBarEvent& evt)
{
    UpdateAccount();
    if (!wxGetApp().is_login()) {
        wxGetApp().request_login();
        return;
    }
    if (m_account_popup && m_account_popup->IsShown()) {
        CloseAccountPopup();
        return;
    }
    CloseAccountPopup();
    const auto& user = wxGetApp().get_user();
    const wxString name = from_u8(user.nickName.empty() ? user.userId : user.nickName);
    const bool expired = wxGetApp().login_session_expired();
    auto* popup = new TopbarAccountPopup(this, name, from_u8(user.userId), m_account_avatar, expired, [this, expired]() {
        CallAfter([expired]() {
            auto& app = wxGetApp();
            if (expired) {
                if (app.login_session_expired())
                    app.request_login();
                return;
            }
            // Reuse the same community-store logout as the existing Account page.
            if (app.mainframe && app.mainframe->m_webview)
                app.mainframe->m_webview->RunScript("if (window.$store) window.$store.logout();");
        });
    });
    m_account_popup = popup;
    const wxRect anchor = GetToolRect(ID_LOGIN);
    popup->PopupAt(wxRect(ClientToScreen(anchor.GetTopLeft()), anchor.GetSize()));
}

void BBLTopbar::OnFeedback(wxAuiToolBarEvent& evt)
{
    AnalyticsEventPayload payload;
    payload.type = AnalyticsDataEventType::ANALYTICS_GOTO_SUPPORT;
    payload.data["entry"] = "toolbar";
    AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
    AnalyticsDataUploadManager::uploadSlice822ClickEvent("user_feedback",2);
    try {
        wxLaunchDefaultBrowser(user_feedback_website(), wxBROWSER_NEW_WINDOW);
    } catch (...) {
        // Fallback: ignore errors silently
    }
}

void BBLTopbar::SetFileMenu(wxMenu* file_menu)
{
    m_file_menu = file_menu;
}

void BBLTopbar::AddDropDownSubMenu(wxMenu* sub_menu, const wxString& title)
{
    if (title == _L("Help"))
    {
        m_helpItem = sub_menu;
    }
    m_top_menu.AppendSubMenu(sub_menu, title);
}

void BBLTopbar::AddDropDownMenuItem(wxMenuItem* menu_item)
{
    m_top_menu.Append(menu_item);
}

wxMenu* BBLTopbar::GetTopMenu()
{
    return &m_top_menu;
}

wxMenu* BBLTopbar::GetCalibMenu()
{
    return &m_calib_menu;
}

void BBLTopbar::SetTitle(wxString title)
{
    UpdateFileNameDisplay(title);
    Update();
}

void BBLTopbar::SetMaximizedSize()
{
#ifndef __APPLE__
    int count = ++m_set_maximized_size_count;
    
    if (count > 1) {
        BOOST_LOG_TRIVIAL(error) << "SetMaximizedSize() REENTRANCY DETECTED! count=" << count;
        boost::log::core::get()->flush();
    }
    
    if (maximize_btn && maximize_bitmap.IsOk())
        maximize_btn->SetBitmap(maximize_bitmap);
#ifdef __WXGTK__
    Refresh(); // the maximize/restore glyph follows the window state
#endif
    
    ScheduleFileNameDisplayUpdate();
    --m_set_maximized_size_count;
#endif
}

void BBLTopbar::SetWindowSize()
{
#ifndef __APPLE__
if (maximize_btn && window_bitmap.IsOk())
    maximize_btn->SetBitmap(window_bitmap);
#ifdef __WXGTK__
    Refresh(); // the maximize/restore glyph follows the window state
#endif
	ScheduleFileNameDisplayUpdate();
#endif
}

void BBLTopbar::UpdateResponsiveLayout(int width, bool rebuild_metrics)
{
    if (m_responsive_layout_busy || !m_tabCtrol || !m_feedback_gap)
        return;

    m_responsive_layout_busy = true;
    auto* buttons = static_cast<ButtonsCtrl*>(m_tabCtrol);
    const auto apply_layout = [this, buttons](TopbarLayout layout, int extra_per_tab = 0) {
        buttons->SetLayout(layout, extra_per_tab);
        m_tabs_item->SetMinSize(buttons->GetMinSize());

        // Keep the feedback tool ID and handlers, but remove the hit target and
        // its leading gap together. The separator has its own independent gap.
        const bool feedback = topbar_shows_feedback(layout);
        m_feedback_gap->SetSpacerPixels(feedback ? FromDIP(TOPBAR_ACTION_GAP_DIP) : 0);
        m_feedback_item->SetKind(feedback ? wxITEM_NORMAL : m_title_spacer_item->GetKind());
        m_feedback_item->SetSpacerPixels(0);

        int title_width = 0;
        if (topbar_shows_title(layout)) {
            wxClientDC dc(this);
            dc.SetFont(Label::Body_14);
            title_width = std::max(FromDIP(TOPBAR_TITLE_MIN_WIDTH),
                                   dc.GetTextExtent(_L("Untitled")).x + FromDIP(TOPBAR_TITLE_RIGHT_PADDING));
        }
        m_title_spacer_item->SetSpacerPixels(title_width);
        Realize();
        return m_sizer->GetMinSize().x;
    };
    if (rebuild_metrics || m_layout_widths.normal == 0) {
        // Measure the complete row with the active language, DPI and window controls.
        m_layout_widths.normal        = apply_layout(TopbarLayout::Normal);
        m_layout_widths.no_feedback   = apply_layout(TopbarLayout::NoFeedback);
        m_layout_widths.no_title      = apply_layout(TopbarLayout::NoTitle);
        m_layout_widths.filament_menu = apply_layout(TopbarLayout::FilamentMenu);
        m_layout_widths.compact       = apply_layout(TopbarLayout::Compact);
        m_layout_widths.overflow      = apply_layout(TopbarLayout::Overflow);
        rebuild_metrics = true;
    }

    const TopbarLayout layout = m_layout_widths.layout_for(width);
    const int extra_per_tab = layout == TopbarLayout::Compact ? buttons->CompactExtra(width - m_layout_widths.compact) : 0;
    if (rebuild_metrics || layout != m_toolbar_layout || extra_per_tab != buttons->GetExtraPerTab()) {
        apply_layout(layout, extra_per_tab);
        m_toolbar_layout = layout;
        InvalidateBestSize();
        // MainFrame uses this minimum for window tracking. Full-length translated
        // labels must not prevent the user from shrinking to the icon layout.
        SetMinSize(wxSize(m_layout_widths.overflow, m_toolbar_h));
        SetMaxSize(wxSize(-1, m_toolbar_h));
        Refresh();
    }
    m_responsive_layout_busy = false;
}

void BBLTopbar::UpdateToolbarWidth(int width)
{
    CloseAccountPopup();
    UpdateResponsiveLayout(width);
    this->SetSize(width, m_toolbar_h);
    UpdateFileNameDisplay();
    ScheduleFileNameDisplayUpdate();
}

void BBLTopbar::Rescale(bool isResize) {
    CloseAccountPopup();
    UpdateAccount(true);
    int em = em_unit(this);
    //auto  = [=](int x) {return x * em_unit(this) / 10; };
    wxAuiToolBarItem* item;
    bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
    SetBackgroundColour(title_bar_base_colour(is_dark));
    // wxWidgets 3.3 caches the toolbar background bitmap. The Preferences
    // dark-mode toggle does not send a system colour event to this toolbar,
    // so Refresh()/Realize() alone would keep painting the previous theme.
    wxSysColourChangedEvent colour_event;
    wxAuiToolBar::OnSysColourChanged(colour_event);
    if (isResize) {
        m_toolbar_h = m_frame->FromDIP(TOPBAR_HEIGHT_DIP);
        SetMargins(0, FromDIP(TOPBAR_GROUP_GAP_DIP), 0, 0);
        SetToolBorderPadding(FromDIP(2));
        SetToolSeparation(1);
    }
    item = this->FindTool(ID_LOGO);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_home" : "topbar_home_light", this, TOPBAR_LOGO_SIZE));
    item->SetHoverBitmap(create_scaled_bitmap("topbar_home_hover", this, TOPBAR_LOGO_SIZE));
#ifndef __APPLE__
    item = this->FindTool(ID_TOP_FILE_MENU);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "file_down" : "file_down_light", this, TOPBAR_FILE_ICON_SIZE_DIP));
    item = this->FindTool(ID_TOP_DROPDOWN_MENU);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_action_more" : "topbar_action_more_light", this, TOPBAR_ACTION_ICON_SIZE));
#endif
    //item = this->FindTool(wxID_OPEN);
    //item->SetBitmap(create_scaled_bitmap(is_dark ? "open_file" : "open_file_light", this, (TOPBAR_ICON_SIZE)));

    item = this->FindTool(wxID_SAVE);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_action_save" : "topbar_action_save_light", this, TOPBAR_ACTION_ICON_SIZE));
    item->SetDisabledBitmap(create_scaled_bitmap(is_dark ? "topbar_action_save_disabled" : "topbar_action_save_light_disabled", this, TOPBAR_ACTION_ICON_SIZE));

    //item = this->FindTool(ID_PREFERENCES);
    //item->SetBitmap(create_scaled_bitmap(is_dark ? "preferences" : "preferences_light", this, (TOPBAR_ICON_SIZE)));

#ifdef __APPLE__
     item = this->FindTool(ID_CONFIG_RELATE);
     if (item)
         item->SetBitmap(create_scaled_bitmap(is_dark ? "config_relate" : "config_relate_light", this, TOPBAR_ICON_SIZE));
     if (m_relationsItem)
         m_relationsItem->SetBitmap(create_scaled_bitmap(is_dark ? "config_relate" : "config_relate_light", this, (TOPBAR_ICON_SIZE)));
#endif
    item = this->FindTool(wxID_UNDO);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_action_undo" : "topbar_action_undo_light", this, TOPBAR_ACTION_ICON_SIZE));
    item->SetDisabledBitmap(create_scaled_bitmap(is_dark ? "topbar_action_undo_disabled" : "topbar_action_undo_light_disabled", this, TOPBAR_ACTION_ICON_SIZE));

    item = this->FindTool(wxID_REDO);
    item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_action_redo" : "topbar_action_redo_light", this, TOPBAR_ACTION_ICON_SIZE));
    item->SetDisabledBitmap(create_scaled_bitmap(is_dark ? "topbar_action_redo_disabled" : "topbar_action_redo_light_disabled", this, TOPBAR_ACTION_ICON_SIZE));

//     item = this->FindTool(ID_CALIB);
//     item->SetBitmap(create_scaled_bitmap("calib_sf", nullptr, TOPBAR_ICON_SIZE));
//     item->SetDisabledBitmap(create_scaled_bitmap("calib_sf_inactive", nullptr, TOPBAR_ICON_SIZE));

    /*item = this->FindTool(ID_PUBLISH);
    item->SetBitmap(create_scaled_bitmap("topbar_publish", this, TOPBAR_ICON_SIZE));
    item->SetDisabledBitmap(create_scaled_bitmap("topbar_publish_disable", nullptr, TOPBAR_ICON_SIZE));*/

    /*item = this->FindTool(ID_MODEL_STORE);
    item->SetBitmap(create_scaled_bitmap("topbar_store", this, TOPBAR_ICON_SIZE));
    */
#if defined(BBL_TOPBAR_HAS_WINDOW_BUTTONS) && !defined(__WXGTK__) // GTK draws them in BBLTopbarArt, in the current colours
    if (topbar_should_draw_window_buttons()) {
        item = this->FindTool(ID_MINBTN);
        if (item)
            item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_min" : "topbar_min_light", this, TOPBAR_ACTION_ICON_SIZE));
        item = this->FindTool(wxID_MAXIMIZE_FRAME);
        maximize_bitmap = create_scaled_bitmap(is_dark ? "topbar_max" : "topbar_max_light", this, TOPBAR_ACTION_ICON_SIZE);
        window_bitmap   = create_scaled_bitmap(is_dark ? "topbar_win" : "topbar_win_light", this, TOPBAR_ACTION_ICON_SIZE);
        if (item && m_frame->IsMaximized()) {
            item->SetBitmap(window_bitmap);
        }
        else if (item) {
            item->SetBitmap(maximize_bitmap);
        }

        item = this->FindTool(wxID_CLOSE_FRAME);
        if (item)
            item->SetBitmap(create_scaled_bitmap(is_dark ? "topbar_close" : "topbar_close_light", this, TOPBAR_ACTION_ICON_SIZE));
    }
#endif
    // Update User Feedback button bitmaps to match current theme
    {
        wxAuiToolBarItem* feedback_item = this->FindTool(ID_FEEDBACK_BTN);
        if (feedback_item) {
            wxBitmap feedback_bitmap         = create_scaled_bitmap(is_dark ? "user_feedback" : "user_feedback_light", this, TOPBAR_ROUND_ICON_SIZE);
            wxBitmap feedback_disable_bitmap = create_scaled_bitmap("user_feedback_disable", this, TOPBAR_ROUND_ICON_SIZE);
            wxBitmap feedback_hover_bitmap   = create_scaled_bitmap("user_feedback_hover", this, TOPBAR_ROUND_ICON_SIZE);
            feedback_item->SetBitmap(feedback_bitmap);
            feedback_item->SetDisabledBitmap(feedback_disable_bitmap);
            feedback_item->SetHoverBitmap(feedback_hover_bitmap);
        }
    }
    if (m_tabCtrol) {
        ButtonsCtrl* pCtr = dynamic_cast<ButtonsCtrl*>(m_tabCtrol);
        pCtr->RefreshColor();
    }

    //refresh layout
    if (isResize)
    {

        // Update spacer sizes based on stored logical DIP values.
        for (auto& pair : m_spacer_items) {
            if (pair.first) {
                pair.first->SetSpacerPixels(FromDIP(pair.second));
            }
        }
    }

    if (m_upload_btn) {
        m_upload_btn->SetBitmap(upload_action_bitmap(this));
        m_upload_btn->SetDisabledBitmap(upload_action_bitmap(this, true));
    }
    // Rebuild metrics after font, bitmap or DPI changes, preserving the available width.
    const int width = GetClientSize().GetWidth();
    UpdateResponsiveLayout(width, true);
    SetSize(width, m_toolbar_h);
    Layout();
    Refresh();
    UpdateFileNameDisplay();
    Update();
}

void BBLTopbar::OnIconize(wxAuiToolBarEvent& event)
{
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " start";  
#ifdef __WXMSW__
    ::SendMessage((HWND) m_frame->GetHandle(), WM_SYSCOMMAND, SC_MINIMIZE, 0);
#else
    m_frame->Iconize();
#endif
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " end";

    boost::log::core::get()->flush();
}

void BBLTopbar::OnUpload3mf(wxAuiToolBarEvent& event)
{
    if (!IsEnabled() || (m_tabCtrol && !m_tabCtrol->IsEnabled()))
        return;
    const auto* plater = wxGetApp().plater();
    if (plater == nullptr || plater->model().objects.empty())
        return;
    wxGetApp().open_upload_3mf();
}



void BBLTopbar::OnFullScreen(wxAuiToolBarEvent&)
{
    const bool maximize = !m_frame->IsMaximized();
    if (maximize)
        m_normalRect = m_frame->GetRect();
    m_frame->Maximize(maximize);
}

void BBLTopbar::OnCloseFrame(wxAuiToolBarEvent& event)
{
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " start";   
    m_frame->Close();
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " end";

    boost::log::core::get()->flush();
}

void BBLTopbar::OnMouseLeftDClock(wxMouseEvent& mouse)
{
    wxPoint mouse_pos = ::wxGetMousePosition();
    // check whether mouse is not on any tool item
    const auto* item = FindToolByCurrentPosition();
    if (item && item != m_tabs_item && item->GetId() > 0) {
        mouse.Skip();
        return;
    }
#ifdef __W1XMSW__
    ::PostMessage((HWND) m_frame->GetHandle(), WM_NCLBUTTONDBLCLK, HTCAPTION, MAKELPARAM(mouse_pos.x, mouse_pos.y));
    return;
#endif //  __WXMSW__

    wxAuiToolBarEvent evt;
    OnFullScreen(evt);
}

#ifdef __WXMSW__
static void show_topbar_command_menu(wxAuiToolBar& toolbar, int tool, wxMenu& menu)
{
    const wxRect button = toolbar.GetToolRect(tool);
    const wxRect anchor(toolbar.ClientToScreen(button.GetTopLeft()), button.GetSize());
    wxWeakRef<wxAuiToolBar> live_toolbar(&toolbar);
    toolbar.SetToolSticky(tool, true);
    GUI::ShowCommandMenu(*toolbar.GetParent(), menu, anchor, topbar_label_font(*wxNORMAL_FONT, &toolbar, 13));
    if (live_toolbar && !live_toolbar->IsBeingDeleted())
        live_toolbar->SetToolSticky(tool, false);
}
#endif

void BBLTopbar::OnFileToolItem(wxAuiToolBarEvent& evt)
{
    wxAuiToolBar* tb = static_cast<wxAuiToolBar*>(evt.GetEventObject());

#ifdef __WXMSW__
    if (m_file_menu)
        show_topbar_command_menu(*tb, evt.GetId(), *m_file_menu);
#else
    tb->SetToolSticky(evt.GetId(), true);

    if (!m_skip_popup_file_menu) {
        GetParent()->PopupMenu(m_file_menu, wxPoint(FromDIP(1), this->GetSize().GetHeight() - 2));
    }
    else {
        m_skip_popup_file_menu = false;
    }

    // make sure the button is "un-stuck"
    tb->SetToolSticky(evt.GetId(), false);
#endif
}

void BBLTopbar::OnDropdownToolItem(wxAuiToolBarEvent& evt)
{
    wxAuiToolBar* tb = static_cast<wxAuiToolBar*>(evt.GetEventObject());

    if (m_helpItem)
    {
        auto         guideItem = m_helpItem->FindItem(wxID_FIND);
        ButtonsCtrl* pCtr      = dynamic_cast<ButtonsCtrl*>(m_tabCtrol);
        int          index     = pCtr->GetSelection();
        if (guideItem)
            guideItem->Enable(index == 1);
    }

#ifdef __WXMSW__
    show_topbar_command_menu(*tb, evt.GetId(), m_top_menu);
#else
    tb->SetToolSticky(evt.GetId(), true);
    if (!m_skip_popup_dropdown_menu) {
        GetParent()->PopupMenu(&m_top_menu, wxPoint(FromDIP(1), this->GetSize().GetHeight() - 2));
    }
    else {
        m_skip_popup_dropdown_menu = false;
    }

    // make sure the button is "un-stuck"
    tb->SetToolSticky(evt.GetId(), false);
#endif
}

void BBLTopbar::OnCalibToolItem(wxAuiToolBarEvent &evt)
{
    wxAuiToolBar *tb = static_cast<wxAuiToolBar *>(evt.GetEventObject());

    tb->SetToolSticky(evt.GetId(), true);

    if (!m_skip_popup_calib_menu) {
        auto rec = this->GetToolRect(ID_CALIB);
        GetParent()->PopupMenu(&m_calib_menu, wxPoint(rec.GetLeft(), this->GetSize().GetHeight() - 2));
    } else {
        m_skip_popup_calib_menu = false;
    }

    // make sure the button is "un-stuck"
    tb->SetToolSticky(evt.GetId(), false);
}

void BBLTopbar::OnMouseLeftDown(wxMouseEvent& event)
{
    auto* source = dynamic_cast<wxWindow*>(event.GetEventObject());
    if (!source) {
        // Button forwards Space and Enter as synthetic mouse events.
        event.Skip();
        return;
    }
    const wxPoint mouse_pos = source->ClientToScreen(event.GetPosition());
    const wxPoint frame_pos = m_frame->GetScreenPosition();
    m_delta = mouse_pos - frame_pos;

    auto* button = dynamic_cast<NavigationButton*>(source);
    const wxPoint client_pos = ScreenToClient(mouse_pos);
    wxAuiToolBarItem* item = FindToolByPosition(client_pos.x, client_pos.y);
    const bool is_action_tool = item && item != m_tabs_item && item->GetId() > 0;
    if (!button && !is_action_tool)
    {
#ifdef __WXGTK__
        if (begin_wayland_frame_move(m_frame, event))
            return;
#endif
#ifdef __WXMSW__
        if (HasCapture())
            ReleaseMouse();
        ::ReleaseCapture();
        ::SendMessage((HWND) m_frame->GetHandle(), WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(mouse_pos.x, mouse_pos.y));
        return;
#endif //  __WXMSW__
        CaptureMouse();
        event.Skip();
        return;
    }

    // wxAuiToolBar dispatches wxEVT_AUITOOLBAR_TOOL_DROPDOWN on LEFT_DOWN.
    // Consume that down event and defer the action until a matching LEFT_UP,
    // so the same gesture can still become a window drag.
    m_child_drag_candidate = true;
    m_child_drag_source = button ? source : this;
    m_child_drag_start_screen = mouse_pos;
    if (!m_child_drag_source->HasCapture())
        m_child_drag_source->CaptureMouse();
    if (!button)
        SetHoverItem(item);
    m_child_drag_source->Refresh(false);
}

bool BBLTopbar::IsActionPressed(const wxRect& rect, const wxPoint& pointer) const
{
    return m_child_drag_candidate && m_child_drag_source == this &&
           rect.Contains(ScreenToClient(m_child_drag_start_screen)) && rect.Contains(pointer);
}

void BBLTopbar::OnMouseLeftUp(wxMouseEvent& event)
{
    if (auto* button = dynamic_cast<NavigationButton*>(event.GetEventObject())) {
        if (m_child_drag_source != button) {
            event.Skip();
            return;
        }
        const wxPoint delta = button->ClientToScreen(event.GetPosition()) - m_child_drag_start_screen;
        const bool activate = button->HasCapture() && button->IsEnabled() &&
                              button->GetClientRect().Contains(event.GetPosition()) &&
                              !topbar_drag_threshold_reached(m_frame, delta);
        m_child_drag_candidate = false;
        m_child_drag_source = nullptr;
        if (button->HasCapture())
            button->ReleaseMouse();
        button->Refresh(false);
        if (activate) {
            button->SetFocus();
            wxCommandEvent click(wxEVT_BUTTON, button->GetId());
            click.SetEventObject(button);
            button->GetEventHandler()->ProcessEvent(click);
        }
        return;
    }

    if (m_child_drag_source == this) {
        const wxPoint release_pos = event.GetPosition();
        const wxPoint press_pos = ScreenToClient(m_child_drag_start_screen);
        wxAuiToolBarItem* pressed_item = FindToolByPosition(press_pos.x, press_pos.y);
        wxAuiToolBarItem* released_item = FindToolByPosition(release_pos.x, release_pos.y);
        const bool activate = m_child_drag_candidate && pressed_item && released_item &&
                              pressed_item->GetId() == released_item->GetId() &&
                              !topbar_drag_threshold_reached(m_frame, release_pos - press_pos) &&
                              GetToolEnabled(pressed_item->GetId());

        m_child_drag_candidate = false;
        m_child_drag_source = nullptr;
        if (HasCapture())
            ReleaseMouse();
        SetHoverItem(released_item && released_item->GetId() > 0 ? released_item : nullptr);
        Refresh(false);

        if (activate) {
            const int tool_id = pressed_item->GetId();
            wxAuiToolBarEvent tool_event(wxEVT_AUITOOLBAR_TOOL_DROPDOWN, tool_id);
            tool_event.SetEventObject(this);
            tool_event.SetToolId(tool_id);
            tool_event.SetClickPoint(release_pos);
            tool_event.SetItemRect(GetToolRect(tool_id));
            GetEventHandler()->ProcessEvent(tool_event);
        }
        return;
    }

    if (HasCapture())
        ReleaseMouse();
    event.Skip();
}

void BBLTopbar::OnMouseMotion(wxMouseEvent& event)
{
    auto* source = dynamic_cast<wxWindow*>(event.GetEventObject());
    if (!source || (source != this && source != m_child_drag_source)) {
        event.Skip();
        return;
    }

    const wxPoint mouse_pos = source->ClientToScreen(event.GetPosition());
    if (m_child_drag_candidate && m_child_drag_source == source) {
        if (event.LeftIsDown() && !topbar_drag_threshold_reached(m_frame, mouse_pos - m_child_drag_start_screen)) {
            source->Refresh(false);
            return;
        }

        // Cancel the click before the native window move takes over mouse capture.
        m_child_drag_candidate = false;
        m_child_drag_source = nullptr;
        if (source->HasCapture())
            source->ReleaseMouse();
        source->Refresh(false);
        if (!event.LeftIsDown())
            return;

#ifdef __WXGTK__
        if (begin_wayland_frame_move(m_frame, event))
            return;
#endif
#ifdef __WXMSW__
        ::ReleaseCapture();
        ::SendMessage((HWND)m_frame->GetHandle(), WM_NCLBUTTONDOWN, HTCAPTION,
                      MAKELPARAM(mouse_pos.x, mouse_pos.y));
        return;
#else
        m_delta = mouse_pos - m_frame->GetScreenPosition();
        if (!HasCapture())
            CaptureMouse();
        return;
#endif
    }

    const wxPoint client_pos = event.GetPosition();
    const wxAuiToolBarItem* hovered_item = FindToolByPosition(client_pos.x, client_pos.y);
    const bool over_action = hovered_item && hovered_item->GetId() > 0;
    const bool over_title = !HasCapture() && !over_action && !m_displayName.IsEmpty() &&
                            GetTitleDisplayRect().Contains(client_pos);
    if (over_title) {
        if (!m_title_tooltip_active) {
            m_title_tooltip_active = true;
            m_tipItem = nullptr;
            SetHoverItem(nullptr);
            SetToolTip(m_displayName);
        }
        return;
    }

    if (m_title_tooltip_active) {
        m_title_tooltip_active = false;
        UnsetToolTip();
    }

    if (!HasCapture()) {
        //m_frame->OnMouseMotion(event);

        event.Skip();
        return;
    }

    if (event.Dragging() && event.LeftIsDown())
    {
        // leave max state and adjust position 
        if (m_frame->IsMaximized()) {
            wxRect rect = m_frame->GetRect();
            // Filter unexcept mouse move
            if (m_delta + rect.GetLeftTop() != mouse_pos) {
                m_delta = mouse_pos - rect.GetLeftTop();
                m_delta.x = m_delta.x * m_normalRect.width / rect.width;
                m_delta.y = m_delta.y * m_normalRect.height / rect.height;
                m_frame->Maximize(false);
            }
        }
        m_frame->Move(mouse_pos - m_delta);
    }
    event.Skip();
}

void BBLTopbar::OnMouseLeave(wxMouseEvent& event)
{
    if (m_title_tooltip_active) {
        m_title_tooltip_active = false;
        UnsetToolTip();
    }
    event.Skip();
}

void BBLTopbar::OnMouseCaptureLost(wxMouseCaptureLostEvent& event)
{
    if (m_child_drag_source && m_child_drag_source == event.GetEventObject()) {
        m_child_drag_source->Refresh(false);
        m_child_drag_candidate = false;
        m_child_drag_source = nullptr;
    } else {
        event.Skip();
    }
}

void BBLTopbar::OnMenuClose(wxMenuEvent& event)
{
    wxAuiToolBarItem* item = this->FindToolByCurrentPosition();
    if (item == m_file_menu_item) {
        m_skip_popup_file_menu = true;
    }
    else if (item == m_dropdown_menu_item) {
        m_skip_popup_dropdown_menu = true;
    }
}

wxAuiToolBarItem* BBLTopbar::FindToolByCurrentPosition()
{
    wxPoint mouse_pos = ::wxGetMousePosition();
    wxPoint client_pos = this->ScreenToClient(mouse_pos);
    return this->FindToolByPosition(client_pos.x, client_pos.y);
}

void BBLTopbar::UpdateFileNameDisplay()
{
    UpdateFileNameDisplay(m_displayName);
}

wxRect BBLTopbar::GetTitleDisplayRect() const
{
    if (!topbar_shows_title(m_toolbar_layout) || !m_title_spacer_item || !m_title_spacer_item->GetSizerItem() ||
        !m_tabs_item || !m_tabs_item->GetSizerItem())
        return wxRect();

    // The title can extend through the leading stretch spacer up to the first tab.
    const int left = m_title_spacer_item->GetSizerItem()->GetRect().x;
    const int right = m_tabs_item->GetSizerItem()->GetRect().x - FromDIP(TOPBAR_TITLE_RIGHT_PADDING);
    const int width = right - left;
    if (width <= 0)
        return wxRect();

    // The placeholder is optional: hide it instead of drawing a truncated "Untitled".
    if (m_displayName == _L("Untitled")) {
        wxClientDC dc(const_cast<BBLTopbar*>(this));
        dc.SetFont(Label::Body_14);
        if (dc.GetTextExtent(m_displayName).x > width)
            return wxRect();
    }

    return wxRect(left, 0, width, GetClientSize().y);
}

wxString BBLTopbar::TruncateTextToWidth(const wxString& text, int maxWidth, wxDC& dc) const
{
    if (text.IsEmpty() || maxWidth <= 0)
        return text;

    if (dc.GetTextExtent(text).x <= maxWidth)
        return text;

    int ellipsize_width = maxWidth - FromDIP(8);
    if (ellipsize_width < 1)
        ellipsize_width = 1;
    return wxControl::Ellipsize(text, dc, wxELLIPSIZE_END, ellipsize_width);
}

void BBLTopbar::OnCustomRender(wxDC& dc, const wxAuiToolBarItem& item, const wxRect& rect)
{
    if (&item == m_title_spacer_item)
        DrawTitle(dc, rect);
}

void BBLTopbar::DrawTitle(wxDC& dc, const wxRect& /*item_rect*/) const
{
    const wxRect rect = GetTitleDisplayRect();
    if (rect.IsEmpty() || m_displayName.IsEmpty())
        return;

    dc.SetFont(Label::Body_14);
    dc.SetTextForeground(m_title_enabled
        ? (wxGetApp().dark_mode() ? wxSystemSettings::GetColour(wxSYS_COLOUR_HIGHLIGHTTEXT) : LightTheme::color(LightTheme::Role::TextPrimary))
        : wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));

    const wxString text = TruncateTextToWidth(m_displayName, rect.GetWidth(), dc);
    const wxSize text_size = dc.GetTextExtent(text);
    const int y = rect.y + wxMax(0, (rect.height - text_size.y) / 2);

    dc.SetClippingRegion(rect);
    dc.DrawText(text, rect.x, y);
    dc.DestroyClippingRegion();
}

void BBLTopbar::ScheduleFileNameDisplayUpdate()
{
    if (m_file_name_update_scheduled)
        return;

    m_file_name_update_scheduled = true;
    CallAfter(&BBLTopbar::UpdateFileNameDisplayAfterLayout);
}

void BBLTopbar::UpdateFileNameDisplayAfterLayout()
{
    m_file_name_update_scheduled = false;
    UpdateFileNameDisplay();
    Update();
}

void BBLTopbar::UpdateFileNameDisplay(const wxString& fileName)
{
    wxString title = fileName.IsEmpty() ? m_displayName : fileName;
    m_displayName = title;

    const wxRect title_rect = GetTitleDisplayRect();
    const wxString visible_title = title_rect.IsEmpty() ? wxString() : m_displayName;
    if (m_title_spacer_item) {
        m_title_spacer_item->SetShortHelp(visible_title);
        if (m_title_tooltip_active || m_tipItem == m_title_spacer_item) {
            if (visible_title.IsEmpty()) {
                UnsetToolTip();
                m_title_tooltip_active = false;
            } else {
                SetToolTip(visible_title);
            }
        }
    }
    if (title_rect.IsEmpty())
        Refresh(true);
    else
        RefreshRect(title_rect, true);
}

void BBLTopbar::OnWindowResize(wxSizeEvent& event)
{
    event.Skip();
    UpdateResponsiveLayout(event.GetSize().GetWidth());
    ScheduleFileNameDisplayUpdate();
}
