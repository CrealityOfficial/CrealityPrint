#include "DialogScroll.hpp"

#include <wx/sizer.h>

#ifdef __WXMSW__
#include <wx/dcbuffer.h>
#include <wx/msw/wrapwin.h>
#include <wx/weakref.h>
#include <algorithm>
#include <cmath>
#include "PopupListStyle.hpp"
#endif

namespace Slic3r::GUI::DialogStyle {

#ifdef __WXMSW__
namespace {

class MultilineEditor final : public wxTextCtrl
{
public:
    MultilineEditor(wxWindow* parent, const wxString& value, const wxSize& size, long style)
    {
        Create(parent, wxID_ANY, value, wxDefaultPosition, size, style | wxTE_MULTILINE | wxTE_NO_VSCROLL);
    }

protected:
    WXDWORD MSWGetStyle(long flags, WXDWORD* exstyle) const override
    {
        // Keep editing, selection and caret tracking native without WS_VSCROLL.
        return wxTextCtrl::MSWGetStyle(flags, exstyle) | ES_AUTOVSCROLL;
    }
};

struct ScrollRange
{
    int count = 0;
    int page = 0;
    int first = 0;
    int maximum() const { return std::max(0, count - page); }
};

ScrollRange text_range(wxTextCtrl& editor)
{
    const auto hwnd = editor.GetHandle();
    RECT bounds{};
    ::SendMessageW(hwnd, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&bounds));
    const int lines = int(bounds.bottom - bounds.top) / std::max(1, editor.GetCharHeight());
    return {int(::SendMessageW(hwnd, EM_GETLINECOUNT, 0, 0)), std::max(1, lines),
            int(::SendMessageW(hwnd, EM_GETFIRSTVISIBLELINE, 0, 0))};
}

// Use the control's own scroll units (wrapped text lines, rows, or pixels).
// Bind to the real paint target: a data view scrolls its inner window.
class ScrollTrack final : public wxWindow
{
public:
    ScrollTrack(wxWindow& view, int orientation, bool require_focus = false)
        : wxWindow(view.GetParent(), wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE),
          m_view(&view), m_vertical(orientation == wxVERTICAL), m_require_focus(require_focus)
    {
        SetName(m_vertical ? "dialog_vertical_scrollbar" : "dialog_horizontal_scrollbar");
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetMinSize(m_vertical ? wxSize(FromDIP(10), 0) : wxSize(0, FromDIP(10)));
        DisableFocusFromKeyboard();
        Show(view.IsShown() && m_vertical);
        auto* helper = dynamic_cast<wxScrollHelperBase*>(&view);
        wxWindow* target = helper ? helper->GetTargetWindow() : &view;
        target->Bind(wxEVT_PAINT, &ScrollTrack::on_view_paint, this);
        view.Bind(wxEVT_SHOW, &ScrollTrack::on_view_show, this);
        if (!helper)
            view.Bind(wxEVT_MOUSEWHEEL, &ScrollTrack::wheel, this);
        Bind(wxEVT_MOUSEWHEEL, &ScrollTrack::wheel, this);
        Bind(wxEVT_PAINT, &ScrollTrack::paint, this);
        Bind(wxEVT_ENTER_WINDOW, &ScrollTrack::hover, this);
        Bind(wxEVT_LEAVE_WINDOW, &ScrollTrack::hover, this);
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
            const auto range = current();
            const wxRect thumb = thumb_rect(range);
            if (thumb.IsEmpty())
                return;
            const int offset = axis(e.GetPosition()) - axis(thumb.GetPosition());
            if (offset >= 0 && offset < extent(thumb.GetSize())) {
                m_anchor = offset;
                CaptureMouse();
                Refresh(false);
            } else {
                scroll_to(range, range.first + (offset < 0 ? -range.page : range.page));
            }
        });
        Bind(wxEVT_MOTION, [this](wxMouseEvent& e) {
            if (HasCapture())
                drag(e.GetPosition());
        });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& e) {
            if (HasCapture()) {
                drag(e.GetPosition());
                ReleaseMouse();
                Refresh(false);
            }
        });
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) { Refresh(false); });
    }

    bool AcceptsFocus() const override { return false; }

private:
    int axis(wxPoint point) const { return m_vertical ? point.y : point.x; }
    int extent(wxSize size) const { return m_vertical ? size.y : size.x; }

    ScrollRange current() const
    {
        if (!m_view || m_view->IsBeingDeleted())
            return {};
        if (auto* helper = dynamic_cast<wxScrollHelperBase*>(m_view.get())) {
            const int direction = m_vertical ? wxVERTICAL : wxHORIZONTAL;
            return {helper->GetScrollLines(direction), helper->GetScrollPageSize(direction), axis(helper->GetViewStart())};
        }
        if (auto* editor = dynamic_cast<wxTextCtrl*>(m_view.get()))
            return text_range(*editor);
        return {};
    }

    wxRect thumb_rect(const ScrollRange& range) const
    {
        const wxSize size = GetClientSize();
        const int length = extent(size);
        const int breadth = m_vertical ? size.x : size.y;
        if (!range.maximum() || range.page <= 0 || length <= 1 || breadth <= 0)
            return {};
        const int span = std::clamp(int(std::lround(double(length) * range.page / range.count)),
                                    std::min(length - 1, FromDIP(24)), length - 1);
        const int pos = int(std::lround(double(length - span) * std::clamp(range.first, 0, range.maximum()) / range.maximum()));
        const int width = std::min(breadth, FromDIP(m_hovered || HasCapture() ? 6 : 4));
        const int inset = (breadth - width) / 2;
        return m_vertical ? wxRect(inset, pos, width, span) : wxRect(pos, inset, span, width);
    }

    void scroll_to(const ScrollRange& range, int position)
    {
        const int target = std::clamp(position, 0, range.maximum());
        if (!m_view || target == range.first)
            return;
        if (auto* helper = dynamic_cast<wxScrollHelperBase*>(m_view.get()))
            helper->Scroll(m_vertical ? -1 : target, m_vertical ? target : -1);
        else
            ::SendMessageW(m_view->GetHandle(), EM_LINESCROLL, 0, target - range.first);
        Refresh(false);
    }

    void drag(wxPoint point)
    {
        const auto range = current();
        const int travel = extent(GetClientSize()) - extent(thumb_rect(range).GetSize());
        if (travel > 0) {
            const int pos = std::clamp(axis(point) - m_anchor, 0, travel);
            scroll_to(range, int(std::lround(double(pos) * range.maximum() / travel)));
        }
    }

    void wheel(wxMouseEvent& e)
    {
        const auto range = current();
        const int delta = e.GetWheelDelta();
        if (!m_view || !range.maximum() || delta <= 0 || (m_vertical && (e.ShiftDown() || e.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL)) ||
            (m_require_focus && e.GetEventObject() == m_view.get() && !m_view->HasFocus())) {
            e.Skip();
            return;
        }
        const int lines = e.IsPageScroll() ? range.page : e.GetLinesPerAction();
        m_wheel_remainder += e.GetWheelRotation() * lines * (e.GetWheelAxis() == wxMOUSE_WHEEL_HORIZONTAL ? -1 : 1);
        scroll_to(range, range.first - m_wheel_remainder / delta);
        m_wheel_remainder %= delta;
    }

    void paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(m_view ? m_view->GetBackgroundColour() : GetParent()->GetBackgroundColour()));
        dc.Clear();
        m_thumb = thumb_rect(current());
        PopupListStyle::PaintThumb(dc, m_thumb);
    }

    void hover(wxMouseEvent& event)
    {
        m_hovered = event.Entering();
        Refresh(false);
        event.Skip();
    }

    void on_view_show(wxShowEvent& e)
    {
        Show(e.IsShown() && (m_vertical || current().maximum() > 0));
        e.Skip();
    }

    void on_view_paint(wxPaintEvent& e)
    {
        e.Skip();
        const auto range = current();
        if (thumb_rect(range) != m_thumb)
            Refresh(false);
        // Do not re-enter layout while the data view is drawing rows.
        if (!m_vertical && !m_pending && IsShown() != (range.maximum() > 0)) {
            m_pending = true;
            CallAfter([this] {
                m_pending = false;
                if (m_view && Show(m_view->IsShown() && current().maximum() > 0) && GetContainingSizer())
                    GetContainingSizer()->Layout();
            });
        }
    }

    wxWeakRef<wxWindow> m_view;
    wxRect m_thumb;
    const bool m_vertical;
    const bool m_require_focus;
    bool m_hovered = false;
    bool m_pending = false;
    int m_anchor = 0;
    int m_wheel_remainder = 0;
};

} // namespace

bool ScrollView::Layout()
{
    if (!GetSizer())
        return wxScrolledWindow::Layout();
    GetSizer()->SetDimension(CalcScrolledPosition(wxPoint(0, 0)), GetVirtualSize());
    return true;
}

wxWindow* PresetScrollBar(wxTextCtrl& editor)
{
    return new ScrollTrack(editor, wxVERTICAL, true);
}

bool TextOverflows(wxTextCtrl& editor)
{
    return text_range(editor).maximum() > 0;
}
#endif

wxTextCtrl* MultilineText(wxWindow* parent, const wxString& value, long style, const wxSize& size)
{
#ifdef __WXMSW__
    return new MultilineEditor(parent, value, size, style);
#else
    return new wxTextCtrl(parent, wxID_ANY, value, wxDefaultPosition, size, style | wxTE_MULTILINE);
#endif
}

wxSizer* ScrollArea(wxWindow& view, bool horizontal)
{
    auto* area = new wxBoxSizer(wxHORIZONTAL);
#ifdef __WXMSW__
    if (auto* helper = dynamic_cast<wxScrollHelperBase*>(&view)) {
        helper->ShowScrollbars(horizontal ? wxSHOW_SB_NEVER : wxSHOW_SB_DEFAULT, wxSHOW_SB_NEVER);
    } else if (horizontal || !dynamic_cast<wxTextCtrl*>(&view) || !view.HasFlag(wxTE_NO_VSCROLL)) {
        wxFAIL_MSG("ScrollArea requires a scrolled view or a multiline editor");
        area->Add(&view, 1, wxEXPAND);
        return area;
    }

    if (horizontal) {
        auto* column = new wxBoxSizer(wxVERTICAL);
        column->Add(&view, 1, wxEXPAND);
        column->Add(new ScrollTrack(view, wxHORIZONTAL), 0, wxEXPAND);
        area->Add(column, 1, wxEXPAND);
    } else
#endif
        area->Add(&view, 1, wxEXPAND);
#ifdef __WXMSW__
    area->Add(new ScrollTrack(view, wxVERTICAL), 0, wxEXPAND);
#endif
    return area;
}

} // namespace Slic3r::GUI::DialogStyle
