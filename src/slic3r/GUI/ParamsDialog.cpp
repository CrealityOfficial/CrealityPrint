#include "ParamsDialog.hpp"
#include "I18N.hpp"
#include "ParamsPanel.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Tab.hpp"
#include "Widgets/DialogOutline.hpp"
#ifdef __WXOSX__
#include "Search.hpp"
#include "Widgets/ComboBox.hpp"
#endif
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/scopeguard.h>
#include <wx/wupdlock.h>
#ifdef __WXMSW__
#include <windowsx.h>
#include <dwmapi.h>
#include <algorithm>
#endif

#include "libslic3r/Utils.hpp"

namespace pt = boost::property_tree;
typedef pt::ptree JSON;

namespace Slic3r { 
namespace GUI {

// Get the work area (screen minus taskbar) for the display containing the given window
static wxRect get_display_client_area(wxWindow* window) {
    const auto idx = wxDisplay::GetFromWindow(window);
    wxDisplay display(idx != wxNOT_FOUND ? idx : 0u);
    return display.GetClientArea();
}
static wxSize get_params_dialog_default_size(wxWindow* window)
{
    return window->FromDIP(wxSize(1039, wxGetApp().dark_mode() ? 712 : 711));
}
static void adjust_dialog_in_screen(DPIDialog* dialog, int max_dip_w = 0, int max_dip_h = 0) {
    wxRect screen_rect = get_display_client_area(dialog);
    int    pos_x       = dialog->GetPosition().x;
    int    pos_y       = dialog->GetPosition().y;
    int    size_x      = dialog->GetSize().x;
    int    size_y      = dialog->GetSize().y;
    int max_w = (int)(screen_rect.width * 0.90);
    int max_h = (int)(screen_rect.height * 0.90);
    if (max_dip_w > 0) max_w = std::min(max_w, (int)dialog->FromDIP(max_dip_w));
    if (max_dip_h > 0) max_h = std::min(max_h, (int)dialog->FromDIP(max_dip_h));
    bool resized = false;
    if (size_x > max_w) { size_x = max_w; resized = true; }
    if (size_y > max_h) { size_y = max_h; resized = true; }
    if (resized) { dialog->SetSize(size_x, size_y); }
    int dialog_x = pos_x;
    int dialog_y = pos_y;
    if (dialog_x + size_x > screen_rect.x + screen_rect.width) {
        dialog_x = screen_rect.x + screen_rect.width - size_x;
    }
    if (dialog_y + size_y > screen_rect.y + screen_rect.height) {
        dialog_y = screen_rect.y + screen_rect.height - size_y;
    }
    if (dialog_x < screen_rect.x) { dialog_x = screen_rect.x; }
    if (dialog_y < screen_rect.y) { dialog_y = screen_rect.y; }
    if (pos_x != dialog_x || pos_y != dialog_y) {
        dialog->SetPosition(wxPoint(dialog_x, dialog_y));
    }
}
static void apply_params_dialog_size(DPIDialog* dialog)
{
    dialog->SetSizeHints(wxDefaultSize, wxDefaultSize);
    dialog->SetMinSize(wxDefaultSize);
    dialog->SetSize(get_params_dialog_default_size(dialog));
    adjust_dialog_in_screen(dialog);
}


ParamsDialog::ParamsDialog(wxWindow * parent)
    : DPIDialog(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
#ifdef __WXOSX__
        wxCAPTION | wxCLOSE_BOX |
#endif
        wxRESIZE_BORDER | wxCLIP_CHILDREN)
{
#ifdef __WXOSX__
    // On macOS these lists capture the mouse but leave keyboard focus in
    // the editor. Dismiss the list before DPIDialog handles Escape.
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
        if (!IsEscapeKey(event)) {
            event.Skip();
            return;
        }
        auto* captured = wxWindow::GetCapture();
        if (auto* search = dynamic_cast<Search::SearchDialog*>(captured))
            search->Die();
        else if (dynamic_cast<DropDown*>(captured))
            ComboBox::DismissActiveDropDown();
        else if (captured)
            event.DoAllowNextEvent();
        else
            Close();
    });
#else
    SetBackgroundStyle(wxBG_STYLE_PAINT);
#ifdef __WXMSW__
    // Let Windows activate this owned dialog with the app, without giving
    // the dialog its own taskbar button.
    const HWND hwnd = GetHandle();
    const LONG_PTR extended_style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, extended_style & ~(WS_EX_APPWINDOW | WS_EX_TOOLWINDOW));
    if (parent && ::GetWindow(hwnd, GW_OWNER) != parent->GetHandle())
        ::SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(parent->GetHandle()));

    // The whole frame, including the border, is painted in the client area.
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
    ::DwmSetWindowAttribute(GetHandle(), DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    const COLORREF no_border = 0xfffffffe; // DWMWA_COLOR_NONE
    ::DwmSetWindowAttribute(GetHandle(), DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    const BOOL disable_transitions = TRUE;
    ::DwmSetWindowAttribute(GetHandle(), DWMWA_TRANSITIONS_FORCEDISABLED, &disable_transitions, sizeof(disable_transitions));
    hide_dialog_size_grip(hwnd);
    m_outline = std::make_shared<PresetDialogOutline>(*this);
    Bind(wxEVT_MOVE, [outline = m_outline](wxMoveEvent& event) {
        outline->sync(wxGetApp().dark_mode());
        event.Skip();
    });
#endif
    Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
#ifdef __WXMSW__
        wxPaintDC dc(this);
#else
        wxAutoBufferedPaintDC dc(this);
#endif
        const bool dark = wxGetApp().dark_mode();
        const wxRect bounds = GetClientRect();
        if (bounds.IsEmpty())
            return;
        const wxColour top = preset_dialog_border(dark, true);
        const wxColour bottom = preset_dialog_border(dark, false);
#ifdef __WXMSW__
        // The window and panel clip the two edges of this gradient border.
        dc.GradientFillLinear(bounds, top, bottom, wxSOUTH);
#else
        dc.SetBackground(wxBrush(wxColour(dark ? "#20242A" : "#F4F5F9")));
        dc.Clear();
        if (std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc)); gc) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(gc->CreateLinearGradientBrush(0, 0, 0, bounds.height, top, bottom));
            gc->DrawRoundedRectangle(0, 0, bounds.width, bounds.height, FromDIP(preset_dialog_corner_radius));
        }
#endif
    });
#endif
    m_panel = new ParamsPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
#ifdef __WXMSW__
    // Keep the title and footer surfaces inside the curved one-DIP frame.
    m_panel->Bind(wxEVT_SIZE, [this, previous_size = wxSize{}, previous_radius = 0](wxSizeEvent& event) mutable {
        const wxSize size = m_panel->GetSize();
        const int radius = FromDIP(preset_dialog_corner_radius) - FromDIP(1);
        if ((size != previous_size || radius != previous_radius) &&
            PresetDialogOutline::clip_panel(*m_panel, size, radius)) {
            previous_size = size;
            previous_radius = radius;
        }
        event.Skip();
    });
#endif
    auto* topsizer = new wxBoxSizer(wxVERTICAL);
#ifdef __WXOSX__
    // AppKit supplies the complete rounded frame, title and shadow.
    topsizer->Add(m_panel, 1, wxEXPAND);
#else
    topsizer->Add(m_panel, 1, wxALL | wxEXPAND, FromDIP(1));
#endif
	SetSizer(topsizer);
	Layout();
#ifdef __WXMSW__
    Bind(wxEVT_SHOW, [this, outline = m_outline](wxShowEvent& event) {
        const bool visible = event.IsShown();
        outline->set_visible(visible);
        if (visible && !outline->sync(wxGetApp().dark_mode())) {
            // Native show notifications can arrive before the dialog is visible.
            CallAfter([outline] { outline->sync(wxGetApp().dark_mode()); });
        }
        event.Skip();
    });
#endif
	Bind(wxEVT_CLOSE_WINDOW, [this](auto& event) {
#if 0
		auto tab = dynamic_cast<Tab *>(m_panel->get_current_tab());
        if (event.CanVeto() && tab->m_presets->current_is_dirty()) {
			bool ok = tab->may_discard_current_dirty_preset();
			if (!ok)
				event.Veto();
            else {
                tab->m_presets->discard_current_changes();
                tab->load_current_preset();
                Hide();
            }
        } else {
            Hide();
        }
#else
        m_panel->OnPanelShowExit();

        Hide();
        if (!m_editing_filament_id.empty()) {
            FilamentInfomation *filament_info = new FilamentInfomation();
            filament_info->filament_id        = m_editing_filament_id;
            wxQueueEvent(wxGetApp().plater(), new SimpleEvent(EVT_MODIFY_FILAMENT, filament_info));
            m_editing_filament_id.clear();
        }
#endif
        wxGetApp().sidebar().finish_param_edit();
    });

    Bind(wxEVT_SIZE, [this
#ifdef __WXMSW__
        , outline = m_outline
#endif
    ](wxSizeEvent& event) {
#ifdef __WXMSW__
        if (!outline->sync(wxGetApp().dark_mode())) {
            const wxSize size = GetSize();
            const int diameter = 2 * FromDIP(preset_dialog_corner_radius);
            if ((size != m_rounded_size || diameter != m_rounded_diameter) &&
                set_preset_dialog_region(*this, size, diameter)) {
                m_rounded_size = size;
                m_rounded_diameter = diameter;
            }
        } else {
            m_rounded_size = {};
        }
#endif
        Refresh(false);
        event.Skip();
    });
    apply_params_dialog_size(this);
}

ParamsDialog::~ParamsDialog()
{
#ifdef __WXMSW__
    m_outline->set_visible(false);
#endif
}

#ifdef __WXMSW__
WXLRESULT ParamsDialog::MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam)
{
    if (message == WM_ACTIVATEAPP && wparam && IsShown()) {
        CallAfter([this] {
            const HWND hwnd = GetHandle();
            const HWND owner = ::GetWindow(hwnd, GW_OWNER);
            // If the shell brought back the disabled owner, restore its open
            // editor. Leave a nested modal dialog in control of activation.
            if (!IsShown() || !IsEnabled() || !owner || ::IsIconic(owner) ||
                ::GetForegroundWindow() != owner)
                return;
            if (::IsIconic(hwnd))
                ::ShowWindow(hwnd, SW_RESTORE);
            else if (!::IsWindowVisible(hwnd))
                ::ShowWindow(hwnd, SW_SHOW);
            ::SetActiveWindow(hwnd);
        });
    }
    if (message == WM_NCCALCSIZE || message == WM_NCPAINT)
        return 0;
    if (message == WM_NCACTIVATE && !::IsIconic(GetHandle())) {
        // wxWidgets can call its native frame painter directly when an owned
        // popup takes activation. This dialog paints its frame in the client area.
        return TRUE;
    }
    if (message == WM_NCHITTEST) {
        const wxPoint point = ScreenToClient(wxPoint(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)));
        const wxSize size = GetClientSize();
        const int edge = FromDIP(6);
        const int corner = FromDIP(preset_dialog_corner_radius);
        if (point.x < edge || point.x >= size.x - edge || point.y < edge || point.y >= size.y - edge) {
            // The square at the very tip of each corner is clipped away.
            if (point.x < corner && point.y < corner) return HTTOPLEFT;
            if (point.x >= size.x - corner && point.y < corner) return HTTOPRIGHT;
            if (point.x < corner && point.y >= size.y - corner) return HTBOTTOMLEFT;
            if (point.x >= size.x - corner && point.y >= size.y - corner) return HTBOTTOMRIGHT;
            if (point.x < edge) return HTLEFT;
            if (point.x >= size.x - edge) return HTRIGHT;
            return point.y < edge ? HTTOP : HTBOTTOM;
        }
    }
    return DPIDialog::MSWWindowProc(message, wparam, lparam);
}
#endif

bool ParamsDialog::Popup(const std::function<bool()>& prepare)
{
    if (m_preparing)
        return false;
    m_preparing = true;
    wxON_BLOCK_EXIT_SET(m_preparing, false);
    const wxColour chrome(wxGetApp().dark_mode() ? "#20242A" : "#FAFAFD");
    if (GetBackgroundColour() != chrome) {
        wxGetApp().UpdateDarkUIWin(this);
        SetBackgroundColour(chrome);
        m_panel->refresh_preset_editor_theme();
    }
    if (prepare && !prepare())
        return false;
    if (!IsShown()) {
        Center();
        if (m_dpi_change_pending) {
            apply_pending_dpi_change();
            Center(); // The first position used the previous monitor's size.
        }
        adjust_dialog_in_screen(this);
    }
    if (m_panel && m_panel->get_current_tab()) {
        bool just_edit = false;
        if (!m_editing_filament_id.empty()) just_edit = true;
        Tab* tab = dynamic_cast<Tab *>(m_panel->get_current_tab());
        tab->set_just_edit(just_edit);
        // The printer/nozzle selection may have changed while this reusable
        // dialog was hidden. Refresh process and filament variant tabs before
        // showing it.
        tab->update_process_extruder_switch(false);
        tab->update_filament_nozzle_variant_switch(false);
        if (auto* printer_tab = dynamic_cast<TabPrinter*>(tab))
            printer_tab->refresh_nozzle_variant_ui(true);
    }
    Layout();
    m_panel->Layout();
    Show();
    return true;
}

bool ParamsDialog::Show(bool show)
{
    if (show == IsShown())
        return false;
    if (!show) {
#ifdef __WXMSW__
        m_outline->set_visible(false);
#endif
        return DPIDialog::Show(false);
    }

#ifdef __WXMSW__
    const HWND hwnd = GetHandle();
    bool shown;
    {
        const BOOL cloak = TRUE;
        const bool cloaked = SUCCEEDED(::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)));
        Slic3r::ScopeGuard reveal([hwnd, cloaked] {
            if (cloaked) {
                const BOOL uncloak = FALSE;
                ::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
            }
        });

        m_outline->set_visible(true);
        shown = DPIDialog::Show(true);
        if (IsShown()) {
            ::RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            ::GdiFlush();
        }
    }
    if (IsShown())
        m_outline->reveal_shadow();
    const HWND owner = ::GetWindow(hwnd, GW_OWNER);
    if (IsShown() && IsEnabled() && owner && ::GetForegroundWindow() == owner)
        ::SetActiveWindow(hwnd);
#else
    const bool shown = DPIDialog::Show(true);
#endif
    return shown;
}

void ParamsDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    if (!m_panel || m_dpi_change_pending)
        return;

    // Child HWNDs may still have their old DPI during WM_DPICHANGED. For an
    // open editor wait until the move finishes. Popup can finish this same
    // update sooner, once Center() has returned and before the first paint.
    m_dpi_change_pending = true;
    CallAfter(&ParamsDialog::apply_pending_dpi_change);
}

void ParamsDialog::apply_pending_dpi_change()
{
    if (!m_dpi_change_pending)
        return;
    m_dpi_change_pending = false;

    wxWindowUpdateLocker locker(this);
    GetSizer()->GetItem(m_panel)->SetBorder(FromDIP(1));
    m_panel->msw_rescale();
    m_panel->InvalidateBestSize();
    m_panel->Layout();
    Layout();
    apply_params_dialog_size(this);
    SendSizeEvent();
    m_panel->SendSizeEvent();
    Refresh();
}

PrinterDialog::PrinterDialog(wxWindow* parent)
    : DPIDialog(parent, wxID_ANY, "", wxDefaultPosition,
        wxDefaultSize, wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER)
{
    Layout();
    Center();
    Bind(wxEVT_CLOSE_WINDOW, [this](auto& event) {

        Hide();

        });
}

void PrinterDialog::Popup()
{
    wxGetApp().UpdateDlgDarkUI(this);
#ifdef __WIN32__
    Reparent(wxGetApp().mainframe);
#endif
    Center();

    Show();
}

void PrinterDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    Fit();
    SetSize({ 75 * em_unit(), 60 * em_unit() });
    //m_panel->msw_rescale();
    Refresh();
}

CusTitlePanel::CusTitlePanel(wxWindow* parent, const wxString& title)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL),
    m_title(title),
    m_isCloseButtonHover(false),
    m_dragging(false),
    m_MainSizer(new wxBoxSizer(wxHORIZONTAL))
{
    SetSizer(m_MainSizer);
    m_MainSizer->AddStretchSpacer();
    m_MainSizer->AddStretchSpacer();
    bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
    m_closeBitmap = create_scaled_bitmap(is_dark ? "topbar_close" : "topbar_close_light", nullptr, 18);
    m_closeBitmapHover = create_scaled_bitmap(is_dark ? "topbar_close_light" : "topbar_close", nullptr, 18);

    Bind(wxEVT_PAINT, &CusTitlePanel::OnPaint, this);
    Bind(wxEVT_LEFT_DOWN, &CusTitlePanel::OnMouseLeftDown, this);
    Bind(wxEVT_LEFT_UP, &CusTitlePanel::OnMouseLeftUp, this);
    Bind(wxEVT_MOTION, &CusTitlePanel::OnMouseMove, this);
}

void CusTitlePanel::OnPaint(wxPaintEvent& event) {
    wxBufferedPaintDC dc(this);
    wxSize size = GetClientSize();

    // 绘制背景
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(m_bgColor);
    dc.DrawRectangle(0, 0, size.x, size.y);

    // 绘制标题文本
    wxFont font = wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
    font.SetWeight(wxFONTWEIGHT_BOLD);
    font.MakeLarger();
    dc.SetFont(font);

    // 设置文本颜色
    bool is_dark = Slic3r::GUI::wxGetApp().dark_mode();
    dc.SetTextForeground(is_dark ? *wxWHITE : *wxBLACK);

    wxSize textSize = dc.GetTextExtent(m_title);
    //int x = (size.x - textSize.x) / 2; // 水平居中
    int x = FromDIP(10); // 水平居中
    int y = (size.y - textSize.y) / 2; // 垂直居中

    dc.DrawText(m_title, x, y);

    // 绘制关闭按钮
    int closeButtonSize = 18;
    int closeButtonX = size.x - closeButtonSize - FromDIP(13);
    int closeButtonY = (size.y - closeButtonSize) / 2;

    dc.DrawBitmap(m_isCloseButtonHover ? m_closeBitmapHover : m_closeBitmap, closeButtonX, closeButtonY, true);

    event.Skip();
}

void CusTitlePanel::OnMouseLeftDown(wxMouseEvent& event) {
    m_dragging = true;
    m_dragStartPos = event.GetPosition();
    CaptureMouse();

    // 检查是否点击了关闭按钮
    wxSize size = GetClientSize();
    int closeButtonSize = 18;
    int closeButtonX = size.x - closeButtonSize - FromDIP(13);
    int closeButtonY = (size.y - closeButtonSize) / 2;

    wxRect closeButtonRect(closeButtonX, closeButtonY, closeButtonSize, closeButtonSize);
    if (closeButtonRect.Contains(event.GetPosition())) {
        wxWindow* parent = GetParent();
        while (parent && !dynamic_cast<CusDialog*>(parent)) {
            parent = parent->GetParent();
        }
        if (parent) {
            static_cast<CusDialog*>(parent)->Hide();
        }
        m_dragging = false; // 关闭按钮点击后取消拖动
    }

    event.Skip();
}

void CusTitlePanel::OnMouseLeftUp(wxMouseEvent& event) {
    if (m_dragging) {
        ReleaseMouse();
        m_dragging = false;
    }
    event.Skip();
}

void CusTitlePanel::OnMouseMove(wxMouseEvent& event) {
    if (m_dragging) {
        wxPoint delta = event.GetPosition() - m_dragStartPos;
        wxWindow* parent = GetParent();
        while (parent && !dynamic_cast<CusDialog*>(parent)) {
            parent = parent->GetParent();
        }
        if (parent) {
            parent->Move(parent->GetPosition() + delta);
        }
    }
    else {
        wxSize size = GetClientSize();
        int closeButtonSize = 18;
        int closeButtonX = size.x - closeButtonSize - FromDIP(13);
        int closeButtonY = (size.y - closeButtonSize) / 2;

        wxRect closeButtonRect(closeButtonX, closeButtonY, closeButtonSize, closeButtonSize);
        if (closeButtonRect.Contains(event.GetPosition())) {
            if (!m_isCloseButtonHover) {
                m_isCloseButtonHover = true;
                Refresh();
            }
        }
        else {
            if (m_isCloseButtonHover) {
                m_isCloseButtonHover = false;
                Refresh();
            }
        }
    }

    event.Skip();
}

void CusTitlePanel::setBgColor(const wxColor& color)
{
    if (m_bgColor == color)
        return;

    m_bgColor = color;
    Refresh();
}

void CusTitlePanel::setTitle(const wxString& title)
{
    if (m_title == title)
        return;
    m_title = title;
    Refresh();
}

CusDialog::CusDialog(wxWindow* parent, wxWindowID id,
    const wxString& title,
    const wxPoint& pos,
    const wxSize& size,
    long style,
    const wxString& name)
    :DPIDialog(parent, wxID_ANY, "", wxDefaultPosition,
        wxDefaultSize, wxDEFAULT_DIALOG_STYLE & ~(wxRESIZE_BORDER | wxSYSTEM_MENU | wxCAPTION | wxMINIMIZE_BOX | wxMAXIMIZE_BOX | wxCLOSE_BOX))
{
    m_TitleHeight = FromDIP(50);
    auto* topsizer = new wxBoxSizer(wxVERTICAL);

    m_ContentPanel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    m_ContentPanel->SetBackgroundColour(wxColor("#4b4b4d"));
    m_TitlePanel = new CusTitlePanel(this,"");
    m_TitlePanel->SetMinSize(wxSize(-1, m_TitleHeight));
    m_TitlePanel->setBgColor(wxColor("#4B4B4D"));

    wxPanel* line = new wxPanel(this);
    line->SetSize(-1, 1);
    line->SetBackgroundColour("#616165");
    line->Show(false);
    topsizer->Add(m_TitlePanel, 0, wxALL | wxEXPAND, 0);
    topsizer->Add(line, 0, wxALL | wxEXPAND, 0);
    topsizer->Add(m_ContentPanel, 1, wxALL | wxEXPAND, 0, NULL);

    int un = em_unit();
    SetSizerAndFit(topsizer);
    SetSize({ 110 * em_unit(), 72 * em_unit() });

    Layout();
    Center();
    Bind(wxEVT_CLOSE_WINDOW, [this](auto& event) {
        Hide();
        });
}

void CusDialog::Popup()
{
    wxGetApp().UpdateDlgDarkUI(this);
#ifdef __WIN32__
    Reparent(wxGetApp().mainframe);
#endif
    Center();
    Show();
}

void CusDialog::setTitleHeight(int height)
{
    m_TitleHeight = height;
}

wxPanel* CusDialog::titlePanel()
{
    return m_TitlePanel;
}

void CusDialog::addToolButton(wxPanel* btn)
{
    btn->Reparent(m_TitlePanel);
    wxSizer* sizer = m_TitlePanel->GetSizer();
    if (!sizer)
    {
        wxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
        m_TitlePanel->SetSizer(sizer);
        sizer->AddStretchSpacer();
        sizer->AddStretchSpacer();
    }
    //sizer->Add(btn, 0, wxBOTTOM, 0);
    sizer = m_TitlePanel->GetSizer();
    sizer->Insert(1, btn, 0, wxALIGN_BOTTOM, 13);
}

void CusDialog::OnPaint(wxPaintEvent& event) {
    wxBufferedPaintDC dc(this);
    wxSize size = GetClientSize();

    dc.SetPen(*wxBLACK_PEN);
    dc.DrawRectangle(0, 0, size.x, size.y);

    int resizeAreaSize = 10;
    dc.SetBrush(*wxBLACK_BRUSH);
    dc.DrawRectangle(size.x - resizeAreaSize, size.y - resizeAreaSize, resizeAreaSize, resizeAreaSize);

    event.Skip();
}

void CusDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    Fit();
    SetSize({ 75 * em_unit(), 60 * em_unit() });
    //m_panel->msw_rescale();
    Refresh();
}

void CusDialog::eventFilter()
{

}

} // namespace GUI
} // namespace Slic3r
