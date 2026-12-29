#pragma once

#include "DialogRaster.hpp"
#include "PopupListStyle.hpp"
#include "StyledDialog.hpp"
#include <algorithm>
#include <cmath>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#include <wx/scopeguard.h>
#include <wx/timer.h>
#include <cstring>
#endif

namespace Slic3r::GUI {

inline constexpr int preset_dialog_corner_radius = 14;

inline wxColour preset_dialog_border(bool dark, bool top)
{
    return wxColour(dark ? (top ? "#4F5966" : "#343D49") : (top ? "#C5D1DC" : "#E4EBF2"));
}

#ifdef __WXMSW__
inline void hide_dialog_size_grip(HWND hwnd)
{
    // wxMSW re-shows its square resize grip on every resize. Keep it out of
    // the rounded footer and use the frame hit tests for resizing instead.
    if (HWND grip = ::FindWindowExW(hwnd, nullptr, L"ScrollBar", nullptr);
        grip && (::GetWindowLongPtrW(grip, GWL_STYLE) & SBS_SIZEGRIP)) {
        if (HRGN empty = ::CreateRectRgn(0, 0, 0, 0)) {
            if (!::SetWindowRgn(grip, empty, FALSE))
                ::DeleteObject(empty);
        }
    }
}

inline bool set_preset_dialog_region(wxWindow& window, const wxSize& size, int diameter)
{
    if (size.x <= 0 || size.y <= 0)
        return false;

    // GDI leaves out the last row and column of a rounded region.
    if (HRGN region = ::CreateRoundRectRgn(0, 0, size.x + 1, size.y + 1, diameter, diameter)) {
        if (::SetWindowRgn(window.GetHandle(), region, window.IsShownOnScreen()))
            return true;
        ::DeleteObject(region);
    }
    return false;
}

// Keep the native dialog and all its controls on their usual paint path.
// A click-through layer supplies the subpixel alpha that window regions lack.
class PresetDialogOutline
{
public:
    explicit PresetDialogOutline(wxWindow& owner, bool shadow_only = false)
        : m_owner(owner), m_shadow_only(shadow_only) {}

    bool shadow_only() const { return m_shadow_only; }
    static bool attached(const wxWindow& window) { return outline_for_window(window.GetHandle()) != nullptr; }
    ~PresetDialogOutline()
    {
        m_attention_timer.Stop();
        unregister_attention();
    }

    void set_visible(bool visible)
    {
        m_visible = visible;
        if (visible) {
            register_attention();
        } else {
            unregister_attention();
            m_shadow_revealed = false;
            stop_attention();
            m_shadow.Hide();
            m_attention_shadow.Hide();
            hide();
        }
    }

    void reveal_shadow()
    {
        m_shadow_revealed = true;
        sync_shadow();
    }

    void set_popup_style() { m_popup = true; }
    int corner_radius() const { return m_owner.FromDIP(m_popup ? PopupListStyle::frame_radius : preset_dialog_corner_radius); }
    void set_footer_chrome(bool enabled) { m_footer_chrome = enabled; }
    bool has_footer_chrome() const { return m_footer_chrome; }

    void set_title_height(int height)
    {
        if (m_title_height != height) {
            m_title_height = height;
            m_corner_colours_changed = true;
        }
    }

    void set_bottom_left_colour(const wxColour& colour)
    {
        if (colour != m_bottom_left_colour) {
            m_bottom_left_colour = colour;
            m_corner_colours_changed = true;
        }
    }

    // Include every pixel touched by the inner curve so the translucent rim
    // always blends over the panel, never over a second, aliased GDI border.
    static bool clip_panel(wxWindow& panel, const wxSize& size, int radius)
    {
        return apply_region(panel.GetHandle(), size, radius, false);
    }

    bool sync(bool dark)
    {
        if (m_syncing)
            return true;
        m_syncing = true;
        wxON_BLOCK_EXIT_SET(m_syncing, false);

        const HWND owner = m_owner.GetHandle();
        if (!m_visible || !m_owner.IsShown() || !::IsWindowVisible(owner) || ::IsIconic(owner)) {
            m_shadow.Hide();
            m_attention_shadow.Hide();
            hide();
            return false;
        }

        if (m_shadow_revealed)
            sync_shadow();
        RECT bounds{};
        if (!::GetWindowRect(owner, &bounds))
            return false;
        const wxSize size(bounds.right - bounds.left, bounds.bottom - bounds.top);
        const int radius = std::min({corner_radius(), size.x / 2, size.y / 2});
        if (radius <= 1)
            return false;
        if (!m_layer) {
            // The owner HWND also owns the lifetime of this native popup.
            m_layer = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, owner, nullptr, ::GetModuleHandleW(nullptr), nullptr);
            if (!m_layer)
                return false;
        }

        const wxPoint origin(bounds.left, bounds.top);
        const bool geometry_changed = size != m_size || radius != m_radius;
        if (geometry_changed || dark != m_dark || m_corner_colours_changed) {
            if (!present(origin, size, radius, dark) ||
                (geometry_changed && !apply_region(owner, size, radius, true))) {
                hide();
                return false;
            }
            m_size = size;
            m_radius = radius;
            m_dark = dark;
            m_corner_colours_changed = false;
            m_origin = origin;
        } else if (origin != m_origin) {
            ::SetWindowPos(m_layer, nullptr, origin.x, origin.y, 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            m_origin = origin;
        }
        if (!m_visible)
            return false;
        if (!::IsWindowVisible(m_layer))
            ::ShowWindow(m_layer, SW_SHOWNOACTIVATE);
        return true;
    }

private:
    class AttentionTimer final : public wxTimer
    {
    public:
        explicit AttentionTimer(PresetDialogOutline& outline) : m_outline(outline) {}
        void Notify() override { m_outline.on_attention_timer(); }

    private:
        PresetDialogOutline& m_outline;
    };

    void register_attention()
    {
        if (!m_attention_owner) {
            const HWND owner = m_owner.GetHandle();
            if (!::SetPropW(owner, attention_property, this))
                return;
            m_attention_owner = owner;
            ++s_attention_windows;
        }
        // Observe sent messages only on the UI thread while a themed dialog is visible.
        if (!s_attention_hook)
            s_attention_hook = ::SetWindowsHookExW(WH_CALLWNDPROC, &on_window_message, nullptr, ::GetCurrentThreadId());
    }

    void unregister_attention()
    {
        if (!m_attention_owner)
            return;
        ::RemovePropW(m_attention_owner, attention_property);
        m_attention_owner = nullptr;
        if (--s_attention_windows == 0 && s_attention_hook) {
            ::UnhookWindowsHookEx(s_attention_hook);
            s_attention_hook = nullptr;
        }
    }

    static bool is_button_down(WORD message)
    {
        switch (message) {
        case WM_LBUTTONDOWN: case WM_NCLBUTTONDOWN:
        case WM_RBUTTONDOWN: case WM_NCRBUTTONDOWN:
        case WM_MBUTTONDOWN: case WM_NCMBUTTONDOWN:
        case WM_XBUTTONDOWN: case WM_NCXBUTTONDOWN:
        case WM_LBUTTONDBLCLK: case WM_NCLBUTTONDBLCLK:
        case WM_RBUTTONDBLCLK: case WM_NCRBUTTONDBLCLK:
        case WM_MBUTTONDBLCLK: case WM_NCMBUTTONDBLCLK:
        case WM_XBUTTONDBLCLK: case WM_NCXBUTTONDBLCLK:
            return true;
        default:
            return false;
        }
    }

    static LRESULT CALLBACK on_window_message(int code, WPARAM wparam, LPARAM lparam)
    {
        if (code == HC_ACTION) {
            const auto& message = *reinterpret_cast<const CWPSTRUCT*>(lparam);
            if (message.message == WM_SETCURSOR && static_cast<short>(LOWORD(message.lParam)) == HTERROR &&
                is_button_down(HIWORD(message.lParam))) {
                const HWND blocked = ::GetAncestor(message.hwnd, GA_ROOT);
                if (blocked && !::IsWindowEnabled(blocked)) {
                    if (auto* outline = active_outline(blocked))
                        outline->flash_attention();
                }
            } else if ((message.message == WM_ACTIVATEAPP || message.message == WM_ENABLE) && !message.wParam) {
                if (auto* outline = outline_for_window(message.hwnd))
                    outline->stop_attention();
            }
        }
        return ::CallNextHookEx(nullptr, code, wparam, lparam);
    }

    static PresetDialogOutline* outline_for_window(HWND window)
    {
        return window ? static_cast<PresetDialogOutline*>(::GetPropW(window, attention_property)) : nullptr;
    }

    static PresetDialogOutline* active_outline(HWND blocked)
    {
        // The active window on our UI thread can differ from the foreground
        // window during activation. Never pulse the disabled dialog underneath.
        for (HWND hwnd : {::GetActiveWindow(), ::GetLastActivePopup(::GetAncestor(blocked, GA_ROOTOWNER))}) {
            if (auto* outline = outline_for_window(hwnd); outline && ::IsWindowEnabled(hwnd) && ::IsWindowVisible(hwnd))
                return outline;
        }
        return nullptr;
    }

    void flash_attention()
    {
        const HWND owner = m_owner.GetHandle();
        if (!m_visible || !::IsWindowVisible(owner) || !::IsWindowEnabled(owner) || ::IsIconic(owner))
            return;

        // Two pulses (on, off, on, off). A double click must not extend the
        // first pulse or queue more work after the dialog has closed.
        if (m_attention_timer.IsRunning())
            return;
        m_attention_steps = 3;
        if (m_attention_timer.Start(160))
            set_shadow_attention(true);
        else
            stop_attention();
    }

    void on_attention_timer()
    {
        if (m_attention_steps == 0 || !::IsWindowEnabled(m_owner.GetHandle()) || --m_attention_steps == 0) {
            stop_attention();
            return;
        }
        set_shadow_attention(m_attention_steps % 2 != 0);
    }

    void stop_attention()
    {
        m_attention_timer.Stop();
        m_attention_steps = 0;
        set_shadow_attention(false);
    }

    void set_shadow_attention(bool attention)
    {
        if (m_shadow_attention == attention)
            return;
        m_shadow_attention = attention;
        if (m_shadow_revealed)
            sync_shadow();
    }

    void sync_shadow()
    {
        const int radius = corner_radius();
        if (m_shadow_attention) {
            m_attention_shadow.Sync(m_owner, radius, true);
            m_shadow.Hide();
        } else {
            m_shadow.Sync(m_owner, radius);
            m_attention_shadow.Hide();
        }
    }

    void hide()
    {
        if (m_layer)
            ::ShowWindow(m_layer, SW_HIDE);
        m_radius = 0;
    }

    static bool apply_region(HWND window, const wxSize& size, int radius, bool outer)
    {
        if (size.x <= 0 || size.y <= 0)
            return false;
        radius = std::min({radius, size.x / 2, size.y / 2});
        // The outer edge blends against the desktop, the inner edge against
        // the panel. Use the same pixel centres and radii as present().
        HRGN region = ::CreateRectRgn(0, radius, size.x, size.y - radius);
        HRGN row = ::CreateRectRgn(0, 0, 0, 0);
        if (!region || !row) {
            if (region)
                ::DeleteObject(region);
            if (row)
                ::DeleteObject(row);
            return false;
        }
        bool valid = true;
        for (int y = 0; y < radius && valid; ++y) {
            int inset = 0;
            for (; inset < radius; ++inset) {
                const double alpha = rounded_rect_coverage(inset + 0.5, y + 0.5, radius);
                if (outer ? alpha >= 1.0 : alpha > 0.0)
                    break;
            }
            ::SetRectRgn(row, inset, y, size.x - inset, y + 1);
            valid = ::CombineRgn(region, region, row, RGN_OR) != ERROR;
            ::SetRectRgn(row, inset, size.y - y - 1, size.x - inset, size.y - y);
            valid = valid && ::CombineRgn(region, region, row, RGN_OR) != ERROR;
        }
        ::DeleteObject(row);
        if (valid && ::SetWindowRgn(window, region, ::IsWindowVisible(window)))
            return true;
        ::DeleteObject(region);
        return false;
    }

    bool present(const wxPoint& origin, const wxSize& extent, int radius, bool dark)
    {
        // Present the antialiased edge before shrinking the backing window to
        // fully covered pixels. If presentation fails, the caller keeps its GDI rim.
        const HDC dc = ::CreateCompatibleDC(nullptr);
        if (!dc)
            return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = extent.x;
        info.bmiHeader.biHeight = -extent.y;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        const HBITMAP bitmap = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!bitmap) {
            ::DeleteDC(dc);
            return false;
        }

        const wxColour top = preset_dialog_border(dark, true);
        const wxColour bottom = preset_dialog_border(dark, false);
        const wxColour title_top(dark ? "#20242A" : "#FAFAFD");
        const wxColour title_bottom(dark ? "#20242A" : "#F0F1F6");
        const double title_height = m_title_height > 0 ? m_title_height : m_owner.FromDIP(DialogStyle::preset_header_height_dip);
        const double footer_height = m_owner.FromDIP(m_title_height > 0 ? DialogStyle::footer_height_dip :
                                                                         DialogStyle::preset_footer_height_dip);
        const double border = m_owner.FromDIP(1);
        const auto total = size_t(extent.x) * extent.y;
        auto* dst = static_cast<RGBQUAD*>(pixels);
        std::memset(dst, 0, total * sizeof(RGBQUAD));

        // The backing HWND already paints the interior of the corner tiles.
        // Leave those pixels visible and composite only the curved rim over them.
        for (int y = 0; y < extent.y; ++y) {
            const double edge_y = std::min(y + 0.5, extent.y - y - 0.5);
            if (edge_y >= radius)
                continue;
            const bool title_side = y < extent.y / 2;
            const bool chrome = !m_popup && (title_side || m_footer_chrome);
            const wxColour chrome_top = chrome ? title_top : m_owner.GetBackgroundColour();
            const wxColour chrome_bottom = chrome ? title_bottom : m_owner.GetBackgroundColour();
            const bool use_bottom_left = !title_side && !m_footer_chrome && m_bottom_left_colour.IsOk();
            const double t = double(y) / std::max(1, extent.y - 1);
            const double chrome_t = std::clamp(title_side ? edge_y / title_height : (footer_height - edge_y) / footer_height,
                                               0.0, 1.0);
            for (int x = 0; x < radius; ++x) {
                const double alpha = rounded_rect_coverage(x + 0.5, edge_y, radius);
                if (alpha == 0.0)
                    continue;
                const double inner = rounded_rect_coverage(x + 0.5, edge_y, radius, border);
                const double rim_alpha = alpha - inner;
                // Fractional outer-edge pixels are outside the backing window's region.
                const double fill_alpha = alpha < 1.0 ? inner : 0.0;
                const double overlay_alpha = rim_alpha + fill_alpha;
                if (overlay_alpha == 0.0)
                    continue;

                const auto channel = [rim_alpha, fill_alpha, t, chrome_t](int start, int end, int fill_top, int fill_bottom) {
                    const double rim = start + (end - start) * t;
                    const double fill = fill_top + (fill_bottom - fill_top) * chrome_t;
                    return BYTE(std::lround(rim * rim_alpha + fill * fill_alpha));
                };
                const auto pixel = [&](const wxColour& fill_top, const wxColour& fill_bottom) {
                    return RGBQUAD{channel(top.Blue(), bottom.Blue(), fill_top.Blue(), fill_bottom.Blue()),
                        channel(top.Green(), bottom.Green(), fill_top.Green(), fill_bottom.Green()),
                        channel(top.Red(), bottom.Red(), fill_top.Red(), fill_bottom.Red()), BYTE(std::lround(255.0 * overlay_alpha))};
                };
                auto* row = dst + size_t(y) * extent.x;
                const RGBQUAD right = pixel(chrome_top, chrome_bottom);
                row[x] = use_bottom_left ? pixel(m_bottom_left_colour, m_bottom_left_colour) : right;
                row[extent.x - 1 - x] = right;
            }
        }

        POINT target{origin.x, origin.y}, source{0, 0};
        SIZE size{extent.x, extent.y};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        const auto previous = ::SelectObject(dc, bitmap);
        const bool displayed = ::UpdateLayeredWindow(m_layer, nullptr, &target, &size,
            dc, &source, 0, &blend, ULW_ALPHA) != FALSE;
        ::SelectObject(dc, previous);
        ::DeleteObject(bitmap);
        ::DeleteDC(dc);
        return displayed;
    }

    static constexpr wchar_t attention_property[] = L"CrealityPrint.DialogOutline";
    static inline thread_local HHOOK s_attention_hook = nullptr;
    static inline thread_local unsigned int s_attention_windows = 0;

    wxWindow& m_owner;
    const bool m_shadow_only;
    HWND m_attention_owner = nullptr;
    AttentionTimer m_attention_timer{*this};
    int m_attention_steps = 0;
    HWND m_layer = nullptr;
    wxSize m_size;
    wxPoint m_origin;
    int m_radius = 0;
    int m_title_height = 0;
    bool m_dark = false;
    bool m_syncing = false;
    bool m_visible = false;
    bool m_shadow_revealed = false;
    bool m_popup = false;
    bool m_footer_chrome = true;
    bool m_corner_colours_changed = false;
    wxColour m_bottom_left_colour;
    bool m_shadow_attention = false;
    PopupListStyle::LightPopupShadow m_shadow;
    PopupListStyle::LightPopupShadow m_attention_shadow;
};

#endif

} // namespace Slic3r::GUI
