#include "CommandMenuPopup.hpp"

#ifdef __WXMSW__
#include "PopupListStyle.hpp"
#include "../GUI_App.hpp"
#include "../wxExtensions.hpp"
#include <wx/accel.h>
#include <wx/control.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/display.h>
#include <wx/eventfilter.h>
#include <wx/evtloop.h>
#include <wx/menu.h>
#include <wx/msw/wrapwin.h>
#include <wx/popupwin.h>
#include <wx/timer.h>
#include <wx/utils.h>
#include <wx/weakref.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace Slic3r::GUI {
namespace {

namespace style = PopupListStyle;

class MenuPopup : public wxPopupWindow
{
public:
    MenuPopup(wxWindow& owner, wxMenu& menu, const wxRect& anchor, const wxRect& work_area, bool submenu,
              const wxFont& label_font)
        // Use an owned popup HWND so the menu can be raised above the application.
        : wxPopupWindow(&owner, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS)
        , m_menu(menu)
        , m_label_font(label_font)
        , m_anchor(anchor)
        , m_work_area(work_area)
        , m_submenu(submenu)
    {
        if (!GetHandle())
            return;
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            if (m_layered) {
                wxPaintDC dc(this);
            } else {
                wxAutoBufferedPaintDC dc(this);
                Render(dc, false);
            }
        });
        Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
            event.Skip();
            if (m_updating_layout || !IsShown())
                return;
            LayoutForCurrentDPI();
            if (!m_layered)
                style::Shape(*this, Radius());
            Repaint();
            m_shadow.Sync(*this, Radius());
        });
        const HWND window = GetHandle();
        ::SetWindowLongPtr(window, GWL_EXSTYLE,
                           ::GetWindowLongPtr(window, GWL_EXSTYLE) | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW);

        // Move the newly created popup onto the target monitor first so GetDPI()
        // and FromDIP() reflect the display where the menu will appear rather than
        // the primary display at (0, 0).
        Move(m_work_area.GetTopLeft());
        LayoutForCurrentDPI();
    }

    bool Open()
    {
        m_layered = style::EnableRoundedPopup(*this, true);
        if (!m_layered)
            style::Shape(*this, Radius());

        const HWND window = GetHandle();
        wxWindowBase::Show(true);
        if (!::SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) ||
            !::IsWindowVisible(window))
            return false;

        // Showing a wxPopupWindow can deliver its first monitor-DPI transition and
        // resize the HWND to Windows' suggested_rect. Rebuild metrics and reapply
        // exact physical dimensions if DPI or size changed.
        if (GetDPI() != m_layout_dpi || GetClientSize() != m_target_size) {
            LayoutForCurrentDPI();
            if (!m_layered)
                style::Shape(*this, Radius());
        }

        Repaint();
        if (!m_layered)
            Update();
        m_shadow.Sync(*this, Radius());
        return true;
    }

    void Conceal()
    {
        m_shadow.Hide();
        if (HasCapture())
            ReleaseMouse();
        Hide();
    }

    void Dismiss()
    {
        Conceal();
        Destroy();
    }

    int Active() const { return m_active; }
    wxMenuItem* Item(int index) const { return index < 0 ? nullptr : m_rows[index].item; }

    int FindMnemonic(wxChar key) const
    {
        if (key == WXK_NONE)
            return -1;
        const wxString typed(key);
        for (int index = 0; index < int(m_rows.size()); ++index) {
            if (!Selectable(index))
                continue;
            wxString label;
            const int mnemonic = wxControl::FindAccelIndex(m_rows[index].item->GetItemLabel().BeforeFirst('\t'), &label);
            if (mnemonic >= 0 && label.Mid(mnemonic, 1).CmpNoCase(typed) == 0)
                return index;
        }
        return -1;
    }

    int HitTest(const wxPoint& point) const
    {
        if (!Body().Contains(point))
            return -1;
        const int y = point.y - Viewport().y + m_scroll;
        const auto it = std::upper_bound(m_rows.begin(), m_rows.end(), y,
            [](int y, const Row& row) { return y < row.top; });
        if (it == m_rows.begin())
            return -1;
        const int index = int(it - m_rows.begin()) - 1;
        return Selectable(index) && y < m_rows[index].top + m_rows[index].height ? index : -1;
    }

    void SetActive(int index, bool ensure_visible = false)
    {
        const bool changed = m_active != index;
        m_active = index;
        if (index >= 0 && ensure_visible) {
            const Row& row = m_rows[index];
            if (row.top < m_scroll) {
                ScrollTo(row.top);
                return;
            }
            if (row.top + row.height > m_scroll + Viewport().height) {
                ScrollTo(row.top + row.height - Viewport().height);
                return;
            }
        }
        if (changed)
            Repaint();
    }

    void MoveActive(int direction)
    {
        const int count = int(m_rows.size());
        int index = m_active >= 0 ? m_active : direction > 0 ? count - 1 : 0;
        for (int remaining = count; remaining > 0; --remaining) {
            index = (index + direction + count) % count;
            if (Selectable(index)) {
                SetActive(index, true);
                return;
            }
        }
    }

    wxRect SubmenuAnchor() const
    {
        const auto& row = m_rows[m_active];
        return wxRect(ClientToScreen(wxPoint(0, Viewport().y + row.top - m_scroll)),
                      wxSize(GetClientSize().x, row.height));
    }

    void ScrollWheel(const wxMouseEvent& mouse)
    {
        if (mouse.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || mouse.GetWheelDelta() == 0)
            return;
        m_wheel_rotation += mouse.GetWheelRotation();
        const int steps = m_wheel_rotation / mouse.GetWheelDelta();
        m_wheel_rotation %= mouse.GetWheelDelta();
        ScrollTo(m_scroll - steps * m_row_height * 3);
    }

    bool BeginThumbDrag(const wxPoint& point)
    {
        const auto bar = Scrollbar();
        wxRect hit_area = bar.track;
        if (hit_area.IsEmpty() || !hit_area.Inflate(FromDIP(3), 0).Contains(point))
            return false;
        m_thumb_offset = bar.thumb.Contains(wxPoint(bar.thumb.x, point.y)) ?
                         point.y - bar.thumb.y : bar.thumb.height / 2;
        CaptureMouse();
        DragThumb(point);
        return true;
    }

    void DragThumb(const wxPoint& point)
    {
        ScrollTo(style::ScrollForThumb(Scrollbar(), m_content_height, point.y - m_thumb_offset));
    }

protected:
    WXLRESULT MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam) override
    {
        // Deliver the click to the menu while keeping its owner active.
        if (message == WM_MOUSEACTIVATE)
            return MA_NOACTIVATE;
        return wxPopupWindow::MSWWindowProc(message, wparam, lparam);
    }

private:
    static constexpr int menu_row_height = 24;
    static constexpr int menu_vertical_inset = 4;
    static constexpr int menu_text_inset = 6;
    static constexpr int shortcut_gap = 14;
    static constexpr int max_recent_rows = 12;
    static constexpr int max_recent_width = 560;

    struct Row {
        wxMenuItem* item;
        int top;
        int height;
        wxString label;
        wxString shortcut;
    };

    bool Selectable(int index) const { return !Item(index)->IsSeparator() && Item(index)->IsEnabled(); }
    int Radius() const { return FromDIP(style::frame_radius); }
    wxRect Viewport() const
    {
        const wxSize size = GetClientSize();
        const int inset = FromDIP(menu_vertical_inset);
        return wxRect(0, inset, size.x, std::max(0, size.y - 2 * inset));
    }
    style::Scrollbar Scrollbar() const { return style::ScrollbarRects(*this, Viewport(), m_content_height, m_scroll); }
    wxRect Body() const { return style::RowBounds(*this, Viewport(), Scrollbar()); }

    bool Present()
    {
        return style::PresentRoundedPopup(*this, Radius(), [this](wxDC& dc) { Render(dc, true); });
    }

    void Repaint()
    {
        if (m_layered && Present())
            return;
        if (m_layered) {
            m_layered = false;
            style::EnableRoundedPopup(*this, false);
            style::Shape(*this, Radius());
        }
        Refresh(false);
    }

    void ScrollTo(int scroll)
    {
        m_scroll = std::clamp(scroll, 0, std::max(0, m_content_height - Viewport().height));
        Repaint();
    }

    wxDC& PrepareTextDC(wxDC& target, wxGCDC& graphics) const
    {
        // Use the toolbar's graphics renderer for both text measurement and drawing.
        auto* context = wxGraphicsContext::CreateFromUnknownDC(target);
        if (context)
            graphics.SetGraphicsContext(context);
        wxDC& dc = context ? static_cast<wxDC&>(graphics) : target;

        // wxMSW selects fonts at the DC's PPI. A fallback paint buffer may
        // still use 96 PPI even when the menu is on a higher-DPI monitor.
        wxFont font = GetFont();
        const int ppi = dc.GetPPI().y;
        if (ppi > 0 && m_layout_dpi.y > 0 && ppi != m_layout_dpi.y)
            font.SetFractionalPointSize(font.GetFractionalPointSize() * m_layout_dpi.y / ppi);
        dc.SetFont(font);
        return dc;
    }

    void PaintText(wxDC& target, const wxRect& body, const wxColour& disabled) const
    {
        wxGCDC graphics;
        wxDC& dc = PrepareTextDC(target, graphics);
        wxDCClipper clip(dc, body);
        const int inset = FromDIP(menu_text_inset);
        const int label_x = body.x + inset + m_icon_width;
        const int shortcut_x = body.GetRight() + 1 - inset - m_arrow_width;
        const int label_end = shortcut_x - m_shortcut_width - (m_shortcut_width ? FromDIP(shortcut_gap) : 0);
        const int text_height = dc.GetCharHeight();
        for (const Row& row : m_rows) {
            const int y = body.y + row.top - m_scroll;
            if (y > body.GetBottom())
                break;
            if (y + row.height <= body.y || row.item->IsSeparator())
                continue;
            dc.SetTextForeground(row.item->IsEnabled() ? style::TextColour() : disabled);
            const int text_y = y + (row.height - text_height) / 2;
            dc.DrawText(wxControl::Ellipsize(row.label, dc, wxELLIPSIZE_MIDDLE, std::max(1, label_end - label_x)),
                        label_x, text_y);
            if (!row.shortcut.empty())
                dc.DrawText(row.shortcut, shortcut_x - dc.GetTextExtent(row.shortcut).x, text_y);
        }
    }

    void Render(wxDC& dc, bool layered)
    {
        const wxRect body = Body();
        const int inset = FromDIP(menu_text_inset);
        const int stroke = std::max(1, FromDIP(1));
        const wxColour separator(wxGetApp().dark_mode() ? "#434D59" : "#D7DFE8");
        const wxColour disabled(wxGetApp().dark_mode() ? "#818B99" : "#737D8A");
        style::PaintFrame(dc, *this, *this, Radius(), wxNullColour, wxNullColour, layered);
        {
            wxDCClipper clip(dc, body);
            for (int index = 0; index < int(m_rows.size()); ++index) {
                const Row& row = m_rows[index];
                const int y = body.y + row.top - m_scroll;
                const wxRect bounds(body.x, y, body.width, row.height);
                if (!bounds.Intersects(body))
                    continue;
                const int center = y + row.height / 2;
                if (row.item->IsSeparator()) {
                    dc.SetPen(wxPen(separator, stroke));
                    dc.DrawLine(body.x + inset, center, body.GetRight() - inset, center);
                    continue;
                }
                if (index == m_active)
                    style::PaintRow(dc, *this, bounds, style::HoverColour());

                const wxColour text = row.item->IsEnabled() ? style::TextColour() : disabled;
                const int left = body.x + inset;
                const int right = body.GetRight() + 1 - inset;
                wxBitmap icon = create_popup_menu_item_bitmap(*row.item, *this);
                if (icon.IsOk()) {
                    if (!row.item->IsEnabled())
                        icon = icon.ConvertToDisabled();
                    if (icon.IsOk()) {
                        // The popup DC and row bounds both use physical pixels.
                        icon.SetScaleFactor(1.0);
                        dc.DrawBitmap(icon, left + (m_icon_width - icon.GetWidth()) / 2,
                                      center - icon.GetHeight() / 2, true);
                    }
                } else if (row.item->IsCheckable() && row.item->IsChecked()) {
                    dc.SetPen(wxPen(text, stroke));
                    const int mark = left + m_icon_width / 2;
                    dc.DrawLine(mark - FromDIP(4), center, mark - FromDIP(1), center + FromDIP(3));
                    dc.DrawLine(mark - FromDIP(1), center + FromDIP(3), mark + FromDIP(5), center - FromDIP(4));
                }
                if (row.item->GetSubMenu()) {
                    const int arrow_size = FromDIP(4);
                    dc.SetPen(wxPen(text, stroke));
                    dc.DrawLine(right - arrow_size, center - arrow_size, right, center);
                    dc.DrawLine(right, center, right - arrow_size, center + arrow_size);
                }
            }
        }
        // Finish native icon and line drawing before the graphics context takes over the DC.
        PaintText(dc, body, disabled);
        style::PaintThumb(dc, Scrollbar().thumb);
    }

    void LayoutForCurrentDPI()
    {
        if (m_updating_layout || !GetHandle())
            return;
        m_updating_layout = true;

        for (int pass = 0; pass < 2; ++pass) {
            m_layout_dpi = GetDPI();
            SetFont(style::ListFont(*this, m_label_font));

            m_rows.clear();
            m_content_height = 0;
            m_icon_width = 0;
            m_shortcut_width = 0;
            m_arrow_width = 0;

            wxClientDC client(this);
            wxGCDC graphics;
            wxDC& dc = PrepareTextDC(client, graphics);
            m_row_height = std::max(FromDIP(menu_row_height), dc.GetCharHeight() + FromDIP(4));
            int label_width = 0;
            for (wxMenuItem* item : m_menu.GetMenuItems()) {
                Row row{item, m_content_height, item->IsSeparator() ? FromDIP(5) : m_row_height, {}, {}};
                if (!item->IsSeparator()) {
                    row.label = item->GetItemLabelText();
                    row.shortcut = item->GetItemLabel().AfterFirst('\t');
                    label_width = std::max(label_width, dc.GetTextExtent(row.label).x);
                    m_icon_width = item->IsCheckable() || item->GetBitmapBundle().IsOk() ? FromDIP(20) : m_icon_width;
                    m_shortcut_width = std::max(m_shortcut_width, dc.GetTextExtent(row.shortcut).x);
                    m_arrow_width = item->GetSubMenu() ? FromDIP(16) : m_arrow_width;
                }
                m_content_height += row.height;
                m_rows.push_back(std::move(row));
            }

            const int padding = FromDIP(menu_vertical_inset);
            const int text_padding = FromDIP(style::outer_inset) + FromDIP(menu_text_inset);
            int max_height = m_work_area.height;
            int max_width = m_work_area.width;
            // wxFileHistory assigns wxID_FILE1 to the first recent project.
            if (m_submenu && !m_rows.empty() && m_rows.front().item->GetId() == wxID_FILE1) {
                const int rows = std::clamp((max_height / 2 - 2 * padding) / m_row_height, 1, max_recent_rows);
                max_height = std::min(max_height, rows * m_row_height + 2 * padding);
                max_width = std::min(max_width / 2, FromDIP(max_recent_width));
            }
            const int height = std::min(m_content_height + 2 * padding, max_height);
            const bool scroll = m_content_height > height - 2 * padding;
            const int extra = m_icon_width + m_arrow_width + m_shortcut_width +
                              (m_shortcut_width ? FromDIP(shortcut_gap) : 0) +
                              (scroll ? FromDIP(style::scrollbar_gap + style::scrollbar_width) : 0);
            const int min_width = FromDIP(112);
            int width = std::min(std::max(min_width, label_width + extra + 2 * text_padding), max_width);
            const int gap = m_submenu ? 0 : FromDIP(style::anchor_gap);
            int x = m_submenu ? m_anchor.GetRight() + 1 : m_anchor.x;
            int y = m_submenu ? m_anchor.y - padding : m_anchor.GetBottom() + 1 + gap;
            if (m_submenu) {
                // Keep the parent clickable even when neither side fits the full label.
                const int left = m_anchor.x - m_work_area.x;
                const int right = m_work_area.GetRight() - m_anchor.GetRight();
                width = std::min(width, std::max({min_width, left, right}));
                if (width > right && left > right)
                    x = m_anchor.x - width;
            }
            if (!m_submenu && y + height > m_work_area.GetBottom() + 1 &&
                m_anchor.y - m_work_area.y > m_work_area.GetBottom() - m_anchor.GetBottom())
                y = m_anchor.y - height - gap;
            const int clamped_x = std::clamp(x, m_work_area.x, m_work_area.GetRight() + 1 - width);
            const int clamped_y = std::clamp(y, m_work_area.y, m_work_area.GetBottom() + 1 - height);
            m_target_size = wxSize(width, height);
            SetSize(clamped_x, clamped_y, width, height);
            if (GetDPI() == m_layout_dpi) {
                if (GetClientSize() != m_target_size)
                    SetSize(clamped_x, clamped_y, width, height);
                break;
            }
        }

        m_scroll = std::clamp(m_scroll, 0, std::max(0, m_content_height - Viewport().height));
        m_updating_layout = false;
    }

    wxMenu& m_menu;
    const wxFont m_label_font;
    wxRect m_anchor;
    wxRect m_work_area;
    bool m_submenu = false;
    wxSize m_layout_dpi;
    wxSize m_target_size;
    bool m_updating_layout = false;
    std::vector<Row> m_rows;
    int m_content_height = 0;
    int m_row_height = 0;
    int m_icon_width = 0;
    int m_shortcut_width = 0;
    int m_arrow_width = 0;
    int m_scroll = 0;
    int m_active = -1;
    int m_wheel_rotation = 0;
    int m_thumb_offset = 0;
    bool m_layered = false;
    style::LightPopupShadow m_shadow;
};

class MenuSession : public wxEventFilter
{
public:
    MenuSession(wxWindow& owner, wxMenu& menu, const wxRect& anchor, const wxFont& label_font)
        : m_owner(&owner), m_frame(wxGetTopLevelParent(&owner)), m_menu(menu), m_label_font(label_font), m_anchor(anchor)
    {
        m_submenu_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            if (m_closing || m_popups.empty())
                return;
            // Only the deepest popup can have a pending submenu.
            auto* popup = m_popups.back().get();
            if (!popup)
                return;
            const int row = popup->HitTest(popup->ScreenToClient(wxGetMousePosition()));
            auto* item = popup->Item(row);
            if (row == popup->Active() && item && item->GetSubMenu())
                Activate(m_popups.size() - 1, false);
        });
    }

    bool OpenRoot() { return Open(m_menu, m_anchor, false); }

    wxMenuItem* Run()
    {
        if (m_popups.empty())
            return nullptr;
        wxEvtHandler::AddFilter(this);
        m_loop.Run();
        wxEvtHandler::RemoveFilter(this);
        CloseAfter(0);
        return m_selected;
    }

private:
    bool Open(wxMenu& menu, const wxRect& anchor, bool submenu)
    {
        if (menu.GetMenuItemCount() == 0 || !m_frame || !m_frame->IsShownOnScreen())
            return false;
        const int display = wxDisplay::GetFromPoint(anchor.GetTopLeft());
        const wxRect work_area = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea();
        if (work_area.IsEmpty())
            return false;
        auto* popup = new MenuPopup(*m_frame, menu, anchor, work_area, submenu, m_label_font);
        if (!popup->GetHandle()) {
            delete popup;
            return false;
        }
        m_popups.emplace_back(popup);
        if (!popup->Open()) {
            CloseAfter(m_popups.size() - 1);
            return false;
        }
        return true;
    }

    void CloseAfter(size_t count)
    {
        m_submenu_timer.Stop();
        while (m_popups.size() > count) {
            if (auto* popup = m_popups.back().get())
                popup->Dismiss();
            m_popups.pop_back();
        }
    }

    void Finish(wxMenuItem* item = nullptr)
    {
        m_selected = item;
        m_closing = true;
        m_submenu_timer.Stop();
        for (auto it = m_popups.rbegin(); it != m_popups.rend(); ++it) {
            if (auto* popup = it->get())
                popup->Conceal();
        }
        m_loop.ScheduleExit();
    }

    void Activate(size_t level, bool keyboard)
    {
        auto& popup = *m_popups[level];
        wxMenuItem* item = popup.Item(popup.Active());
        if (!item || !item->IsEnabled())
            return;
        if (wxMenu* submenu = item->GetSubMenu()) {
            if (m_popups.size() == level + 1)
                Open(*submenu, popup.SubmenuAnchor(), true);
            if (keyboard && m_popups.size() > level + 1)
                m_popups.back()->MoveActive(1);
        } else {
            Finish(item);
        }
    }

    static wxMenuItem* FindShortcut(wxMenu& menu, int key, int modifiers)
    {
        for (wxMenuItem* item : menu.GetMenuItems()) {
            if (item->IsSeparator() || !item->IsEnabled())
                continue;
            if (wxMenu* submenu = item->GetSubMenu()) {
                if (auto* match = FindShortcut(*submenu, key, modifiers))
                    return match;
            } else {
                const std::unique_ptr<wxAcceleratorEntry> shortcut(item->GetAccel());
                if (shortcut && shortcut->GetKeyCode() == key && shortcut->GetFlags() == modifiers)
                    return item;
            }
        }
        return nullptr;
    }

    int OnKey(const wxKeyEvent& key)
    {
        m_submenu_timer.Stop();
        const int code = key.GetKeyCode();
        if (code == WXK_CONTROL || code == WXK_SHIFT)
            return Event_Processed;
        const int modifiers = (key.ControlDown() ? wxACCEL_CTRL : 0) |
                              (key.ShiftDown() ? wxACCEL_SHIFT : 0) |
                              (key.AltDown() ? wxACCEL_ALT : 0);
        if (auto* item = FindShortcut(m_menu, code, modifiers)) {
            Finish(item);
            return Event_Processed;
        }
        const size_t last = m_popups.size() - 1;
        switch (code) {
        case WXK_ESCAPE:
            Finish();
            break;
        case WXK_LEFT:
            if (last > 0)
                CloseAfter(last);
            break;
        case WXK_RIGHT:
            if (auto* item = m_popups.back()->Item(m_popups.back()->Active()); item && item->GetSubMenu())
                Activate(last, true);
            break;
        case WXK_UP:
        case WXK_DOWN:
            m_popups.back()->MoveActive(key.GetKeyCode() == WXK_DOWN ? 1 : -1);
            break;
        case WXK_RETURN:
        case WXK_NUMPAD_ENTER:
            Activate(last, true);
            break;
        default:
            if (key.ControlDown() || key.AltDown() || code == WXK_ALT || (code >= WXK_F1 && code <= WXK_F24)) {
                Finish();
                return Event_Skip;
            }
            if (const int mnemonic = m_popups.back()->FindMnemonic(key.GetUnicodeKey()); mnemonic >= 0) {
                m_popups.back()->SetActive(mnemonic, true);
                Activate(last, true);
            }
            break;
        }
        return Event_Processed;
    }

    static int SubmenuDelay()
    {
        UINT delay = 0;
        if (::SystemParametersInfo(SPI_GETMENUSHOWDELAY, 0, &delay, 0) && delay > 0)
            return int(delay);
        return 500;
    }

    static bool MovingTowardSubmenu(const wxRect& parent, const wxRect& child,
                                    const wxPoint& previous, const wxPoint& pointer)
    {
        if (!parent.Contains(previous))
            return false;

        const int edge = child.x >= parent.x ? child.x : child.GetRight();
        const int distance = edge - previous.x;
        if (distance == 0)
            return false;

        const double progress = double(pointer.x - previous.x) / distance;
        if (progress <= 0 || progress > 1)
            return false;

        const double top = previous.y + (child.y - previous.y) * progress;
        const double bottom = previous.y + (child.GetBottom() - previous.y) * progress;
        return pointer.y >= top - 1 && pointer.y <= bottom + 1;
    }

    int FilterEvent(wxEvent& event) override
    {
        if (m_closing)
            return Event_Skip;
        const auto type = event.GetEventType();
        if ((type == wxEVT_ACTIVATE && event.GetEventObject() == m_frame.get() &&
             !static_cast<wxActivateEvent&>(event).GetActive()) ||
            (type == wxEVT_ACTIVATE_APP && !static_cast<wxActivateEvent&>(event).GetActive()) ||
            (type == wxEVT_DESTROY && (event.GetEventObject() == m_owner.get() || event.GetEventObject() == m_frame.get()))) {
            Finish();
            return Event_Skip;
        }
        if (type == wxEVT_CHAR_HOOK)
            return OnKey(static_cast<const wxKeyEvent&>(event));

        const bool left_down = type == wxEVT_LEFT_DOWN || type == wxEVT_LEFT_DCLICK;
        if (type != wxEVT_MOTION && !left_down && type != wxEVT_LEFT_UP &&
            type != wxEVT_RIGHT_DOWN && type != wxEVT_MIDDLE_DOWN && type != wxEVT_MOUSEWHEEL)
            return Event_Skip;
        const auto& mouse = static_cast<const wxMouseEvent&>(event);
        const auto* source = dynamic_cast<const wxWindow*>(event.GetEventObject());
        const wxPoint screen = source ? source->ClientToScreen(mouse.GetPosition()) : wxGetMousePosition();
        const wxPoint previous = m_last_pointer;
        if (type == wxEVT_MOTION)
            m_last_pointer = screen;
        if (m_submenu_timer.IsRunning() && (type != wxEVT_MOTION || !m_popups.back()->GetScreenRect().Contains(screen)))
            m_submenu_timer.Stop();
        if (m_dragging) {
            if (type == wxEVT_MOTION && m_dragging->HasCapture())
                m_dragging->DragThumb(m_dragging->ScreenToClient(screen));
            if (type == wxEVT_LEFT_UP || !m_dragging->HasCapture()) {
                auto* popup = m_dragging.get();
                m_dragging.Release();
                if (popup->HasCapture())
                    popup->ReleaseMouse();
            }
            return Event_Processed;
        }
        for (size_t level = m_popups.size(); level > 0; --level) {
            auto& popup = *m_popups[level - 1];
            const wxRect bounds = popup.GetScreenRect();
            if (!bounds.Contains(screen))
                continue;
            const wxPoint point = popup.ScreenToClient(screen);
            if (type == wxEVT_MOUSEWHEEL) {
                CloseAfter(level);
                popup.SetActive(-1);
                popup.ScrollWheel(mouse);
            } else if (left_down && popup.BeginThumbDrag(point)) {
                CloseAfter(level);
                popup.SetActive(-1);
                m_dragging = wxWeakRef<MenuPopup>(&popup);
            } else if (type == wxEVT_MOTION || left_down || type == wxEVT_LEFT_UP) {
                const int row = popup.HitTest(point);
                if (popup.Active() != row) {
                    // Keep the open child while the pointer crosses the rim or heads into it.
                    if (type == wxEVT_MOTION && level < m_popups.size()) {
                        const auto* child = m_popups[level].get();
                        if (child && (row < 0 || screen == previous ||
                                      MovingTowardSubmenu(bounds, child->GetScreenRect(), previous, screen)))
                            return Event_Processed;
                    }
                    CloseAfter(level);
                    popup.SetActive(row);
                }
                auto* item = popup.Item(row);
                if (type == wxEVT_MOTION && item && item->GetSubMenu() && level == m_popups.size() &&
                    screen != previous && !mouse.LeftIsDown() && !m_submenu_timer.IsRunning())
                    m_submenu_timer.StartOnce(SubmenuDelay());
                if (left_down)
                    m_pressed = item;
                if (type == wxEVT_LEFT_UP) {
                    if (m_pressed && m_pressed == item)
                        Activate(level - 1, false);
                    m_pressed = nullptr;
                }
            }
            return Event_Processed;
        }

        if (left_down || type == wxEVT_RIGHT_DOWN || type == wxEVT_MIDDLE_DOWN) {
            Finish();
            // A repeated click on the menu's own toolbar button dismisses it.
            return m_anchor.Contains(screen) ? Event_Processed : Event_Skip;
        }
        if (type == wxEVT_LEFT_UP)
            m_pressed = nullptr;
        if (type == wxEVT_MOTION && !m_popups.empty())
            m_popups.back()->SetActive(-1);
        return Event_Skip;
    }

    wxWeakRef<wxWindow> m_owner;
    wxWeakRef<wxWindow> m_frame;
    wxMenu& m_menu;
    const wxFont m_label_font;
    wxRect m_anchor;
    wxPoint m_last_pointer = wxGetMousePosition();
    wxGUIEventLoop m_loop;
    wxTimer m_submenu_timer;
    std::vector<wxWeakRef<MenuPopup>> m_popups;
    wxWeakRef<MenuPopup> m_dragging;
    wxMenuItem* m_selected = nullptr;
    wxMenuItem* m_pressed = nullptr;
    bool m_closing = false;
};

} // namespace

void ShowCommandMenu(wxWindow& owner, wxMenu& menu, const wxRect& anchor, const wxFont& label_font)
{
    {
        wxMenuInvokingWindowSetter invoking(menu, &owner);
        menu.UpdateUI();
    }

    wxWeakRef<wxWindow> live_owner(&owner);
    MenuSession session(owner, menu, anchor, label_font);
    if (!session.OpenRoot()) {
        if (live_owner && !live_owner->IsBeingDeleted() && menu.GetMenuItemCount() != 0)
            live_owner->PopupMenu(&menu, live_owner->ScreenToClient(anchor.GetBottomLeft() + wxPoint(0, 1)));
        return;
    }
    wxMenuItem* selected = session.Run();
    if (!selected || !live_owner || live_owner->IsBeingDeleted())
        return;

    wxMenuInvokingWindowSetter invoking(menu, live_owner.get());
    if (selected->IsCheckable())
        selected->Check(selected->IsRadio() || !selected->IsChecked());
    selected->GetMenu()->SendEvent(selected->GetId(), selected->IsCheckable() ? int(selected->IsChecked()) : -1);
}

} // namespace Slic3r::GUI
#endif
