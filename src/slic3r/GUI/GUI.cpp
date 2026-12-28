#include "GUI.hpp"
#include "imgui/checkbox_style.h"
#include "GUI_Colors.hpp"
#include "GUI_App.hpp"
#include "format.hpp"
#include "I18N.hpp"
#include "Widgets/Label.hpp"

#include "libslic3r/LocalesUtils.hpp"
#include "libslic3r/PrintConfig.hpp"
#ifdef __APPLE__
#include "slic3r/Utils/MacDarkMode.hpp"
#endif
#include <wx/bitmap.h>
#include <wx/dc.h>
#include <wx/dcbuffer.h>
#include <wx/dcmemory.h>
#include <wx/fontenum.h>
#include <wx/image.h>
#include <cmath>
#include <algorithm>
#include <array>
#include <string>
#include <vector>
#include <sstream>

#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/any.hpp>
#include <boost/uuid/detail/md5.hpp>
#include <boost/algorithm/hex.hpp>

#if __APPLE__
#import <IOKit/pwr_mgt/IOPMLib.h>
#elif _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include "boost/nowide/convert.hpp"
#endif

#include <wx/msgdlg.h>

#include "AboutDialog.hpp"
#include "MsgDialog.hpp"
#include "format.hpp"

#include "WebUserLoginDialog.hpp"

#include "libslic3r/Print.hpp"

namespace Slic3r {

class AppConfig;

namespace GUI {

#if __APPLE__
IOPMAssertionID assertionID;
#endif

namespace {

const wxColour settings_dark_top("#252A32");
const wxColour settings_dark_bottom("#20242A");
const wxColour settings_light_top("#F4F5F9");
const wxColour settings_light_bottom("#FBFBFD");

constexpr int settings_area_opacity(bool dark)
{
    return dark ? 35 : 55;
}

wxColour settings_overlay_colour(const wxColour& base, bool dark)
{
    // Precompose the area tint because native child windows are opaque.
    const wxColour tint = settings_panel_area_tint(dark);
    const int opacity = settings_area_opacity(dark);
    const auto blend = [opacity](int background, int foreground) {
        return ((100 - opacity) * background + opacity * foreground + 50) / 100;
    };
    return wxColour(blend(base.Red(), tint.Red()), blend(base.Green(), tint.Green()),
                    blend(base.Blue(), tint.Blue()));
}

} // namespace

wxColour settings_panel_area_tint(bool dark)
{
    const int alpha = (255 * settings_area_opacity(dark) + 50) / 100;
    return dark ? wxColour(0x4B, 0x55, 0x63, alpha) : wxColour(255, 255, 255, alpha);
}

void style_settings_heading(wxStaticText& label)
{
    const bool dark = wxGetApp().dark_mode();
    wxFont font = Label::Body_14;
    const wxString face = "Noto Sans SC";
    if (wxFontEnumerator::IsValidFacename(face))
        font.SetFaceName(face);
    const auto* parent = label.GetParent();
    const bool sidebar = parent && (parent->GetName() == "right_settings_material_header" ||
                                    parent->GetName() == "right_settings_header");
    font.SetWeight(sidebar ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_MEDIUM);
    constexpr int size_dip = 16;
#ifdef __WXMSW__
    // Let wxMSW scale the point size to the label's monitor.
    font.SetFractionalPointSize(size_dip * 72.0 / 96.0);
    font.WXAdjustToPPI(label.GetDPI());
#else
    font.SetPixelSize(wxSize(0, label.FromDIP(size_dip)));
#endif
    if (label.GetName() != settings_heading_window_name) {
        label.SetName(settings_heading_window_name);
        bind_settings_label_background(label);
    }
    label.SetFont(font);
    label.SetForegroundColour(dark ? wxColour("#DBDBDB") : wxColour("#20232D"));
}

int settings_process_scrollbar_right_inset(const wxWindow& window)
{
    return window.FromDIP(settings_card_margin) + window.FromDIP(4);
}

bool in_process_parameter_list(const wxWindow* window)
{
    for (; window && !window->IsTopLevel(); window = window->GetParent())
        if (window->GetName() == "right_settings_scroll_surface")
            return true;
    return false;
}

const wxWindow* preset_parameter_surface(const wxWindow* window)
{
    for (; window && !window->IsTopLevel(); window = window->GetParent())
        if (window->GetName() == "preset_editor_parameter_surface")
            return window;
    return nullptr;
}

wxColour settings_panel_background(wxWindow* window, const wxColour& colour)
{
    if (!window || !colour.IsOk() || colour.Alpha() != wxALPHA_OPAQUE)
        return colour;

    if (preset_parameter_surface(window)) {
        const bool dark = wxGetApp().dark_mode();
        if (colour == *wxWHITE || colour == wxColour("#4B4B4D") ||
            colour == wxColour("#F8F8FB") || colour == wxColour("#F4F5F9") ||
            colour == wxColour("#2D323A"))
            return wxColour(dark ? "#2D323A" : "#FFFFFF");
    }

    bool is_header = false;
    bool is_material_area = false;
    bool is_material_body = false;
    bool is_process_body = false;
    bool is_preset_header = false;
    bool is_difference_row = false;
    bool is_settings = false;
    for (wxWindow* parent = window; parent; parent = parent->GetParent()) {
        is_header |= parent->GetName() == "right_settings_header";
        is_material_body |= parent->GetName() == "right_settings_material_body";
        is_material_area |= is_material_body || parent->GetName() == "right_settings_material_header";
        is_process_body |= parent->GetName() == "right_settings_process_content";
        is_preset_header |= parent->GetName() == "right_settings_preset_header";
        is_difference_row |= parent->GetName() == "right_settings_difference_row";
        if (parent->GetName() == "right_settings_panel") {
            is_settings = true;
            break;
        }
        // Preset editors and popup menus keep their own palettes.
        if (parent->IsTopLevel())
            break;
    }
    if (!is_settings)
        return colour;

    const wxColour legacy_body(0x22, 0x22, 0x22);
    const wxColour material = settings_dark_top;
    const wxColour process(0x25, 0x2C, 0x34);
    static const wxColour material_body = settings_overlay_colour(settings_dark_top, true);
    static const wxColour process_body = settings_overlay_colour(wxColour("#22272E"), true);
    static const wxColour light_material_body = settings_overlay_colour(settings_light_top, false);
    static const wxColour light_process_body = settings_overlay_colour(wxColour("#F8F8FB"), false);
    const bool tinted_process = is_process_body && !is_preset_header;
    // Native child windows do not alpha-compose backgrounds. Precompose the
    // #2B2B2B title at 50% opacity over the opaque #222222 settings surface.
    constexpr int title_channel = (0x2B + 0x22 + 1) / 2;
    const wxColour title(title_channel, title_channel, title_channel);
    if (!wxGetApp().dark_mode()) {
        const bool was_dark_surface = colour == legacy_body || colour == title || colour == material || colour == process ||
                                      colour == material_body || colour == process_body;
        const wxString& name = window->GetName();
        const bool is_process_container = name == "right_settings_process_panel" ||
                                          name == "right_settings_preset_container" || name == "right_settings_scroll_surface";
        if ((is_header || is_material_area || is_preset_header || is_difference_row || tinted_process || is_process_container) &&
            (colour == *wxWHITE || was_dark_surface || colour == settings_light_top || colour == wxColour("#F8F8FB") ||
             colour == light_material_body || colour == light_process_body ||
             colour == LightTheme::color(LightTheme::Role::NavigationBackground) ||
             colour == LightTheme::color(LightTheme::Role::PanelBackground))) {
            if (is_material_body)
                return light_material_body;
            if (tinted_process)
                return light_process_body;
            return settings_light_top;
        }
        if (was_dark_surface)
            return LightTheme::color(LightTheme::Role::PanelBackground);
        return colour;
    }

    // Only replace neutral surfaces; material colours, green selections and
    // hover/focus feedback must retain their semantic colours.
    static const wxColour surfaces[] = {
        wxColour("#FFFFFF"), wxColour("#F7F8FA"), wxColour("#F8F8FB"), wxColour("#F8F8F8"),
        wxColour("#F1F1F1"), wxColour("#F4F4F4"), wxColour("#F0F0F1"),
        wxColour("#FEFFFF"), wxColour("#CECECE"),
        wxColour("#4B4B4D"), wxColour("#4B4B4C"), wxColour("#36363C"),
        wxColour("#36363B"), wxColour("#36363D"), wxColour("#333337"),
        wxColour("#242428"), wxColour("#54545B"), legacy_body, title, material, process,
        material_body, process_body, settings_light_top, light_material_body, light_process_body
    };
    for (const wxColour& surface : surfaces) {
        if (colour != surface)
            continue;
        if (is_material_body)
            return material_body;
        if (tinted_process)
            return process_body;
        return material;
    }
    return colour;
}

static double settings_gradient_dither(int x, int y)
{
    // Ordered dithering spreads fractional channel values across adjacent pixels.
    static constexpr int dither[8][8] = {
        { 0, 48, 12, 60,  3, 51, 15, 63}, {32, 16, 44, 28, 35, 19, 47, 31},
        { 8, 56,  4, 52, 11, 59,  7, 55}, {40, 24, 36, 20, 43, 27, 39, 23},
        { 2, 50, 14, 62,  1, 49, 13, 61}, {34, 18, 46, 30, 33, 17, 45, 29},
        {10, 58,  6, 54,  9, 57,  5, 53}, {42, 26, 38, 22, 41, 25, 37, 21}
    };
    return (dither[y % 8][x % 8] + 0.5) / 64.0;
}

template<class Sample>
static wxImage make_settings_gradient_image(const wxSize& size, double radius, Sample sample)
{
    if (size.x <= 0 || size.y <= 0)
        return {};

    wxImage image(size.x, size.y, false);
    if (!image.IsOk())
        return {};
    if (radius > 0.0)
        image.InitAlpha();
    auto* rgb = image.GetData();
    auto* alpha = image.HasAlpha() ? image.GetAlpha() : nullptr;
    for (int y = 0; y < size.y; ++y) {
        const double t = double(y) / std::max(1, size.y - 1);
        const auto [r, g, b] = sample(t);
        const double corner_y = std::max(0.0, radius - std::min(y + 0.5, size.y - y - 0.5));
        for (int x = 0; x < size.x; ++x) {
            const double threshold = settings_gradient_dither(x, y);
            *rgb++ = static_cast<unsigned char>(r + threshold);
            *rgb++ = static_cast<unsigned char>(g + threshold);
            *rgb++ = static_cast<unsigned char>(b + threshold);
            if (alpha) {
                const double corner_x = std::max(0.0, radius - std::min(x + 0.5, size.x - x - 0.5));
                const double coverage = corner_x > 0.0 && corner_y > 0.0
                    ? std::clamp(radius + 0.5 - std::hypot(corner_x, corner_y), 0.0, 1.0) : 1.0;
                *alpha++ = static_cast<unsigned char>(255.0 * coverage + 0.5);
            }
        }
    }
    return image;
}

wxBitmap make_settings_gradient_bitmap(const wxSize& size, const wxColour& top, const wxColour& bottom, double radius)
{
    const wxImage image = make_settings_gradient_image(size, radius, [&](double t) {
        return std::array{
            top.Red() + (int(bottom.Red()) - top.Red()) * t,
            top.Green() + (int(bottom.Green()) - top.Green()) * t,
            top.Blue() + (int(bottom.Blue()) - top.Blue()) * t};
    });
    return image.IsOk() ? wxBitmap(image, radius > 0.0 ? 32 : 24) : wxNullBitmap;
}

wxImage make_inset_scope_switch_thumb(const wxSize& size, double scale, bool dark)
{
    if (size.x < size.y || size.y <= 0 || scale <= 0.0)
        return {};

    wxImage image(size.x, size.y, false);
    if (!image.IsOk())
        return {};
    image.InitAlpha();
    auto* rgb = image.GetData();
    auto* alpha = image.GetAlpha();
    const double radius = size.y * 0.5;
    const double half_straight = size.x * 0.5 - radius;
    const double border = scale;
    const double shine_strength = dark ? 0.22 : 0.52;

    using RGB = std::array<double, 3>;
    constexpr RGB top{141, 245, 182}, middle{31, 202, 99};
    const auto ramp = [&](double t, const RGB& bottom) {
        const auto& start = t < 0.5 ? top : middle;
        const auto& end = t < 0.5 ? middle : bottom;
        const double blend = 2.0 * t - (t < 0.5 ? 0.0 : 1.0);
        RGB colour{};
        for (size_t channel = 0; channel < colour.size(); ++channel)
            colour[channel] = start[channel] + (end[channel] - start[channel]) * blend;
        return colour;
    };

    for (int y = 0; y < size.y; ++y) {
        const double py = y + 0.5;
        const double dy = py - radius;
        const RGB rim = ramp(py / size.y, RGB{86, 220, 238});
        const RGB fill = ramp(std::clamp((py - border) / std::max(1.0, size.y - 2.0 * border), 0.0, 1.0),
                              RGB{12, 151, 71});
        for (int x = 0; x < size.x; ++x) {
            const double dx = std::max(0.0, std::abs(x + 0.5 - size.x * 0.5) - half_straight);
            const double distance = std::hypot(dx, dy);
            const double inset = radius - distance;
            const double coverage = std::clamp(inset + 0.5, 0.0, 1.0);
            const double fill_mix = std::clamp(inset - border + 0.5, 0.0, 1.0);

            // Fade by the surface normal around the rounded ends. The highlight
            // and the rim share the same antialiased silhouette.
            const double facing_up = std::max(0.0, -dy / std::max(0.5, distance));
            const double from_highlight = (inset - border) / scale - 0.35;
            const double shine = shine_strength * facing_up * facing_up * std::exp(-0.65 * from_highlight * from_highlight);
            const double dither = settings_gradient_dither(x, y);
            for (size_t channel = 0; channel < fill.size(); ++channel) {
                const double colour = rim[channel] + (fill[channel] - rim[channel]) * fill_mix;
                *rgb++ = static_cast<unsigned char>(colour + (255.0 - colour) * shine + dither);
            }
            *alpha++ = static_cast<unsigned char>(255.0 * coverage + 0.5);
        }
    }
    return image;
}

wxImage make_scope_switch_thumb_gradient(const wxSize& size, ScopeSwitchThumbLayer layer, double radius)
{
    using RGB = std::array<double, 3>;
    static constexpr std::array rim{RGB{100, 223, 153}, RGB{51, 210, 118}, RGB{28, 181, 96}, RGB{16, 155, 83}};
    static constexpr std::array fill{RGB{107, 225, 158}, RGB{56, 219, 110}, RGB{5, 201, 80}, RGB{14, 153, 80}};
    const auto& colours = layer == ScopeSwitchThumbLayer::Rim ? rim : fill;
    // Evaluate one continuous curve across the slider, including the transition out of the highlight.
    return make_settings_gradient_image(size, radius, [&](double t) {
        const double u = 1.0 - t;
        RGB colour{};
        for (size_t channel = 0; channel < colour.size(); ++channel) {
            colour[channel] = u * u * u * colours[0][channel] + 3.0 * u * u * t * colours[1][channel]
                + 3.0 * u * t * t * colours[2][channel] + t * t * t * colours[3][channel];
        }
        return colour;
    });
}

wxColour scope_switch_feedback_colour(bool dark, bool selected, bool pressed)
{
    if (selected) {
        const auto tint = CheckboxStyle::feedback(dark, true, pressed);
        return wxColour(tint.color.r, tint.color.g, tint.color.b, tint.alpha);
    }
    // An unselected segment only brightens its label on hover.
    return pressed ? toolbar_button_feedback_colour(dark, true) : wxColour(0, 0, 0, 0);
}

bool paint_settings_panel_background(wxDC& dc, wxWindow& window)
{
    const bool dark = wxGetApp().dark_mode();
    const auto* surface = preset_parameter_surface(&window);
    enum { ParameterSurface, TitleBar, Footer, Sidebar, PrinterFilters, AreaCount } area = ParameterSurface;
    if (!dark && !surface) {
        for (const wxWindow* parent = &window; parent && !parent->IsTopLevel(); parent = parent->GetParent()) {
            const auto& name = parent->GetName();
            if (name == "preset_editor_title_bar")
                area = TitleBar;
            else if (name == "preset_editor_footer")
                area = Footer;
            else if (name == "preset_editor_sidebar")
                area = Sidebar;
            else if (name == "preset_editor_printer_filters")
                area = PrinterFilters;
            else
                continue;
            surface = parent;
            break;
        }
    }
    if (surface) {
        const wxSize size = surface->GetClientSize();
        const wxPoint offset = surface->ScreenToClient(window.ClientToScreen(wxPoint(0, 0)));
        wxRect visible(wxPoint(0, 0), window.GetClientSize());
        wxRect clip;
        if (dc.GetClippingBox(clip))
            visible.Intersect(clip);
        visible.Offset(offset);
        visible.Intersect(wxRect(wxPoint(0, 0), size));
        if (visible.IsEmpty())
            return false;

        // Clip children to the viewport and sample the fixed workspace gradient.
        for (const wxWindow* parent = &window; parent != surface; parent = parent->GetParent()) {
            if (parent->GetName() == "preset_editor_scroll_surface") {
                const auto view_origin = surface->ScreenToClient(parent->ClientToScreen(wxPoint(0, 0)));
                visible.Intersect(wxRect(view_origin, parent->GetClientSize()));
                break;
            }
        }
        if (visible.IsEmpty())
            return false;

        if (!dark && area == ParameterSurface) {
            visible.Offset(-offset.x, -offset.y);
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(*wxWHITE_BRUSH);
            dc.DrawRectangle(visible);
            return true;
        }

        constexpr int tile_width = 32; // Multiple of the 8x8 Bayer dither period.
        struct PresetGradient {
            wxBitmap bitmap;
            wxMemoryDC source;
            bool dark = false;
        };
        static PresetGradient gradients[AreaCount];
        auto& gradient = gradients[area];
        if (!gradient.bitmap.IsOk() || gradient.bitmap.GetHeight() != size.y || gradient.dark != dark) {
            gradient.source.SelectObject(wxNullBitmap);
            gradient.bitmap = make_settings_gradient_bitmap(wxSize(tile_width, size.y), wxColour(dark ? "#2D323A" : "#FAFAFD"),
                                                             wxColour(dark ? "#20242A" : "#F0F1F6"));
            if (!gradient.bitmap.IsOk())
                return false;
            gradient.dark = dark;
            gradient.source.SelectObjectAsSource(gradient.bitmap);
        }

        int src_x = visible.x;
        int remaining = visible.width;
        int dst_x = visible.x - offset.x;
        const int dst_y = visible.y - offset.y;
        bool ok = true;
        while (remaining > 0) {
            const int tile_x = ((src_x % tile_width) + tile_width) % tile_width;
            const int chunk = std::min(remaining, tile_width - tile_x);
            ok &= dc.Blit(dst_x, dst_y, chunk, visible.height, &gradient.source, tile_x, visible.y);
            src_x += chunk;
            dst_x += chunk;
            remaining -= chunk;
        }
        return ok;
    }
    wxWindow* page = &window;
    bool process_surface = false;
    bool material_body = false;
    bool preset_header = false;
    while (page && !page->IsTopLevel()) {
        const wxString& name = page->GetName();
        process_surface |= name == "right_settings_process_content";
        material_body |= name == "right_settings_material_body";
        preset_header |= name == "right_settings_preset_header";
        if (name == "right_settings_panel")
            break;
        page = page->GetParent();
    }
    if (!page || page == &window || page->GetName() != "right_settings_panel")
        return false;

    const bool tinted = material_body || (process_surface && !preset_header);
    const int margin = page->FromDIP(settings_card_margin);
    wxSize size = page->GetClientSize();
    size.y -= 2 * margin;
    if (size.x <= 0 || size.y <= 0)
        return false;
    const wxPoint offset = page->ScreenToClient(window.ClientToScreen(wxPoint(0, 0))) - wxPoint(0, margin);
    wxRect repaint(wxPoint(0, 0), window.GetClientSize());
    wxRect clip;
    if (dc.GetClippingBox(clip))
        repaint.Intersect(clip);
    repaint.Offset(offset);
    const wxRect visible = repaint.Intersect(wxRect(wxPoint(0, 0), size));
    if (visible.IsEmpty())
        return false;

    constexpr int tile_width = 32; // Multiple of the 8x8 Bayer dither period.
    struct RightPanelGradient {
        wxBitmap bitmap;
        wxMemoryDC source;
    };
    static RightPanelGradient gradients[2][2];
    auto& gradient = gradients[dark][tinted];
    if (!gradient.bitmap.IsOk() || gradient.bitmap.GetHeight() != size.y) {
        gradient.source.SelectObject(wxNullBitmap);
        const wxColour& top = dark ? settings_dark_top : settings_light_top;
        const wxColour& bottom = dark ? settings_dark_bottom : settings_light_bottom;
        gradient.bitmap = make_settings_gradient_bitmap(wxSize(tile_width, size.y),
            tinted ? settings_overlay_colour(top, dark) : top,
            tinted ? settings_overlay_colour(bottom, dark) : bottom);
        if (!gradient.bitmap.IsOk())
            return false;
        gradient.source.SelectObjectAsSource(gradient.bitmap);
    }
    int src_x = visible.x;
    int remaining = visible.width;
    int dst_x = visible.x - offset.x;
    const int dst_y = visible.y - offset.y;
    bool ok = true;
    while (remaining > 0) {
        const int tile_x = ((src_x % tile_width) + tile_width) % tile_width;
        const int chunk = std::min(remaining, tile_width - tile_x);
        ok &= dc.Blit(dst_x, dst_y, chunk, visible.height, &gradient.source, tile_x, visible.y);
        src_x += chunk;
        dst_x += chunk;
        remaining -= chunk;
    }
    return ok;
}

wxColour toolbar_button_feedback_colour(bool dark, bool pressed)
{
    const auto tint = CheckboxStyle::feedback(dark, false, pressed);
    return wxColour(tint.color.r, tint.color.g, tint.color.b, tint.alpha);
}

void bind_settings_panel_background(wxWindow& window)
{
    window.Bind(wxEVT_ERASE_BACKGROUND, [&window](wxEraseEvent& event) {
        if (!event.GetDC() || !paint_settings_panel_background(*event.GetDC(), window))
            event.Skip();
    });
}

void bind_settings_label_background(wxStaticText& label)
{
#ifdef __WXMSW__
    label.SetBackgroundStyle(wxBG_STYLE_PAINT);
    label.Bind(wxEVT_PAINT, [&label](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(&label);
        if (!paint_settings_panel_background(dc, label)) {
            dc.SetBackground(wxBrush(label.GetBackgroundColour()));
            dc.Clear();
        }
        dc.SetFont(label.GetFont());
        dc.SetTextForeground(label.GetForegroundColour());
        dc.DrawLabel(label.GetLabelText(), label.GetClientRect(), wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
    });
    label.Bind(wxEVT_MOVE, [&label](wxMoveEvent& event) {
        label.Refresh(false);
        event.Skip();
    });
#endif
}

void paint_parameter_section_divider(wxDC& dc, const wxRect& bounds, bool preset_editor)
{
    if (bounds.IsEmpty())
        return;

    if (wxGetApp().dark_mode()) {
        dc.GradientFillLinear(bounds, wxColour("#4F5966"), wxColour("#343D49"), wxSOUTH);
    } else if (preset_editor) {
        dc.GradientFillLinear(bounds, wxColour("#C5D1DC"), wxColour("#E4EBF2"),
            bounds.height > bounds.width ? wxSOUTH : wxEAST);
    } else {
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(wxColour("#DBDDE5")));
        dc.DrawRectangle(bounds);
    }
}

void update_settings_panel_backgrounds(wxWindow* window, bool repaint)
{
    if (!window)
        return;
    const wxColour colour = settings_panel_background(window, window->GetBackgroundColour());
    const bool background_changed = colour != window->GetBackgroundColour();
    if (background_changed) {
        window->SetBackgroundColour(colour);
        window->Refresh();
    } else if (repaint && window->IsShownOnScreen()) {
        window->Refresh(false);
    }
    for (wxWindow* child : window->GetChildren())
        update_settings_panel_backgrounds(child, repaint);
}

void disable_screensaver()
{
    #if __APPLE__
    CFStringRef reasonForActivity = CFSTR("Slic3r");
    [[maybe_unused]]IOReturn success = IOPMAssertionCreateWithName(kIOPMAssertionTypeNoDisplaySleep,
        kIOPMAssertionLevelOn, reasonForActivity, &assertionID);
    // ignore result: success == kIOReturnSuccess
    #elif _WIN32
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_CONTINUOUS);
    #endif
}

void enable_screensaver()
{
    #if __APPLE__
    IOPMAssertionRelease(assertionID);
    #elif _WIN32
    SetThreadExecutionState(ES_CONTINUOUS);
    #endif
}

bool debugged()
{
    #ifdef _WIN32
    return IsDebuggerPresent() == TRUE;
	#else
	return false;
    #endif /* _WIN32 */
}

void break_to_debugger()
{
    #ifdef _WIN32
    if (IsDebuggerPresent())
        DebugBreak();
    #endif /* _WIN32 */
}

const std::string& shortkey_ctrl_prefix()
{
	static const std::string str =
#ifdef __APPLE__
		"⌘+"
#else
		_u8L("Ctrl+")
#endif
		;
	return str;
}

const std::string& shortkey_alt_prefix()
{
	static const std::string str =
#ifdef __APPLE__
		"⌥+"
#else
		"Alt+"
#endif
		;
	return str;
}

// opt_index = 0, by the reason of zero-index in ConfigOptionVector by default (in case only one element)
void change_opt_value(DynamicPrintConfig& config, const t_config_option_key& opt_key, const boost::any& value, int opt_index /*= 0*/)
{
	try{

        if (config.def()->get(opt_key)->type == coBools && config.def()->get(opt_key)->nullable) {
            ConfigOptionBoolsNullable* vec_new = new ConfigOptionBoolsNullable{ boost::any_cast<unsigned char>(value) };
            config.option<ConfigOptionBoolsNullable>(opt_key)->set_at(vec_new, opt_index, 0);
            return;
        }

        const ConfigOptionDef *opt_def = config.def()->get(opt_key);
		switch (opt_def->type) {
		case coFloatOrPercent:{
			std::string str = boost::any_cast<std::string>(value);
			bool percent = false;
			if (str.back() == '%') {
				str.pop_back();
				percent = true;
			}
            double val = std::stod(str); // locale-dependent (on purpose - the input is the actual content of the field)
			config.set_key_value(opt_key, new ConfigOptionFloatOrPercent(val, percent));
			break;}
		case coFloatsOrPercents:{
			std::string str = boost::any_cast<std::string>(value);
			bool percent = false;
			if (!str.empty() && str.back() == '%') {
				str.pop_back();
				percent = true;
			}
			const double val = std::stod(str);
			ConfigOptionFloatOrPercent scalar(val, percent);
			auto* vector = dynamic_cast<ConfigOptionVectorBase*>(config.option(opt_key));
			if (vector != nullptr)
				vector->set_at(&scalar, opt_index, 0);
			break;}
		case coPercent:
			config.set_key_value(opt_key, new ConfigOptionPercent(boost::any_cast<double>(value)));
			break;
		case coFloat:{
			double& val = config.opt_float(opt_key);
			val = boost::any_cast<double>(value);
			break;
		}
		case coPercents:{
			ConfigOptionPercents* vec_new = new ConfigOptionPercents{ boost::any_cast<double>(value) };
			config.option<ConfigOptionPercents>(opt_key)->set_at(vec_new, opt_index, opt_index);
			break;
		}
		case coFloats:{
			ConfigOptionFloats* vec_new = new ConfigOptionFloats{ boost::any_cast<double>(value) };
			config.option<ConfigOptionFloats>(opt_key)->set_at(vec_new, opt_index, opt_index);
 			break;
		}
		case coString:
			config.set_key_value(opt_key, new ConfigOptionString(boost::any_cast<std::string>(value)));
			break;
		case coStrings:{
			if (opt_key == "compatible_prints" || opt_key == "compatible_printers") {
				config.option<ConfigOptionStrings>(opt_key)->values =
					boost::any_cast<std::vector<std::string>>(value);
			}
			else if (config.def()->get(opt_key)->gui_flags.compare("serialized") == 0) {
				std::string str = boost::any_cast<std::string>(value);
                std::vector<std::string> values {};
                if (!str.empty()) {
				    if (str.back() == ';') str.pop_back();
				    // Split a string to multiple strings by a semi - colon.This is the old way of storing multi - string values.
				    // Currently used for the post_process config value only.
				    boost::split(values, str, boost::is_any_of(";"));
				    if (values.size() == 1 && values[0] == "")
					    values.resize(0);
                }
                if (opt_key == "small_area_infill_flow_compensation_model") {
                    SmallAreaInfillFlowCompensationModel model;
                    if (!parse_small_area_infill_flow_compensation_model(values, model))
                        return;
                    values = model.normalized_values;
                }
				config.option<ConfigOptionStrings>(opt_key)->values = values;
			}
			else{
				ConfigOptionStrings* vec_new = new ConfigOptionStrings{ boost::any_cast<std::string>(value) };
				config.option<ConfigOptionStrings>(opt_key)->set_at(vec_new, opt_index, 0);
			}
			}
			break;
		case coBool:
			config.set_key_value(opt_key, new ConfigOptionBool(boost::any_cast<bool>(value)));
			break;
		case coBools:{
			ConfigOptionBools* vec_new = new ConfigOptionBools{ boost::any_cast<unsigned char>(value) != 0 };
			config.option<ConfigOptionBools>(opt_key)->set_at(vec_new, opt_index, 0);
			break;}
		case coInt:
			config.set_key_value(opt_key, new ConfigOptionInt(boost::any_cast<int>(value)));
			break;
		case coInts:{
			ConfigOptionInts* vec_new = new ConfigOptionInts{ boost::any_cast<int>(value) };
			config.option<ConfigOptionInts>(opt_key)->set_at(vec_new, opt_index, 0);
			}
			break;
		case coEnum:{
			auto *opt = opt_def->default_value.get()->clone();
			opt->setInt(boost::any_cast<int>(value));
			config.set_key_value(opt_key, opt);
			}
			break;
		// BBS
		case coEnums:{
			ConfigOptionEnumsGeneric* vec_new = new ConfigOptionEnumsGeneric{ boost::any_cast<int>(value) };
			if (config.has(opt_key))
				config.option<ConfigOptionEnumsGeneric>(opt_key)->set_at(vec_new, opt_index, 0);
			}
			break;
		case coPoint:{
			config.set_key_value(opt_key, new ConfigOptionPoint(boost::any_cast<Vec2d>(value)));
			}
			break;
		case coPoints:{
			if (opt_key == "printable_area" || opt_key == "bed_exclude_area" || opt_key == "thumbnails") {
				config.option<ConfigOptionPoints>(opt_key)->values = boost::any_cast<std::vector<Vec2d>>(value);
				break;
			}
			ConfigOptionPoints* vec_new = new ConfigOptionPoints{ boost::any_cast<Vec2d>(value) };
			config.option<ConfigOptionPoints>(opt_key)->set_at(vec_new, opt_index, 0);
			}
			break;
		case coNone:
			break;
		default:
			break;
		}
	}
	catch (const std::exception &e)
	{
		wxLogError(format_wxstr("Internal error when changing value for %1%: %2%", opt_key, e.what()));
	}
}

void show_error(wxWindow* parent, const wxString& message, bool monospaced_font)
{
    wxGetApp().CallAfter([=] {
        ErrorDialog msg(parent, message, monospaced_font);
        msg.ShowModal();
    });
}

void show_error(wxWindow* parent, const char* message, bool monospaced_font)
{
	assert(message);
	show_error(parent, wxString::FromUTF8(message), monospaced_font);
}

void show_error_id(int id, const std::string& message)
{
	auto *parent = id != 0 ? wxWindow::FindWindowById(id) : nullptr;
	show_error(parent, message);
}

void show_info(wxWindow* parent, const wxString& message, const wxString& title)
{
#if !AUTO_CONVERT_3MF
	//wxMessageDialog msg_wingow(parent, message, wxString(SLIC3R_APP_NAME " - ") + (title.empty() ? _L("Notice") : title), wxOK | wxICON_INFORMATION);
	MessageDialog msg_wingow(parent, message, wxString(SLIC3R_APP_FULL_NAME " - ") + (title.empty() ? _L("Notice") : title), wxOK | wxICON_INFORMATION);
	msg_wingow.ShowModal();
#endif
}

void show_info(wxWindow* parent, const char* message, const char* title)
{
	assert(message);
	show_info(parent, wxString::FromUTF8(message), title ? wxString::FromUTF8(title) : wxString());
}

void warning_catcher(wxWindow* parent, const wxString& message)
{
#if !AUTO_CONVERT_3MF
	MessageDialog msg(parent, message, _L("Warning"), wxOK | wxICON_WARNING);
	msg.ShowModal();
#endif
}

static wxString bold(const wxString& str)
{
	return wxString::Format("<b>%s</b>", str);
};

static wxString bold_string(const wxString& str)
{
	return wxString::Format("<b>\"%s\"</b>", str);
};

static void add_config_substitutions(const ConfigSubstitutions& conf_substitutions, wxString& changes)
{
	changes += "<table>";
	for (const ConfigSubstitution& conf_substitution : conf_substitutions) {
		wxString new_val;
		const ConfigOptionDef* def = conf_substitution.opt_def;
		if (!def)
			continue;
		switch (def->type) {
		case coEnum:
		{
			const std::vector<std::string>& labels = def->enum_labels;
			const std::vector<std::string>& values = def->enum_values;
			int val = conf_substitution.new_value->getInt();

			bool is_infill = def->opt_key == "top_surface_pattern"	   ||
							 def->opt_key == "bottom_surface_pattern" ||
							 def->opt_key == "internal_solid_infill_pattern" ||
							 def->opt_key == "sparse_infill_pattern";

			// Each infill doesn't use all list of infill declared in PrintConfig.hpp.
			// So we should "convert" val to the correct one
			if (is_infill) {
				for (const auto& key_val : *def->enum_keys_map)
					if ((int)key_val.second == val) {
						auto it = std::find(values.begin(), values.end(), key_val.first);
						if (it == values.end())
							break;
						auto idx = it - values.begin();
						new_val = wxString("\"") + values[idx] + "\"" + " (" + from_u8(_utf8(labels[idx])) + ")";
						break;
					}
				if (new_val.IsEmpty()) {
					assert(false);
					new_val = _L("Undefined");
				}
			}
			else
			{
				if(val>=static_cast<int>(values.size()) || val>=static_cast<int>(labels.size()))
				{
					assert(false);
					new_val = _L("Undefined");
					break;
				}
				new_val = wxString("\"") + values[val] + "\"" + " (" + from_u8(_utf8(labels[val])) + ")";
			}
				
			break;
		}
		case coBool:
			new_val = conf_substitution.new_value->getBool() ? "true" : "false";
			break;
		case coBools:
			if (conf_substitution.new_value->nullable())
				for (const char v : static_cast<const ConfigOptionBoolsNullable*>(conf_substitution.new_value.get())->values)
					new_val += std::string(v == ConfigOptionBoolsNullable::nil_value() ? "nil" : v ? "true" : "false") + ", ";
			else
				for (const char v : static_cast<const ConfigOptionBools*>(conf_substitution.new_value.get())->values)
					new_val += std::string(v ? "true" : "false") + ", ";
			if (! new_val.empty())
				new_val.erase(new_val.begin() + new_val.size() - 2, new_val.end());
			break;
		default:
			assert(false);
		}

		changes += format_wxstr("<tr><td><b>\"%1%\" (%2%)</b></td><td>: ", def->opt_key, _(def->label)) +
				   format_wxstr(_L("%1% was replaced with %2%"), bold_string(conf_substitution.old_value), bold(new_val)) +
				   "</td></tr>";
	}
	changes += "</table>";
}

static wxString substitution_message(const wxString& changes)
{
	return
		_L("The configuration may be generated by a newer version of CrealityPrint.") + " " +
		_L("Some values have been replaced. Please check them:") + "\n" + changes + "\n";
}

void show_substitutions_info(const PresetsConfigSubstitutions& presets_config_substitutions)
{
	wxString changes;

	auto preset_type_name = [](Preset::Type type) {
		switch (type) {
			case Preset::TYPE_PRINT:			return _L("Process");
			// BBS: remove TYPE_SLA_PRINT
			case Preset::TYPE_FILAMENT:			return _L("Filament");
			// BBS: remove TYPE_SLA_MATERIAL
			case Preset::TYPE_PRINTER: 			return _L("Machine");
			// BBS: remove TYPE_PHYSICAL_PRINTER
			default: assert(false);				return wxString();
		}
	};

	for (const PresetConfigSubstitutions& substitution : presets_config_substitutions) {
		changes += "\n\n" + format_wxstr("%1% : %2%", preset_type_name(substitution.preset_type), bold_string(substitution.preset_name));
		if (!substitution.preset_file.empty())
			changes += format_wxstr(" (%1%)", substitution.preset_file);

		add_config_substitutions(substitution.substitutions, changes);
	}

	InfoDialog msg(nullptr, _L("Configuration package was loaded, but some values were not recognized."), substitution_message(changes), true);
	msg.ShowModal();
}

void show_substitutions_info(const ConfigSubstitutions& config_substitutions, const std::string& filename)
{
	wxString changes = "\n";
	add_config_substitutions(config_substitutions, changes);

#if !AUTOMATION_TOOL || !AUTO_CONVERT_3MF
	InfoDialog msg(nullptr,
		format_wxstr(_L("Configuration file \"%1%\" was loaded, but some values were not recognized."), from_u8(filename)),
		substitution_message(changes), true);
	msg.ShowModal();
#endif
}

void create_combochecklist(wxComboCtrl* comboCtrl, const std::string& text, const std::string& items)
{
    if (comboCtrl == nullptr)
        return;
    wxGetApp().UpdateDarkUI(comboCtrl);

    wxCheckListBoxComboPopup* popup = new wxCheckListBoxComboPopup;
    if (popup != nullptr) {
		// FIXME If the following line is removed, the combo box popup list will not react to mouse clicks.
        //  On the other side, with this line the combo box popup cannot be closed by clicking on the combo button on Windows 10.
        comboCtrl->UseAltPopupWindow();

		int max_width = 0;

		// the following line messes up the popup size the first time it is shown on wxWidgets 3.1.3
//		comboCtrl->EnablePopupAnimation(false);
#ifdef _WIN32
		popup->SetFont(comboCtrl->GetFont());
#endif // _WIN32
		comboCtrl->SetPopupControl(popup);
		wxString title = from_u8(text);
		max_width = std::max(max_width, 60 + comboCtrl->GetTextExtent(title).x);
		popup->SetStringValue(title);
		popup->Bind(wxEVT_CHECKLISTBOX, [popup](wxCommandEvent& evt) { popup->OnCheckListBox(evt); });
		popup->Bind(wxEVT_LISTBOX, [popup](wxCommandEvent& evt) { popup->OnListBoxSelection(evt); });
        popup->Bind(wxEVT_KEY_DOWN, [popup](wxKeyEvent& evt) { popup->OnKeyEvent(evt); });
        popup->Bind(wxEVT_KEY_UP, [popup](wxKeyEvent& evt) { popup->OnKeyEvent(evt); });

        std::vector<std::string> items_str;
        boost::split(items_str, items, boost::is_any_of("|"), boost::token_compress_off);

		// each item must be composed by 2 parts
		assert(items_str.size() %2 == 0);

		for (size_t i = 0; i < items_str.size(); i += 2) {
			wxString label = from_u8(items_str[i]);
			max_width = std::max(max_width, 60 + popup->GetTextExtent(label).x);
			popup->Append(label);
			popup->Check(i / 2, items_str[i + 1] == "1");
		}

		comboCtrl->SetMinClientSize(wxSize(max_width, -1));
        wxGetApp().UpdateDarkUI(popup);
	}
}

unsigned int combochecklist_get_flags(wxComboCtrl* comboCtrl)
{
	unsigned int flags = 0;

	wxCheckListBoxComboPopup* popup = dynamic_cast<wxCheckListBoxComboPopup*>(comboCtrl->GetPopupControl());
	if (popup != nullptr) {
		for (unsigned int i = 0; i < popup->GetCount(); ++i) {
			if (popup->IsChecked(i))
				flags |= 1 << i;
		}
	}

	return flags;
}

void combochecklist_set_flags(wxComboCtrl* comboCtrl, unsigned int flags)
{
	wxCheckListBoxComboPopup* popup = dynamic_cast<wxCheckListBoxComboPopup*>(comboCtrl->GetPopupControl());
	if (popup != nullptr) {
		for (unsigned int i = 0; i < popup->GetCount(); ++i) {
			popup->Check(i, (flags & (1 << i)) != 0);
		}
	}
}

AppConfig* get_app_config()
{
    return wxGetApp().app_config;
}

wxString from_u8(const std::string &str)
{
	return wxString::FromUTF8(str.c_str());
}

std::string into_u8(const wxString &str)
{
	auto buffer_utf8 = str.utf8_str();
	return std::string(buffer_utf8.data());
}

wxString from_path(const boost::filesystem::path &path)
{
#ifdef _WIN32
	return wxString(path.string<std::wstring>());
#else
	return from_u8(path.string<std::string>());
#endif
}

boost::filesystem::path into_path(const wxString &str)
{
	return boost::filesystem::path(str.wx_str());
}

void about()
{
    AboutDialog dlg;
    dlg.ShowModal();
}

void login()
{
	//LoginDialog dlg;
	//dlg.ShowModal();

	ZUserLogin dlg;
    dlg.run();
}

void desktop_open_datadir_folder()
{
	// Execute command to open a file explorer, platform dependent.
	// FIXME: The const_casts aren't needed in wxWidgets 3.1, remove them when we upgrade.

	const auto path = data_dir();
#ifdef _WIN32
		const wxString widepath = from_u8(path);
		const wchar_t *argv[] = { L"explorer", widepath.GetData(), nullptr };
		::wxExecute(const_cast<wchar_t**>(argv), wxEXEC_ASYNC, nullptr);
#elif __APPLE__
		const char *argv[] = { "open", path.data(), nullptr };
		::wxExecute(const_cast<char**>(argv), wxEXEC_ASYNC, nullptr);
#else
		const char *argv[] = { "xdg-open", path.data(), nullptr };

		// Check if we're running in an AppImage container, if so, we need to remove AppImage's env vars,
		// because they may mess up the environment expected by the file manager.
		// Mostly this is about LD_LIBRARY_PATH, but we remove a few more too for good measure.
		if (wxGetEnv("APPIMAGE", nullptr)) {
			// We're running from AppImage
			wxEnvVariableHashMap env_vars;
			wxGetEnvMap(&env_vars);

			env_vars.erase("APPIMAGE");
			env_vars.erase("APPDIR");
			env_vars.erase("LD_LIBRARY_PATH");
			env_vars.erase("LD_PRELOAD");
			env_vars.erase("UNION_PRELOAD");

			wxExecuteEnv exec_env;
			exec_env.env = std::move(env_vars);

			wxString owd;
			if (wxGetEnv("OWD", &owd)) {
				// This is the original work directory from which the AppImage image was run,
				// set it as CWD for the child process:
				exec_env.cwd = std::move(owd);
			}

			::wxExecute(const_cast<char**>(argv), wxEXEC_ASYNC, nullptr, &exec_env);
		} else {
			// Looks like we're NOT running from AppImage, we'll make no changes to the environment.
			::wxExecute(const_cast<char**>(argv), wxEXEC_ASYNC, nullptr, nullptr);
		}
#endif
}

void desktop_open_any_folder( const std::string path )
{
    // Execute command to open a file explorer, platform dependent.
    // FIXME: The const_casts aren't needed in wxWidgets 3.1, remove them when we upgrade.

#ifdef _WIN32
    const wxString widepath = from_u8(path);
    ::wxExecute(L"explorer /select," + widepath, wxEXEC_ASYNC, nullptr);
#elif __APPLE__
    openFolderForFile(from_u8(path));
#else
    const char *argv[] = {"xdg-open", path.data(), nullptr};

    // Check if we're running in an AppImage container, if so, we need to remove AppImage's env vars,
    // because they may mess up the environment expected by the file manager.
    // Mostly this is about LD_LIBRARY_PATH, but we remove a few more too for good measure.
    if (wxGetEnv("APPIMAGE", nullptr)) {
        // We're running from AppImage
        wxEnvVariableHashMap env_vars;
        wxGetEnvMap(&env_vars);

        env_vars.erase("APPIMAGE");
        env_vars.erase("APPDIR");
        env_vars.erase("LD_LIBRARY_PATH");
        env_vars.erase("LD_PRELOAD");
        env_vars.erase("UNION_PRELOAD");

        wxExecuteEnv exec_env;
        exec_env.env = std::move(env_vars);

        wxString owd;
        if (wxGetEnv("OWD", &owd)) {
            // This is the original work directory from which the AppImage image was run,
            // set it as CWD for the child process:
            exec_env.cwd = std::move(owd);
        }

        ::wxExecute(const_cast<char **>(argv), wxEXEC_ASYNC, nullptr, &exec_env);
    } else {
        // Looks like we're NOT running from AppImage, we'll make no changes to the environment.
        ::wxExecute(const_cast<char **>(argv), wxEXEC_ASYNC, nullptr, nullptr);
    }
#endif
}

std::string get_vertion_type()
{
    Semver semver(SLIC3R_VERSION);
    std::string version = std::string(PROJECT_VERSION_EXTRA);
	//bool is_alpha = false;
	//bool is_beta
	//if(version == "Alpha" || version == "alpha")
	//{	
	//	is_alpha = true;
	//｝
	//else if(version == "Beta" || version == "beta")

    // 当 PROJECT_VERSION_EXTRA 为 Dev 时，除社区与云端交互外，其它逻辑按 Alpha 处理
    bool is_alpha = boost::algorithm::icontains(version, "alpha") || boost::algorithm::icontains(version, "dev");
    //bool is_beta = false;
    bool is_beta =	boost::algorithm::icontains(version, "beta");
    return (is_alpha ? "Alpha" : (is_beta ? "Beta" : "Release")); 
}

std::string get_cloud_api_url()
{
    std::string url;
    std::string version_type = get_vertion_type();
    std::string country_code = wxGetApp().app_config->get_country_code();
    // 当 PROJECT_VERSION_EXTRA 为 Dev 时，云端交互统一指向 Dev 接口
    {
        std::string extra = std::string(PROJECT_VERSION_EXTRA);
        if (boost::algorithm::iequals(extra, std::string("Dev"))) {
            return "http://api-dev.crealitycloud.cn";
        }
    }
    if (version_type == "Alpha") {
        if (country_code == "CN") {
            url = "https://admin-pre.crealitycloud.cn";
        } else {
            url = "https://admin-pre.crealitycloud.com";
        }
    } else {
        if (country_code == "CN") {
            url = "https://api.crealitycloud.cn";
        } else {
            url = "https://api.crealitycloud.com";
        }
    }
    return url;
}
std::string get_ai_creation_webaddress()
{
    // Local frontend debugging is opt-in and takes precedence over build/region.
    wxString local_test;
    if (wxGetEnv("CREALITY_AI_CREATION_LOCAL", &local_test) && local_test == "1")
        return "http://172.21.10.169:9090/makenow/ModelingTools/Home";

    // get_vertion_type() classifies both Dev and Alpha builds as Alpha.
    if (get_vertion_type() == "Alpha")
        return "https://makenow-dev.crealitycloud.cn/makenow/ModelingTools/Home";

    return wxGetApp().app_config->get_country_code() == "CN"
        ? "https://makenow.crealitycloud.cn/makenow/ModelingTools/Home"
        : "https://makenow.crealitycloud.com/makenow/ModelingTools/Home";
}

std::string get_cloud_webaddress()
{
	std::string url;
    std::string version_type = get_vertion_type();
    std::string country_code = wxGetApp().app_config->get_country_code();
    {
        std::string extra = std::string(PROJECT_VERSION_EXTRA);
        if (boost::algorithm::iequals(extra, std::string("Dev"))) {
            return "https://dev2.crealitycloud.cn/";
        }
    }
    if (version_type == "Alpha") {
        if (country_code == "CN") {
            url = "https://pre-2.crealitycloud.cn/";
        } else {
            url = "https://pre-2.crealitycloud.com/";
        }
    } else {
        if (country_code == "CN") {
            url = "https://cp.crealitycloud.cn/";
        } else {
            url = "https://cp.crealitycloud.com/";
        }
    }
    return url;
}

static std::string get_file_md5_streaming_impl(const std::string& path)
{
    boost::nowide::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        throw std::runtime_error("Failed to open file: " + path);

    using boost::uuids::detail::md5;
    md5 md5_hash;
    md5::digest_type md5_digest{};
    std::string md5_digest_str;

    const std::size_t buffer_size = 4 * 1024 * 1024;
    std::vector<char> buffer(buffer_size);

    while (ifs) {
        ifs.read(buffer.data(), buffer.size());
        std::streamsize read_count = ifs.gcount();
        if (read_count > 0)
            md5_hash.process_bytes(buffer.data(), static_cast<std::size_t>(read_count));
    }

    md5_hash.get_digest(md5_digest);

    boost::algorithm::hex(md5_digest, md5_digest + std::size(md5_digest), std::back_inserter(md5_digest_str));

    assert(md5_digest_str.size() == 32);

    return md5_digest_str;
}

std::string get_file_md5(const std::string& path)
{
    return get_file_md5_streaming_impl(path);
}

std::string user_feedback_website() 
{
#if 0
    std::string website = "http://as.cxswyjy.com/slice/#/OnlineSupport?";

    // qtuser_core::VersionSettings setting;
    // setting.beginGroup("profile_setting");
    // std::string strStartType = setting.value("server_type", "0").toString();
    // setting.endGroup();
	std::string strStartType = "0";
    // std::string version = PROJECT_VERSION_EXTRA;
	std::string version_type = get_vertion_type(); 
    if (strStartType == "0") {
      if (version_type != "Alpha") {
        website += "serverEnv=1";
      } else {
        website += "serverEnv=5";
      }

    } else {
      if (version_type != "Alpha") {
        website += "serverEnv=2";
      } else {
        website += "serverEnv=4";
      }

    }

	/*std::string language = wxGetApp().app_config->get("language");
	if (language == "zh_CN"){
		 website += "&language=zh-cn";
    } else if (language == "zh_TW") {
		website += "&language=zh-tw";
	}else {
        website += "&language=en";
    }*/

     std::string country_code = wxGetApp().app_config->get_country_code();
	
     if (country_code == "CN") {
       website += "&language=zh-cn";
     }
     else if (country_code == "TW")
     {
         website += "&language=zh-tw";
     }
     else {
         website += "&language=en";
     }
    website += "&software=CrealityPrint";

	// std::string versionNum = CrealityPrint_VERSION;
	Semver semver(SLIC3R_VERSION);
	std::string versionNum = "&version=" + std::to_string(semver.maj()) + "." + std::to_string(semver.min()) + "." + std::to_string(semver.patch());

    website += versionNum;

    // auto device_id = QCryptographicHash::hash(QHostInfo::localHostName().toUtf8(),
    //     QCryptographicHash::Algorithm::Md5).toHex();

	// get local host name
	boost::asio::io_service io_service;
    boost::asio::ip::tcp::resolver resolver(io_service);
    boost::asio::ip::tcp::resolver::query query(boost::asio::ip::host_name(), "");
    boost::asio::ip::tcp::resolver::iterator it = resolver.resolve(query);
	std::string hostname = boost::asio::ip::host_name();

	// Compute an MD5 hash and convert to std::string.
    using boost::uuids::detail::md5;
    md5 hash;
    md5::digest_type digest;
    // hash.process_bytes(unique.data(), unique.size());
	hash.process_bytes(hostname.data(), hostname.size());
    hash.get_digest(digest);
    const unsigned char* charDigest = reinterpret_cast<const unsigned char*>(&digest);
    std::string result;
    boost::algorithm::hex(charDigest, charDigest + sizeof(md5::digest_type), std::back_inserter(result));

	website += "&deviceId=" + result;

    // std::string cloudId = CloudAccountService().lock()->getUserId();
    // website += QStringLiteral("&deviceId=") + (QString::fromUtf8(device_id));
    // if (!cloudId.isEmpty())
    //     website += "&cloudAccount=" + cloudId;
#endif
    std::string website      = "https://support.creality.com/";
    std::string website_CN  = "https://support.creality.cn/";
    std::string language = wxGetApp().app_config->get("language");
    if (language == "zh_CN") {
        website = website_CN + "?site=SLICE_APP_CN";
    } else if (language == "zh_TW") {
        website += "?site=SLICE_APP_TW";
    } else {
        website += "?site=SLICE_APP_EN";
    }
    return website;
  }


} }
