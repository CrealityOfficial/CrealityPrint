#pragma once
#include <wx/wxprec.h>
#ifndef WX_PRECOMP
#include <wx/wx.h>
#endif

#include <wx/splitter.h>
#include "Scrollbar.hpp"

class MyScrollbar;

class ScrolledWindow : public wxScrolled<wxWindow>
{
public:
    ScrolledWindow(wxWindow *parent, wxWindowID id, wxPoint position, wxSize size, long style, int marginWidth = 0, int scrollbarWidth = 4, int tipLength = 0);
    void OnMouseWheel(wxMouseEvent &event);
    void SetTipColor(wxColour color);
    void Refresh();
    void SetBackgroundColour(wxColour color);

    void         SetMarginColor(wxColour color);
    void         SetScrollbarColor(wxColour color);
    void         SetScrollbarTip(int len);
    virtual void SetVirtualSize(int x, int y);
    virtual void SetVirtualSize(wxSize &size);
    wxPanel *    GetPanel() { return m_userPanel; }
    // wxSplitterWindow* GetVerticalSplitter() { return m_verticalSplitter; }
    // wxSplitterWindow* GetHorizontalSplitter() { return m_horizontalSplitter; }
    bool         IsBothDirections() { return m_bothDirections; }
    virtual void SetScrollbars(int pixelsPerUnitX, int pixelsPerUnitY, int noUnitsX, int noUnitsY, int xPos = 0, int yPos = 0, bool noRefresh = false);

private:
    wxPanel *    m_userPanel; // the panel targeted by the scrolled window
    wxWindow *   m_scroll_win;
    MyScrollbar *m_rightScrollbar;
    MyScrollbar *m_bottomScrollbar;
    // wxSplitterWindow* m_verticalSplitter;
    wxWindow *        m_verticalSplitter;
    wxSplitterWindow *m_horizontalSplitter;
    int               m_marginWidth;
    bool              m_bothDirections;

    void OnSize(wxSizeEvent &WXUNUSED(event));
    void OnScroll(wxScrollWinEvent &event);
};

#include <chrono>
#include <wx/scrolwin.h>
#include <wx/timer.h>

namespace Slic3r::GUI {

class SettingsScrolledWindow : public wxScrolledWindow
{
public:
    using wxScrolledWindow::wxScrolledWindow;

    enum class ScrollBackground { Fixed, Solid };

    // The track is a sibling so it stays fixed while the viewport scrolls.
    void AttachScrollbar(wxWindow* bar, int page_divisor = 1, bool preset_sidebar = false,
                         ScrollBackground background = ScrollBackground::Fixed);
    bool HasVerticalOverflow() const;
    void RefreshScrollbar();
    bool Layout() override;

protected:
    bool HandlePixelScrollWheel(wxMouseEvent& event);
    void MovePage(int direction);
    int TargetScrollY() const;
    void RequestScrollY(int position);
    void ScrollWindow(int dx, int dy, const wxRect* rect = nullptr) override;

private:
    void ApplyPendingScroll();
    void CancelPendingScroll();
    int VerticalUnit() const;
    int MaxScrollY() const;
    int TrackHeight() const;
    wxRect ThumbRect() const;

    wxWindow* m_scrollbar = nullptr;
    wxRect m_last_thumb;
    int m_page_divisor = 1;
    int m_wheel_remainder = 0;
    int m_thumb_anchor = 0;
    bool m_preset_editor = false;
    bool m_repaint_on_scroll = false;
    int m_pending_scroll_y = -1;
    wxTimer m_scroll_frame_timer;
    std::chrono::steady_clock::time_point m_last_scroll_frame;
};

} // namespace Slic3r::GUI
