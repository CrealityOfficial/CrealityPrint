// for scroll
#pragma once
#include <wx/wxprec.h>
#ifndef WX_PRECOMP
#include <wx/wx.h>
#endif

#include <wx/splitter.h>
#include "ScrolledWindow.hpp"
#include "Scrollbar.hpp"

#include "../GUI.hpp"
#include "../GUI_App.hpp"
#include "ComboBox.hpp"
#include "PopupListStyle.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

ScrolledWindow::ScrolledWindow(wxWindow *parent, wxWindowID id, wxPoint position, wxSize size, long style, int marginWidth, int scrollbarWidth, int tipLength)
    : wxScrolled<wxWindow>(parent, id, position, size, style)
{
    bool bVertical   = (style & wxVSCROLL) != 0;
    bool bHorizontal = (style & wxHSCROLL) != 0;
    m_bothDirections = bVertical & bHorizontal;
    EnableScrolling(bHorizontal, bVertical);
    ShowScrollbars(wxSHOW_SB_NEVER, wxSHOW_SB_NEVER);

    m_rightScrollbar     = NULL;
    m_bottomScrollbar    = NULL;
    m_verticalSplitter   = NULL;
    m_horizontalSplitter = NULL;

    m_marginWidth        = marginWidth;

    wxSize hsSize = size;
    hsSize.SetWidth(hsSize.GetWidth() - marginWidth);
    hsSize.SetHeight(hsSize.GetHeight() - marginWidth);

    wxSize vsSize = size;
    vsSize.SetWidth(vsSize.GetWidth() - marginWidth);


    if (bVertical) {
        m_verticalSplitter = new wxWindow(this, -1, position, vsSize);
        m_userPanel        = new wxPanel(m_verticalSplitter, -1, wxPoint(0, 0), wxSize(size.GetWidth() - marginWidth, size.GetHeight()));
        m_scroll_win      = new wxWindow(m_verticalSplitter, -1, wxPoint(size.GetWidth() - marginWidth, 0), wxSize(marginWidth, size.GetHeight()));
        m_rightScrollbar   = new MyScrollbar(m_scroll_win, -1, wxPoint(0, 0), wxSize(scrollbarWidth, size.GetHeight()), this, wxVSCROLL, scrollbarWidth, tipLength);
    } else if (bHorizontal) {
        m_horizontalSplitter = new wxSplitterWindow(this, -1, position, hsSize);
        m_userPanel          = new wxPanel(m_horizontalSplitter, -1, wxPoint(0, 0), wxSize(size.GetWidth() - marginWidth, size.GetHeight() - marginWidth));
        m_userPanel->SetBackgroundColour(parent->GetBackgroundColour());

        m_bottomScrollbar = new MyScrollbar(m_horizontalSplitter, -1, wxPoint(0, 0), wxSize(size.GetWidth() - marginWidth, marginWidth), this, wxHSCROLL, scrollbarWidth,
                                            tipLength);
        m_horizontalSplitter->SplitHorizontally(m_userPanel, m_bottomScrollbar, -marginWidth);
        m_horizontalSplitter->SetSashInvisible();
    }

    SetTargetWindow(m_userPanel); // very very important line

    Bind(wxEVT_SIZE, &ScrolledWindow::OnSize, this);
    Bind(wxEVT_SCROLLWIN_TOP, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_BOTTOM, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_LINEUP, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_LINEDOWN, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_PAGEUP, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_PAGEDOWN, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_THUMBTRACK, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_SCROLLWIN_THUMBRELEASE, &ScrolledWindow::OnScroll, this);
    Bind(wxEVT_MOUSEWHEEL, &ScrolledWindow::OnMouseWheel, this);
}

void ScrolledWindow::OnMouseWheel(wxMouseEvent &event)
{
    m_rightScrollbar->GetEventHandler()->ProcessEvent(event);

    // int dMotion, actualDim;
    // if (event.GetWheelRotation() > 0)
    //    dMotion = -m_pixelsPerUnit;
    // else
    //    dMotion = m_pixelsPerUnit;
    // m_previousMouse += dMotion;
    // actualDim = m_actualDim;

    // if (m_direction == wxVSCROLL) {
    //    m_viewStartInPixels += (dMotion * m_virtualDim) / (float) actualDim + 0.5; // in pixels

    //    if (m_viewStartInPixels < 0)
    //        m_viewStartInPixels = 0;
    //    else if (m_viewStartInPixels + actualDim >= m_virtualDim)
    //        m_viewStartInPixels = m_virtualDim - actualDim;

    //    m_viewStartInScrollUnits = m_viewStartInPixels / (float) m_pixelsPerUnit + 0.5; // in scroll units
    //    m_scrolledWindow->Scroll(-1, m_viewStartInScrollUnits);                         // -1 means no change in this direction
    //    SetViewStart(m_viewStartInScrollUnits);
    //} else {
    //    dMotion = -dMotion;
    //    if (m_scrolledWindow->IsBothDirections()) actualDim -= m_marginWidth; // must take into account the right margin

    //    m_viewStartInPixels += (dMotion * m_virtualDim) / (float) actualDim + 0.5; // in pixels

    //    if (m_viewStartInPixels < 0)
    //        m_viewStartInPixels = 0;
    //    else if (m_viewStartInPixels + actualDim >= m_virtualDim)
    //        m_viewStartInPixels = m_virtualDim - actualDim;

    //    m_viewStartInScrollUnits = m_viewStartInPixels / (float) m_pixelsPerUnit + 0.5; // in scroll units
    //    m_scrolledWindow->Scroll(m_viewStartInScrollUnits, -1);                         // -1 means no change in this direction
    //    SetViewStart(m_viewStartInScrollUnits);
    //}
    // Refresh();
    // Update();
}

void ScrolledWindow::SetTipColor(wxColour color)
{
    if (m_rightScrollbar) m_rightScrollbar->SetTipColor(color);
    if (m_bottomScrollbar) m_bottomScrollbar->SetTipColor(color);
}

void ScrolledWindow::Refresh()
{
    // m_rightScrollbar->SetViewStart(0);
    // m_rightScrollbar->Refresh();
    // m_rightScrollbar->Update();
    // m_userPanel->Refresh();
    // m_bottomScrollbar->SetViewStart(0);
    // m_rightScrollbar->Refresh();
    // m_bottomScrollbar->Refresh();
}

void ScrolledWindow::SetBackgroundColour(wxColour color)
{
    wxWindow::SetBackgroundColour(color); 
    m_verticalSplitter->SetBackgroundColour(color); 
    m_userPanel->SetBackgroundColour(color);
    m_scroll_win->SetBackgroundColour(color);
}

void ScrolledWindow::SetMarginColor(wxColour color)
{
    if (m_rightScrollbar) m_rightScrollbar->SetMarginColor(color);
    if (m_bottomScrollbar) m_bottomScrollbar->SetMarginColor(color);
}

void ScrolledWindow::SetScrollbarColor(wxColour color)
{
    if (m_rightScrollbar) m_rightScrollbar->SetScrollbarColor(color);
    if (m_bottomScrollbar) m_bottomScrollbar->SetScrollbarColor(color);
}

void ScrolledWindow::SetScrollbarTip(int len)
{
    if (m_rightScrollbar) m_rightScrollbar->SetScrollbarTip(len);
    if (m_bottomScrollbar) m_bottomScrollbar->SetScrollbarTip(len);
}

void ScrolledWindow::SetVirtualSize(int x, int y) { SetScrollbars(1, 1, x, y); }

void ScrolledWindow::SetVirtualSize(wxSize &size) { SetScrollbars(1, 1, size.GetWidth(), size.GetHeight()); }

void ScrolledWindow::SetScrollbars(int pixelsPerUnitX, int pixelsPerUnitY, int noUnitsX, int noUnitsY, int xPos, int yPos, bool noRefresh)
{
    wxScrolled<wxWindow>::SetScrollbars(pixelsPerUnitX, pixelsPerUnitY, noUnitsX, noUnitsY, xPos, yPos, noRefresh);
    wxScrolled<wxWindow>::SetVirtualSize(pixelsPerUnitX * noUnitsX, pixelsPerUnitY * noUnitsY); // So that GetVirtualSize gives good values
    if (m_rightScrollbar) m_rightScrollbar->SetVirtualDim(pixelsPerUnitY, noUnitsY);
    if (m_bottomScrollbar) m_bottomScrollbar->SetVirtualDim(pixelsPerUnitX, noUnitsX);
}

void ScrolledWindow::OnSize(wxSizeEvent &event)
{
    int startX, startY, virtX, virtY, clientW, clientH;

    if (!m_verticalSplitter && !m_horizontalSplitter) return;

    GetViewStart(&startX, &startY);
    GetVirtualSize(&virtX, &virtY);
    GetClientSize(&clientW, &clientH);

    // trace / log in the output / console window
    // wxString str; str.sprintf("Actual=(%d,%d). Virtual=(%d,%d)\n", clientW, clientH, virtX, virtY); OutputDebugString(str);
    if (m_verticalSplitter) m_verticalSplitter->SetSize(clientW, clientH);
    if (m_horizontalSplitter) m_horizontalSplitter->SetSize(clientW, clientH);

    if (m_rightScrollbar) {
        if (clientH >= virtY) // hide the scrollbar by enlarging the user panel
        {
            // m_verticalSplitter->SetSashPosition(clientW);
            m_userPanel->SetSize(GetClientSize());
            m_rightScrollbar->SetSize(0, clientH);
            m_userPanel->Refresh();
            m_userPanel->Update();
        } else {
            // m_verticalSplitter->SetSashPosition(clientW - m_marginWidth); // resize the splitter panes
        }
        m_rightScrollbar->SetViewStart(startY);
        m_rightScrollbar->Refresh();
        m_rightScrollbar->Update(); // we want to repaint
    }
    if (m_bottomScrollbar) {
        if (clientW >= virtX) // hide the scrollbar by enlarging the user panel
        {
            m_horizontalSplitter->SetSashPosition(clientH); // we don't need horizontal scrollbar
            if (m_rightScrollbar)
                m_userPanel->SetSize(clientW - m_marginWidth, clientH); // don't hide the vertical scrollbar
            else
                m_userPanel->SetSize(GetClientSize());

            m_bottomScrollbar->SetSize(clientW, 0);
            m_userPanel->Refresh();
            m_userPanel->Update();
        } else {
            m_horizontalSplitter->SetSashPosition(clientH - m_marginWidth); // resize the splitter panes
        }
        m_bottomScrollbar->SetViewStart(startX);
        m_bottomScrollbar->Refresh();
        m_bottomScrollbar->Update(); // we want to repaint even if the panel gets smaller
    }
    Layout();
    AdjustScrollbars();
}

void ScrolledWindow::OnScroll(wxScrollWinEvent &event)
{
    int startX, startY;
    GetViewStart(&startX, &startY);
    if (m_rightScrollbar) {
        m_rightScrollbar->SetViewStart(startY);
        m_rightScrollbar->Refresh();
        m_rightScrollbar->Update();
    }
    if (m_bottomScrollbar) {
        m_bottomScrollbar->SetViewStart(startX);
        m_bottomScrollbar->Refresh();
        m_bottomScrollbar->Update();
    }
    //	event.Skip();	// then do the regular process // uncomment if you want to use the mouse and the trackpad in the scrolled panel
}

namespace Slic3r::GUI {

void SettingsScrolledWindow::AttachScrollbar(wxWindow* bar, int page_divisor, bool preset_sidebar,
                                             ScrollBackground background)
{
    m_scrollbar = bar;
    m_page_divisor = page_divisor;
    const bool parameter_surface = preset_parameter_surface(bar) != nullptr;
    m_preset_editor = parameter_surface || preset_sidebar;
    m_repaint_on_scroll = m_preset_editor && background == ScrollBackground::Fixed;
    ShowScrollbars(parameter_surface ? wxSHOW_SB_DEFAULT : wxSHOW_SB_NEVER, wxSHOW_SB_NEVER);
    if (m_repaint_on_scroll) {
#ifdef __WXMSW__
        // Compose the fixed gradient and the moving controls in the same buffer.
        SetDoubleBuffered(true);
#endif
        m_scroll_frame_timer.SetOwner(this);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { ApplyPendingScroll(); }, m_scroll_frame_timer.GetId());
    }
    bar->SetBackgroundStyle(wxBG_STYLE_PAINT);
    const auto refresh_hover = [bar](wxMouseEvent& event) {
        bar->Refresh(false);
        event.Skip();
    };
    bar->Bind(wxEVT_ENTER_WINDOW, refresh_hover);
    bar->Bind(wxEVT_LEAVE_WINDOW, refresh_hover);
    bar->Bind(wxEVT_PAINT, [this, bar](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(bar);
        if (!paint_settings_panel_background(dc, *bar)) {
            dc.SetBackground(wxBrush(bar->GetBackgroundColour()));
            dc.Clear();
        }
        m_last_thumb = ThumbRect();
        if (m_last_thumb.IsEmpty())
            return;
        const bool highlighted = bar->HasCapture() || bar->GetClientRect().Contains(bar->ScreenToClient(wxGetMousePosition()));
        if (m_preset_editor && !highlighted) {
            PopupListStyle::PaintThumb(dc, m_last_thumb);
            return;
        }
        const bool dark = wxGetApp().dark_mode();
        const wxColour colour(dark ? (highlighted ? "#E3E8EF" : "#B2BAC6") : (highlighted ? "#919CAB" : "#C5CBD5"));
        // Grow inward without changing the scroll range, hit area or viewport layout.
        wxRect thumb = m_last_thumb;
        if (highlighted) {
            thumb.width = std::min(bar->GetClientSize().x, bar->FromDIP(6));
            thumb.x = bar->GetClientSize().x - thumb.width;
        }
        const double radius = 0.5 * std::min(thumb.width, thumb.height);
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(colour));
            gc->DrawRoundedRectangle(thumb.x, thumb.y, thumb.width, thumb.height, radius);
        } else {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(colour));
            dc.DrawRoundedRectangle(thumb, radius);
        }
    });
    bar->Bind(wxEVT_LEFT_DOWN, [this, bar](wxMouseEvent& event) {
        const wxRect thumb = ThumbRect();
        if (thumb.IsEmpty())
            return;
        ComboBox::DismissActiveDropDown();
        if (event.GetY() >= thumb.y && event.GetY() < thumb.y + thumb.height) {
            CancelPendingScroll();
            m_thumb_anchor = event.GetY() - thumb.y;
            bar->CaptureMouse();
        } else {
            MovePage(event.GetY() < thumb.y ? -1 : 1);
        }
    });
    const auto drag_thumb = [this, bar](int pointer_y) {
        const wxRect thumb = ThumbRect();
        const int travel = TrackHeight() - thumb.height;
        if (thumb.IsEmpty() || travel <= 0)
            return;
        const int y = std::clamp(pointer_y - m_thumb_anchor - (m_preset_editor ? 0 : bar->FromDIP(4)), 0, travel);
        RequestScrollY(int(std::lround(double(y) * MaxScrollY() / travel)));
    };
    bar->Bind(wxEVT_MOTION, [bar, drag_thumb](wxMouseEvent& event) {
        if (bar->HasCapture())
            drag_thumb(event.GetY());
    });
    bar->Bind(wxEVT_LEFT_UP, [this, bar, drag_thumb](wxMouseEvent& event) {
        if (!bar->HasCapture())
            return;
        if (m_preset_editor || GetName() == "right_settings_scroll_surface")
            drag_thumb(event.GetY());
        if (m_repaint_on_scroll)
            ApplyPendingScroll();
        bar->ReleaseMouse();
        bar->Refresh(false);
    });
    bar->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this, bar](wxMouseCaptureLostEvent&) {
        CancelPendingScroll();
        bar->Refresh(false);
    });
    Bind(wxEVT_PAINT, [this](wxPaintEvent& event) {
        if (ThumbRect() != m_last_thumb)
            m_scrollbar->Refresh(false);
        event.Skip();
    });
}

bool SettingsScrolledWindow::HasVerticalOverflow() const
{
    return GetVirtualSize().y > GetClientSize().y;
}

void SettingsScrolledWindow::RefreshScrollbar()
{
    if (m_scrollbar)
        m_scrollbar->Refresh(false);
}

bool SettingsScrolledWindow::Layout()
{
    CancelPendingScroll();
    if (!m_scrollbar || !GetSizer())
        return wxScrolledWindow::Layout();

    // Keep wide preset rows reachable on a small display via horizontal scrolling.
    const auto client = GetClientSize(), content = GetVirtualSize();
    const int width = preset_parameter_surface(this) ? std::max(client.x, content.x) : client.x;
    GetSizer()->SetDimension(CalcScrolledPosition(wxPoint(0, 0)), wxSize(width, content.y));
    RefreshScrollbar();
    return true;
}

#ifdef __WXMSW__
static bool move_preset_children(wxWindow& viewport, const wxPoint& delta)
{
    const auto& children = viewport.GetChildren();
    if (children.empty())
        return true;

    HDWP batch = ::BeginDeferWindowPos(static_cast<int>(children.size()));
    if (!batch)
        return false;

    for (auto* child : children) {
        if (child->IsTopLevel() || !child->GetHandle())
            continue;
        const wxPoint position = child->GetPosition() + delta;
        // The old pixels include the background at the previous viewport position.
        batch = ::DeferWindowPos(batch, static_cast<HWND>(child->GetHandle()), nullptr,
                                 position.x, position.y, 0, 0,
                                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE | SWP_NOREDRAW | SWP_NOCOPYBITS | SWP_NOSENDCHANGING);
        if (!batch)
            return false;
    }
    return ::EndDeferWindowPos(batch) != FALSE;
}
#endif

void SettingsScrolledWindow::ScrollWindow(int dx, int dy, const wxRect* rect)
{
    const bool repaint_gradient = (dx != 0 || dy != 0) && m_repaint_on_scroll;
    if (repaint_gradient)
        CancelPendingScroll();
    bool moved = false;
#ifdef __WXMSW__
    if (repaint_gradient && !rect)
        moved = move_preset_children(*this, wxPoint(dx, dy));
#endif
    if (!moved)
        wxScrolledWindow::ScrollWindow(dx, dy, rect);
    if (repaint_gradient)
        Refresh(true, rect);
    if (dy != 0)
        RefreshScrollbar();
}

int SettingsScrolledWindow::VerticalUnit() const
{
    int x, y;
    GetScrollPixelsPerUnit(&x, &y);
    return std::max(1, y);
}

int SettingsScrolledWindow::MaxScrollY() const
{
    const int extent = std::max(0, GetVirtualSize().y - GetClientSize().y);
    const int unit = VerticalUnit();
    return (extent + unit - 1) / unit;
}

int SettingsScrolledWindow::TrackHeight() const
{
    return std::max(0, m_scrollbar->GetClientSize().y - 2 * (m_preset_editor ? 0 : m_scrollbar->FromDIP(4)));
}

wxRect SettingsScrolledWindow::ThumbRect() const
{
    const int maximum = MaxScrollY();
    const int track = TrackHeight();
    const int content = GetVirtualSize().y;
    if (maximum == 0 || track == 0 || content <= 0)
        return {};
    const int height = std::clamp(int(std::lround(double(track) * GetClientSize().y / content)),
                                  std::min(track, m_scrollbar->FromDIP(24)), track);
    int x, y;
    GetViewStart(&x, &y);
    const int top = (m_preset_editor ? 0 : m_scrollbar->FromDIP(4)) + int(std::lround(double(track - height) * std::clamp(y, 0, maximum) / maximum));
    const int bar_width = m_scrollbar->GetClientSize().x;
    const int width = std::min(bar_width, m_scrollbar->FromDIP(settings_process_scrollbar_thumb_width));
    return wxRect(bar_width - width, top, width, height);
}

int SettingsScrolledWindow::TargetScrollY() const
{
    return m_pending_scroll_y >= 0 ? m_pending_scroll_y : GetViewStart().y;
}

void SettingsScrolledWindow::RequestScrollY(int position)
{
    const int target = std::clamp(position, 0, MaxScrollY());
    if (target == TargetScrollY())
        return;
    if (!m_repaint_on_scroll) {
#ifdef __WXMSW__
        // The process list moves immediately, but its sibling thumb would
        // otherwise wait for WM_PAINT until the wheel input queue drains.
        if (m_scrollbar && GetName() == "right_settings_scroll_surface" && !IsFrozen() && IsShownOnScreen()) {
            m_pending_scroll_y = target;
            ApplyPendingScroll();
            return;
        }
#endif
        Scroll(-1, target);
        return;
    }

    // Drop intermediate positions when input arrives faster than painting.
    // Apply the first update immediately and keep the newest target for the next frame.
    m_pending_scroll_y = target;
    constexpr auto frame_interval = std::chrono::milliseconds(16);
    const auto elapsed = std::chrono::steady_clock::now() - m_last_scroll_frame;
    if (elapsed >= frame_interval) {
        ApplyPendingScroll();
    } else if (!m_scroll_frame_timer.IsRunning()) {
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(frame_interval - elapsed);
        if (!m_scroll_frame_timer.StartOnce(static_cast<int>(delay.count())))
            ApplyPendingScroll();
    }
}

void SettingsScrolledWindow::ApplyPendingScroll()
{
    m_scroll_frame_timer.Stop();
    const int target = std::exchange(m_pending_scroll_y, -1);
    if (target < 0 || !IsShownOnScreen())
        return;

    const int previous = GetViewStart().y;
    const int position = std::min(target, MaxScrollY());
    if (position == previous)
        return;

    m_last_scroll_frame = std::chrono::steady_clock::now();
    Scroll(-1, position);
#ifdef __WXMSW__
    if (GetViewStart().y != previous) {
        // Flush the dirty viewport and all its native descendants together.
        ::RedrawWindow(GetHandle(), nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
        m_scrollbar->Update();
    }
#endif
}

void SettingsScrolledWindow::CancelPendingScroll()
{
    if (m_pending_scroll_y >= 0) {
        m_pending_scroll_y = -1;
        m_scroll_frame_timer.Stop();
    }
}

bool SettingsScrolledWindow::HandlePixelScrollWheel(wxMouseEvent& event)
{
    ComboBox::DismissActiveDropDown();
    const int delta = event.GetWheelDelta();
    if (event.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || event.ShiftDown() || delta <= 0)
        return false;

    const bool page_scroll = event.IsPageScroll();
    const int pixels_per_action = page_scroll ? 1 : FromDIP(20) * event.GetLinesPerAction();
    m_wheel_remainder += event.GetWheelRotation() * pixels_per_action;
    const int distance = m_wheel_remainder / delta;
    m_wheel_remainder %= delta;
    if (distance != 0) {
        if (page_scroll)
            MovePage(-distance);
        else
            RequestScrollY(TargetScrollY() - distance);
    }
    return true;
}

void SettingsScrolledWindow::MovePage(int direction)
{
    const int page = std::max(1, int(std::lround(double(GetClientSize().y) / (m_page_divisor * VerticalUnit()))));
    RequestScrollY(TargetScrollY() + direction * page);
}

} // namespace Slic3r::GUI
