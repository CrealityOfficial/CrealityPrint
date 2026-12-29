#pragma once

#ifdef __WXMSW__
#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <wx/msw/wrapwin.h>
#include <wx/scrolwin.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace Slic3r::GUI {

// Native EDIT children paint above the scrolled window. Compose only the two
// narrow strips as input-transparent children of its fixed parent, outside the
// scrolling subtree. No screen captures or redraws of the list are needed.
class ProcessScrollFade final
{
    using Background = bool (*)(wxDC&, wxWindow&);

public:
    explicit ProcessScrollFade(Background paint) : m_top(true, paint), m_bottom(false, paint) {}

    static int height(const wxWindow& view)
    {
        return std::min(view.FromDIP(22), view.GetClientSize().y / 2);
    }

    void sync(wxScrolledWindow& view, bool dark)
    {
        if (view.IsFrozen())
            return;

        const wxSize size = view.GetClientSize();
        const int extent = view.GetVirtualSize().y - size.y;
        const int h = height(view);
        if (!view.IsShownOnScreen() || extent <= 0 || size.x <= 0 || h <= 0) {
            hide();
            return;
        }

        // The process viewport uses one pixel per scroll unit. The gradient
        // is anchored to the sidebar, so moving content is not a cache key.
        const int y = view.GetViewStart().y;
        auto* panel = view.GetParent();
        while (panel && !panel->IsTopLevel() && panel->GetName() != "right_settings_panel")
            panel = panel->GetParent();
        if (!panel || panel->IsTopLevel()) {
            hide();
            return;
        }
        const wxPoint offset = panel->ScreenToClient(view.ClientToScreen(wxPoint(0, 0)));
        const int panel_height = panel->GetClientSize().y;
        m_top.update(view, dark, y > 0, 0, h, offset, panel_height);
        m_bottom.update(view, dark, y < extent, size.y - h, h, offset, panel_height);
    }

    void hide() { m_top.hide(); m_bottom.hide(); }

private:
    class Edge
    {
    public:
        Edge(bool top, Background paint) : m_paint(paint), m_top(top) {}
        Edge(const Edge&) = delete;
        Edge& operator=(const Edge&) = delete;
        ~Edge()
        {
            if (m_handle)
                ::DestroyWindow(m_handle);
        }

        void hide()
        {
            if (m_visible) {
                ::SetWindowPos(m_handle, nullptr, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOZORDER |
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
                m_visible = false;
            }
        }

        void update(wxWindow& view, bool dark, bool show, int y, int h, wxPoint offset, int panel_height)
        {
            if (!show) {
                hide();
                return;
            }
            const wxSize size(view.GetClientSize().x, h);
            const wxPoint origin = view.GetPosition() + view.GetClientAreaOrigin() + wxPoint(0, y);
            offset.y += y;
            if (!m_handle) {
                m_handle = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_NOPARENTNOTIFY,
                    L"STATIC", L"", WS_CHILD | WS_DISABLED, origin.x, origin.y, size.x, size.y,
                    view.GetParent()->GetHandle(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
                if (!m_handle)
                    return;
            }
            const wxRect bounds(origin, size);
            if (bounds != m_bounds || offset != m_offset || dark != m_dark || panel_height != m_panel_height) {
                if (!present(view, y, bounds)) {
                    hide();
                    return;
                }
                m_bounds = bounds;
                m_offset = offset;
                m_dark = dark;
                m_panel_height = panel_height;
            }
            if (!m_visible) {
                m_visible = ::SetWindowPos(m_handle, HWND_TOP, origin.x, origin.y, 0, 0,
                    SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOREDRAW) != FALSE;
            }
        }

    private:
        bool present(wxWindow& view, int y, const wxRect& bounds)
        {
            wxBitmap background(bounds.GetSize(), 24);
            if (!background.IsOk())
                return false;
            {
                wxMemoryDC dc(background);
                dc.SetDeviceOrigin(0, -y);
                dc.SetClippingRegion(0, y, bounds.width, bounds.height);
                if (!m_paint(dc, view))
                    return false;
            }

            wxImage image = background.ConvertToImage();
            if (!image.IsOk())
                return false;
            image.InitAlpha();
            for (int row = 0; row < bounds.height; ++row) {
                // Same smoothstep and fade distance as the prepare toolbar.
                const double t = ((m_top ? row : bounds.height - 1 - row) + 0.5) / bounds.height;
                const int alpha = int(std::lround(255.0 * (1.0 - t * t * (3.0 - 2.0 * t))));
                std::memset(image.GetAlpha() + row * bounds.width, alpha, bounds.width);
            }
            wxBitmap bitmap(image, 32);
            if (!bitmap.IsOk())
                return false;
            wxMemoryDC source(bitmap);
            POINT dest{bounds.x, bounds.y}, start{0, 0};
            SIZE size{bounds.width, bounds.height};
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            return ::UpdateLayeredWindow(m_handle, nullptr, &dest, &size, source.GetHDC(), &start, 0, &blend, ULW_ALPHA) != FALSE;
        }

        Background m_paint;
        HWND m_handle = nullptr;
        wxRect m_bounds;
        wxPoint m_offset;
        int m_panel_height = 0;
        bool m_top, m_visible = false, m_dark = false;
    };

    Edge m_top, m_bottom;
};

} // namespace Slic3r::GUI
#endif
