#include "StyledDialog.hpp"
#include "DialogScroll.hpp"
#include "DialogList.hpp"
#include "../ExtraRenderers.hpp"
#include "ControlAppearance.hpp"

#include "Button.hpp"
#include "ButtonPaint.hpp"
#include <wx/renderer.h>
#include "ProgressBar.hpp"
#include <wx/evtloop.h>
#include <wx/stattext.h>
#include "CheckBox.hpp"
#include "Label.hpp"
#include "TextInput.hpp"
#include "PopupListStyle.hpp"
#include "../GUI.hpp"
#include "../GUI_App.hpp"
#include "../I18N.hpp"
#include "libslic3r/Utils.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/control.h>
#include <wx/display.h>
#include <wx/spinctrl.h>
#include <wx/listbox.h>
#include <wx/listctrl.h>
#include <wx/treectrl.h>
#include <wx/statbmp.h>
#include <wx/statline.h>
#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/graphics.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/utils.h>
#include <algorithm>
#include <memory>
#include <vector>

#include "DialogOutline.hpp"
#include "DialogOwner.hpp"
#include "DialogRaster.hpp"
#include "ModelessDialogs.hpp"
#ifdef __WXMSW__
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#elif defined(__WXOSX__)
#include "../../Utils/MacDarkMode.hpp"
#endif

namespace Slic3r::GUI {
namespace DialogStyle {

wxColour Surface()     { return wxColour(wxGetApp().dark_mode() ? "#252A31" : "#FFFFFF"); }
wxColour Sidebar()     { return wxColour(wxGetApp().dark_mode() ? "#20242A" : "#F0F1F6"); }
wxColour Chrome()      { return wxColour(wxGetApp().dark_mode() ? "#20242A" : "#FAFAFD"); }
wxColour Divider()     { return wxColour(wxGetApp().dark_mode() ? "#434D59" : "#D6E0E9"); }
wxColour Text()        { return PopupListStyle::TextColour(); }
wxColour SelectedRow() { return wxColour(wxGetApp().dark_mode() ? "#203C32" : "#D3F1E1"); }

bool IsStyled(const wxWindow* window)
{
    while (window && !window->IsTopLevel())
        window = window->GetParent();
    return dynamic_cast<const DialogWindow*>(window) != nullptr;
}

void PaintChrome(wxDC& dc, const wxRect& rect)
{
    dc.GradientFillLinear(rect, Chrome(), Sidebar(), wxSOUTH);
}

void PaintControlBackground(wxDC& dc, wxWindow& control)
{
    // A child must sample the same portion of the footer gradient as its
    // neighbours. Filling its client area with Chrome() leaves a visible tile.
    wxWindow* parent = control.GetParent();
    if (parent->GetName() == "styled_dialog_footer") {
        wxRect chrome = parent->GetClientRect();
        chrome.Offset(-control.GetPosition());
        PaintChrome(dc, chrome);
    } else if (!paint_settings_panel_background(dc, control)) {
        dc.SetBackground(wxBrush(parent->GetBackgroundColour()));
        dc.Clear();
    }
}

static void paint_footer(wxDC& dc, const wxRect& bounds, int line)
{
    PaintChrome(dc, bounds);
    dc.SetPen(wxPen(Divider(), line));
    dc.DrawLine(bounds.x, bounds.y, bounds.x + bounds.width, bounds.y);
}

void StyleFooter(wxPanel& panel)
{
    panel.SetName("styled_dialog_footer");
    panel.SetBackgroundStyle(wxBG_STYLE_PAINT);
    panel.SetBackgroundColour(Chrome());
    panel.Bind(wxEVT_PAINT, [&panel](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(&panel);
        paint_footer(dc, panel.GetClientRect(), panel.FromDIP(1));
    });
}

static void size_action(wxWindow& window)
{
    if (auto* button = dynamic_cast<Button*>(&window)) {
        button->SetPaddingSize(window.FromDIP(wxSize(10, 0)));
        button->SetMinSize(window.FromDIP(action_size_dip()));
    } else {
        const int width = window.GetTextExtent(wxControl::GetLabelText(window.GetLabel())).x + window.FromDIP(20);
        const wxSize size = window.FromDIP(action_size_dip());
        window.SetMinSize(wxSize(std::max(width, size.x), size.y));
    }
}

void SetFooterActions(wxPanel& panel, wxBoxSizer* actions, int inset_dip)
{
    // Scale the full row once so odd pixel heights stay centred at fractional DPI.
    actions->SetMinSize(0, panel.FromDIP(footer_height_dip));
    if (inset_dip > 0) {
        actions->PrependSpacer(panel.FromDIP(inset_dip));
        actions->AddSpacer(panel.FromDIP(inset_dip));
    }
    for (auto* child : panel.GetChildren()) {
        if (auto* button = dynamic_cast<Button*>(child); button && !button->HasCustomContent() && !button->GetLabel().empty()) {
            size_action(*button);
        }
    }
    panel.SetSizer(actions);
}

static void style_action(wxWindow& control, bool primary, bool in_footer = false, const Button* toggle = nullptr)
{
    auto* button = &control;
    button->SetFont(Label::Body_14);
    if (in_footer)
        size_action(*button);
    button->SetBackgroundStyle(wxBG_STYLE_PAINT);
    BindParameterControlFeedback(*button);
    // Default actions receive focus when a dialog opens. Only show a cue
    // when the user navigates to an action with the keyboard.
    const auto keyboard_focus = std::make_shared<bool>(false);
    button->Bind(wxEVT_LEFT_DOWN, [keyboard_focus](wxMouseEvent& event) {
        *keyboard_focus = false;
        event.Skip();
    });
    const auto refresh_focus = [button, keyboard_focus](wxFocusEvent& event) {
        *keyboard_focus = event.GetEventType() == wxEVT_SET_FOCUS &&
            (wxGetKeyState(WXK_TAB) || wxGetKeyState(WXK_LEFT) || wxGetKeyState(WXK_RIGHT) ||
             wxGetKeyState(WXK_UP) || wxGetKeyState(WXK_DOWN));
        button->Refresh(false);
        event.Skip();
    };
    button->Bind(wxEVT_SET_FOCUS, refresh_focus);
    button->Bind(wxEVT_KILL_FOCUS, refresh_focus);
    button->Bind(wxEVT_PAINT, [button, default_primary = primary, toggle, in_footer, keyboard_focus, face = ActionFace()](wxPaintEvent&) mutable {
        wxAutoBufferedPaintDC dc(button);
        if (in_footer && button->GetContainingSizer()) {
            auto* row = button->GetContainingSizer();
            wxRect chrome(row->GetPosition(), row->GetSize());
            chrome.Offset(-button->GetPosition());
            PaintChrome(dc, chrome);
        } else {
            PaintControlBackground(dc, *button);
        }
        const auto size = button->GetClientSize();
        const double unit = button->FromDIP(100) / 100.0;
        const bool dark = wxGetApp().dark_mode();
        const bool enabled = enabled_for_paint(*button);
        const wxMouseState mouse = wxGetMouseState();
        const bool hovered = button->IsEnabled() && button->GetScreenRect().Contains(mouse.GetPosition());
        const bool pressed = hovered && button->HasCapture() && mouse.LeftIsDown();
        const double width = size.x, height = size.y;
        if (width <= 2 * unit || height <= 2 * unit)
            return;

        const bool primary = toggle ? toggle->GetValue() : default_primary;
        const bool destructive = button->GetId() == wxID_DELETE;
        const wxColour accent("#1FCA63");
        const wxColour base = !enabled ? wxColour(dark ? "#373D45" : "#E4E7EC") :
                              destructive ? wxColour("#D63D44") : primary ? accent : DialogStyle::Chrome();
        const auto feedback = pressed ? ActionFeedback::Pressed : hovered ? ActionFeedback::Hovered : ActionFeedback::Normal;
        const auto tone = primary || destructive ? ActionTone::Accent : ActionTone::Neutral;
        const wxColour fill = action_fill(base, feedback, dark, tone);
        const bool focus = enabled && !hovered && *keyboard_focus && button->HasFocus();
        const wxColour border = primary && !destructive ? fill :
                                focus ? wxColour(destructive ? "#A42833" : dark ? "#B2BAC6" : "#687386") :
                                (destructive || !enabled) ? base : wxColour(dark ? "#4F5966" : "#C5D1DC");
        const int stroke = std::max(1, button->FromDIP(1));
        const auto rim = enabled && primary && !destructive ? ActionRim::Primary : ActionRim::Solid;
        dc.DrawBitmap(face.bitmap(size, dc.GetContentScaleFactor(), action_radius_dip * unit, stroke, fill, border, rim), 0, 0, true);
        const wxColour ink(!enabled ? (dark ? "#7C8794" : "#9199A6") :
            (destructive || primary) ? "#FFFFFF" : (dark ? "#DBDBDB" : "#20232D"));
        dc.SetFont(PopupListStyle::ListFont(*button, button->GetFont()));
        dc.SetTextForeground(ink);
        dc.SetBackgroundMode(wxTRANSPARENT);
        if (const auto* custom = dynamic_cast<Button*>(button))
            dc.DrawLabel(custom->GetLabel(), custom->GetIconBitmap(), button->GetClientRect(), wxALIGN_CENTER);
        else
            dc.DrawLabel(wxControl::GetLabelText(button->GetLabel()), button->GetClientRect(), wxALIGN_CENTER);
    });
}

// Keep the list's native border fixed before hiding its scrollbars. A later
// change of window style by UpdateDVCDarkUI would restore the system tracks.
class ReportList final : public wxDataViewListCtrl
{
public:
    ReportList(wxWindow* parent, const wxSize& size, long flags)
        : wxDataViewListCtrl(parent, wxID_ANY, wxDefaultPosition, size, flags | wxBORDER_SIMPLE)
    {
        SetFont(::Label::Body_14);
        SetRowHeight(ListRowHeight(*this));
        SetBackgroundColour(Sidebar());
        SetForegroundColour(Text());
    }

#ifdef __WXMSW__
    void ApplyTheme()
    {
        wxGetApp().UpdateDVCDarkUI(this);
        SetBackgroundColour(Sidebar());
        SetForegroundColour(Text());
        GetTargetWindow()->SetForegroundColour(Text());
        if (!HasFlag(wxDV_NO_HEADER))
            SetHeaderAttr(wxItemAttr(Text(), Chrome(), ::Label::Body_14));
        if (HasFlag(wxDV_ROW_LINES))
            SetAlternateRowColour(Surface());
    }
#endif
};

wxDataViewListCtrl* CreateList(wxWindow* parent, const wxSize& size, long flags)
{
    return new ReportList(parent, size, flags);
}

int ListRowHeight(const wxDataViewListCtrl& list)
{
    return std::max(list.FromDIP(24), list.GetCharHeight() + list.FromDIP(4));
}

void AppendTextColumn(wxDataViewListCtrl& list, const wxString& label, int width, int flags)
{
#ifdef __WXMSW__
    // Preserve the themed foreground when the row is selected.
    list.AppendColumn(new wxDataViewColumn(label, new TextRenderer(), list.GetColumnCount(), width, wxALIGN_LEFT, flags));
#else
    list.AppendTextColumn(label, wxDATAVIEW_CELL_INERT, width, wxALIGN_LEFT, flags);
#endif
}

void StyleAction(Button& control, bool primary)
{
    style_action(control, primary);
}

void StyleToggleAction(Button& control)
{
    style_action(control, false, false, &control);
}

static bool is_primary(wxWindow& button)
{
    const auto id = button.GetId();
    if (id == wxID_OK || id == wxID_YES || id == wxID_APPLY || id == wxID_SAVE)
        return true;
    if (id == wxID_CANCEL || id == wxID_NO || id == wxID_CLOSE)
        return false;
    // Some older forms use wxID_ANY and express the action via its fill.
    if (auto* custom = dynamic_cast<Button*>(&button))
        return custom->HasAccentFill();
    auto* dialog = dynamic_cast<wxDialog*>(wxGetTopLevelParent(&button));
    return dialog && dialog->GetDefaultItem() == &button;
}

static bool is_surface(const wxColour& colour)
{
    return colour == *wxWHITE || colour == StateColor::darkModeColorFor(*wxWHITE) ||
           colour == wxSystemSettings::GetColour(wxSYS_COLOUR_BTNFACE) ||
           colour == wxColour("#4B4B4D") || colour == wxColour("#4A4A4D") ||
           colour == wxColour("#252A31");
}

static bool is_default_ink(const wxColour& colour)
{
    return colour == *wxBLACK || colour == *wxWHITE ||
           colour == wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOWTEXT) ||
           colour == StateColor::darkModeColorFor(*wxBLACK);
}

#ifdef __WXMSW__
static bool uses_system_font(const wxWindow& control)
{
    const wxFont font = control.GetFont();
    const wxFont system = wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
    return font.IsOk() && font.GetFaceName() == system.GetFaceName() &&
           font.GetPointSize() == system.GetPointSize() && font.GetWeight() == wxFONTWEIGHT_NORMAL &&
           font.GetStyle() == wxFONTSTYLE_NORMAL && !font.GetUnderlined();
}

// Keep the native Windows up/down control for keyboard input, held
// clicks and accessibility. Its themed arrows ignore the editor colours.
static void style_spin_buttons(wxSpinButton& spin)
{
    const HWND hwnd = spin.GetHandle();
    if ((::GetWindowLongPtr(hwnd, GWL_STYLE) & UDS_HORZ) || spin.GetBackgroundStyle() == wxBG_STYLE_PAINT)
        return;

    if (is_surface(spin.GetBackgroundColour())) {
        spin.SetBackgroundColour(Chrome());
        if (is_default_ink(spin.GetForegroundColour()))
            spin.SetForegroundColour(Text());
    }
    if (uses_system_font(spin))
        spin.SetFont(::Label::Body_14);

    spin.SetBackgroundStyle(wxBG_STYLE_PAINT);
    BindParameterControlFeedback(spin);
    spin.Bind(wxEVT_PAINT, [&spin](wxPaintEvent&) {
        // wxSpinCtrl reports the combined size including its buddy editor.
        // The native up/down window only occupies the arrow strip.
        const HWND hwnd = spin.GetHandle();
        RECT bounds{};
        ::GetClientRect(hwnd, &bounds);
        wxPaintDC dc(&spin);
        const wxSize size(bounds.right, bounds.bottom);
        if (size.x < 2 || size.y < 2)
            return;
        wxBufferedDC buffer(&dc, size);
        buffer.SetBackground(wxBrush(spin.GetBackgroundColour()));
        buffer.Clear();
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(buffer));
        if (!gc)
            return;

        POINT mouse{};
        ::GetCursorPos(&mouse);
        ::ScreenToClient(hwnd, &mouse);
        const bool hot = spin.IsEnabled() && ::PtInRect(&bounds, mouse);
        const bool pressed = hot && ::GetCapture() == hwnd;
        const double u = spin.FromDIP(100) / 100.0;
        const double half = size.y / 2.0;
        const double x = size.x / 2.0;
        if (hot) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(PopupListStyle::HoverColour(pressed)));
            gc->DrawRoundedRectangle(0, mouse.y < half ? 0 : half, size.x, half, 2 * u);
        }
        const bool dark = wxGetApp().dark_mode();
        const wxColour ink(enabled_for_paint(spin) ? (dark ? "#B8C1CD" : "#526173") : (dark ? "#7C8794" : "#9199A6"));
        wxGraphicsPenInfo pen(ink, 1.25 * u);
        pen.Cap(wxCAP_ROUND).Join(wxJOIN_ROUND);
        gc->SetPen(gc->CreatePen(pen));
        for (int i : {0, 1}) {
            const double y = half * (i + 0.5);
            const double dy = (i ? -1.5 : 1.5) * u;
            const wxPoint2DDouble points[]{{x - 3.5 * u, y + dy}, {x, y - dy}, {x + 3.5 * u, y + dy}};
            gc->StrokeLines(3, points);
        }
    });
}

// Retain the native toggle, mnemonic and event routing for legacy forms.
static void style_checkbox(wxCheckBox& box)
{
    if (box.GetBackgroundStyle() == wxBG_STYLE_PAINT || box.HasFlag(wxALIGN_RIGHT) ||
        box.GetLabelText().Contains("\n"))
        return;
    if (uses_system_font(box))
        box.SetFont(::Label::Body_14);
    const wxSize text = box.GetTextExtent(box.GetLabelText());
    wxSize minimum = box.GetMinSize();
    minimum.IncTo(wxSize(box.FromDIP(text.x ? 20 : 16) + text.x, std::max(text.y, box.FromDIP(16))));
    box.SetMinSize(minimum);
    BindParameterControlFeedback(box);
    bind_button_paint(box, [&box](wxDC& dc) {
        PaintControlBackground(dc, box);
        const bool hovered = box.IsEnabled() && box.GetScreenRect().Contains(wxGetMousePosition());
        const bool mixed = box.Is3State() && box.Get3StateValue() == wxCHK_UNDETERMINED;
        const int state = (mixed ? wxCONTROL_UNDETERMINED : box.GetValue() ? wxCONTROL_CHECKED : 0) |
                          (enabled_for_paint(box) ? 0 : wxCONTROL_DISABLED) | (hovered ? wxCONTROL_CURRENT : 0) |
                          (hovered && wxGetMouseState().LeftIsDown() ? wxCONTROL_PRESSED : 0) |
                          (box.HasFocus() ? wxCONTROL_FOCUSED : 0);
        const wxSize size = box.GetClientSize();
        paint_dialog_checkbox(dc, box, wxRect(0, 0, box.FromDIP(16), size.y), state);
        const int left = box.FromDIP(20);
        if (size.x > left) {
            dc.SetFont(box.GetFont());
            dc.SetTextForeground(enabled_for_paint(box) ? box.GetForegroundColour() : StaticBox::disabledInputTextColour());
            dc.DrawLabel(box.GetLabelText(), wxRect(left, 0, size.x - left, size.y), wxALIGN_CENTER_VERTICAL);
        }
    });
}

// Explicitly laid out dialogs skip style_children(). Apply the palette after
// legacy theme updates, without rebinding paint handlers on every reopen.
static void style_native_fields(wxWindow& parent)
{
    for (auto* child : parent.GetChildren()) {
        if (child->IsTopLevel())
            continue;
        if (dynamic_cast<StaticBox*>(child)) {
            // Custom inputs paint their own text editors. A native arrow
            // strip inside a numeric input still needs the dialog colours.
            for (auto* part : child->GetChildren())
                if (auto* spin = dynamic_cast<wxSpinButton*>(part))
                    style_spin_buttons(*spin);
            continue;
        }
        if (auto* box = dynamic_cast<wxCheckBox*>(child)) {
            style_checkbox(*box);
            continue;
        }
        if (auto* icon = dynamic_cast<ScalableButton*>(child)) {
            if (icon->GetLabel().empty() && is_surface(icon->GetBackgroundColour()))
                icon->SetBackgroundColour(parent.GetBackgroundColour());
            continue;
        }
        if (auto* spin = dynamic_cast<wxSpinButton*>(child)) {
            style_spin_buttons(*spin);
            continue;
        }
        if (auto* list = dynamic_cast<ReportList*>(child)) {
            list->ApplyTheme();
            continue;
        }
        auto* view = dynamic_cast<wxDataViewCtrl*>(child);
        if (view || dynamic_cast<wxTreeCtrl*>(child) || dynamic_cast<wxListCtrl*>(child) ||
            dynamic_cast<wxListBox*>(child) || dynamic_cast<wxTextCtrl*>(child)) {
            if (is_surface(child->GetBackgroundColour())) {
                child->SetBackgroundColour(Chrome());
                if (is_default_ink(child->GetForegroundColour()))
                    child->SetForegroundColour(Text());
                if (view) {
                    if (uses_system_font(*view)) {
                        view->SetFont(::Label::Body_14);
                        view->SetRowHeight(view->FromDIP(26));
                    }
                    if (!view->HasFlag(wxDV_NO_HEADER))
                        view->SetHeaderAttr(wxItemAttr(Text(), Chrome(), ::Label::Body_14));
                    if (view->HasFlag(wxDV_ROW_LINES))
                        view->SetAlternateRowColour(Surface());
                }
            }
            continue;
        }
        if (!child->GetChildren().empty())
            style_native_fields(*child);
    }
}
#endif

struct ActionRow
{
    wxBoxSizer* row = nullptr;
    wxWindow* primary = nullptr;
};

#ifdef __WXMSW__
// Adapt only the final, button-only row of a legacy form. Keep its original
// sizer, controls, parents and command handlers. Toolbars and mixed rows
// (status, custom drawings, checkboxes, etc.) retain their own layout.
static ActionRow prepare_action_row(wxDialog& dialog)
{
    auto* layout = dynamic_cast<wxBoxSizer*>(dialog.GetSizer());
    if (!layout || layout->GetOrientation() != wxVERTICAL || layout->GetItemCount() < 2)
        return {};

    size_t end = layout->GetItemCount();
    while (end && layout->GetItem(end - 1)->IsSpacer())
        --end;
    if (end < 2)
        return {};
    auto* item = layout->GetItem(end - 1);
    auto* row = dynamic_cast<wxBoxSizer*>(item->GetSizer());
    if (!row || row->GetOrientation() != wxHORIZONTAL)
        return {};

    std::vector<wxWindow*> buttons;
    wxWindow* primary = nullptr;
    bool recognized = false;
    for (auto* action : row->GetChildren()) {
        if (action->IsSpacer())
            continue;
        auto* button = action->GetWindow();
        if (!button || button->GetParent() != &dialog || !button->IsShown() || button->GetLabel().empty())
            return {};
        if (auto* custom = dynamic_cast<Button*>(button)) {
            if (custom->HasCustomContent() || custom->GetIconBitmap().IsOk())
                return {};
        } else if (auto* native = dynamic_cast<wxButton*>(button); !native || native->GetBitmap().IsOk()) {
            return {};
        }
        const auto id = button->GetId();
        const wxString label = wxControl::GetLabelText(button->GetLabel());
        const bool secondary = id == wxID_CANCEL || id == wxID_CLOSE || id == wxID_NO ||
                               label == _L("Cancel") || label == _L("Close") || label == _L("No");
        const bool positive = id == wxID_OK || id == wxID_YES || id == wxID_APPLY || id == wxID_SAVE ||
                              label == _L("OK") || label == _L("Ok") || label == _L("Confirm") ||
                              label == _L("Save") || label == _L("Apply") || label == _L("Yes");
        recognized |= secondary || positive;
        if (!primary && !secondary && (positive || is_primary(*button)))
            primary = button;
        buttons.push_back(button);
    }
    if (!recognized || buttons.empty() || buttons.size() > 4)
        return {};

    while (layout->GetItemCount() > end)
        layout->Remove(layout->GetItemCount() - 1);
    item->SetProportion(0);
    item->SetFlag(wxEXPAND);
    item->SetBorder(0);
    bool stretches = false;
    for (auto* part : layout->GetChildren())
        stretches |= part->GetProportion() > 0;
    if (!stretches)
        layout->InsertStretchSpacer(end - 1);

    row->Clear(false);
    row->SetMinSize(0, dialog.FromDIP(footer_height_dip));
    row->AddStretchSpacer();
    for (auto* button : buttons)
        if (button != primary)
            row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dialog.FromDIP(8));
    if (primary)
        row->Add(primary, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dialog.FromDIP(8));
    row->AddSpacer(dialog.FromDIP(12));
    return {row, primary};
}
#endif

static void style_children(wxWindow& parent, const ActionRow& actions)
{
    for (auto* child : parent.GetChildren()) {
        if (child->IsTopLevel() || child->GetName() == "styled_dialog_footer")
            continue;
        if (actions.row && child->GetContainingSizer() == actions.row) {
            style_action(*child, actions.primary == child, true);
            continue;
        }
        if (auto* action = dynamic_cast<Button*>(child)) {
            // Borderless controls such as underlined tabs provide their own feedback.
            if (!action->HasFlag(wxBORDER_NONE) && !action->GetLabel().empty() && !action->HasCustomContent())
                StyleAction(*action, is_primary(*action));
            continue;
        }
        if (auto* action = dynamic_cast<wxButton*>(child)) {
            if (!action->GetLabel().empty() && !action->GetBitmap().IsOk())
                style_action(*action, is_primary(*action));
            continue;
        }
        if (dynamic_cast<wxStaticLine*>(child)) {
            child->SetBackgroundColour(Divider());
            continue;
        }
        // Only replace the old neutral backgrounds. Colour swatches, preview
        // canvases, warnings and intentionally accented labels keep their ink.
        if (dynamic_cast<wxPanel*>(child) || dynamic_cast<wxStaticText*>(child) ||
            dynamic_cast<wxStaticBitmap*>(child) || dynamic_cast<wxCheckBox*>(child)) {
            if (is_surface(child->GetBackgroundColour()))
                child->SetBackgroundColour(parent.GetBackgroundColour());
            if (is_default_ink(child->GetForegroundColour()))
                child->SetForegroundColour(Text());
#ifdef __WXMSW__
            if (dynamic_cast<wxStaticText*>(child) && uses_system_font(*child))
                child->SetFont(::Label::Body_14);
#endif
        }
        style_children(*child, actions);
    }
}

void StyleContent(wxWindow& root)
{
    if (is_surface(root.GetBackgroundColour()))
        root.SetBackgroundColour(Surface());
    style_children(root, {});
}

} // namespace DialogStyle

namespace {
thread_local ModelessDialogs modeless_dialogs;
} // namespace

StyledDialog::StyledDialog(wxWindow* parent, wxWindowID id, const wxString& title,
                           const wxPoint& pos, const wxSize& size, long style)
    : DPIDialog(parent, id, title, pos, size,
#ifdef __WXMSW__
          // wxMSW also adds a native caption when a window button is requested.
          (style & ~(wxBORDER_MASK | wxCAPTION | wxCLOSE_BOX | wxMINIMIZE_BOX | wxMAXIMIZE_BOX)) |
              wxBORDER_NONE | wxCLIP_CHILDREN
#else
          style
#endif
      )
{
    InitDialogFrame(style);
}

void DialogWindow::InitPopupFrame()
{
    // The popup styles its own actions, including buttons with non-standard
    // labels. The generic content pass must not bind a second paint handler.
    m_dialog_prepared = true;
    InitDialogFrame(wxBORDER_NONE);
#ifdef __WXMSW__
    m_dialog_outline->set_popup_style();
    m_dialog_outline->set_footer_chrome(false);
#endif
}

void DialogWindow::InitDialogFrame(long style)
{
    SetBackgroundColour(DialogStyle::Surface());
#ifdef __WXMSW__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_caption_buttons = style & (wxCLOSE_BOX | wxMINIMIZE_BOX | wxMAXIMIZE_BOX);
    m_dialog_outline = std::make_shared<PresetDialogOutline>(*this);
    const HWND hwnd = GetHandle();
    const LONG_PTR extended_style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, extended_style & ~(WS_EX_APPWINDOW | WS_EX_TOOLWINDOW));
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
    ::DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    const COLORREF no_border = 0xfffffffe; // DWMWA_COLOR_NONE
    ::DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    if (style & wxRESIZE_BORDER)
        hide_dialog_size_grip(hwnd);
    const BOOL disable_transitions = TRUE;
    ::DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable_transitions, sizeof(disable_transitions));
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_FRAMECHANGED | SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxPaintDC dc(this);
        const wxRect bounds = GetClientRect();
        const bool dark = wxGetApp().dark_mode();
        dc.GradientFillLinear(bounds, preset_dialog_border(dark, true),
                              preset_dialog_border(dark, false), wxSOUTH);
        wxRect surface = bounds;
        surface.Deflate(FromDIP(1));
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(GetBackgroundColour()));
        dc.DrawRectangle(surface);
        if (m_dialog_outline && m_dialog_outline->has_footer_chrome()) {
            const int height = FromDIP(DialogStyle::footer_height_dip);
            DialogStyle::paint_footer(dc, wxRect(surface.x, surface.y + surface.height - height,
                                                surface.width, height), FromDIP(1));
        }
    });
    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        event.Skip();
        if (m_dialog_header && m_dialog_close)
            UpdateHeaderSize();
        if (!IsShown())
            return;
        SyncOutline();
        Refresh(false);
    });
    Bind(wxEVT_MOVE, [this](wxMoveEvent& event) {
        if (IsShown())
            SyncOutline();
        event.Skip();
    });
#endif
}

DialogWindow::~DialogWindow()
{
    modeless_dialogs.hidden(*this);
#ifdef __WXMSW__
    if (m_dialog_outline)
        m_dialog_outline->set_visible(false);
#endif
}

void DialogWindow::SetTitle(const wxString& title)
{
    wxDialog::SetTitle(title);
#ifdef __WXMSW__
    if (m_dialog_header)
        m_dialog_header->Refresh(false);
#endif
}

void DialogWindow::PrepareDialog()
{
    m_dialog_prepared = true;
#ifdef __WXMSW__
    // The preset editor owns its frame and all of its parameter controls.
    // Rebinding their paint handlers would also override its primary action.
    if (PresetDialogOutline::attached(*this))
        return;
    const long style = GetWindowStyleFlag();
    if (!(style & wxCAPTION)) {
        DialogStyle::StyleContent(*this);
        return;
    }
    const auto actions = DialogStyle::prepare_action_row(*this);
    SetBackgroundColour(DialogStyle::Surface());
    DialogStyle::style_children(*this, actions);

    // All children, bindings and tab order stay in place. Insert the frame
    // once, after the derived form has fitted its content and before it paints.
    const wxSize previous = GetSize();
    const wxSize client = GetClientSize();
    const wxSize minimum = GetMinSize();
    const wxSize maximum = GetMaxSize();
    auto* content = GetSizer();
    if (content)
        SetSizer(nullptr, false);
    else
        content = new wxBoxSizer(wxVERTICAL);

    SetSizeHints(wxDefaultSize, wxDefaultSize);
    const bool has_footer = actions.row || std::any_of(GetChildren().begin(), GetChildren().end(), [](wxWindow* child) {
        return child->GetName() == "styled_dialog_footer";
    });
    SetDialogContentSizer(content, has_footer, HeaderSize::Compact);
    const int border = 2 * FromDIP(1);
    const wxSize frame(border, border + FromDIP(DialogStyle::header_height_dip));
    const wxSize delta = client + frame - previous;
    const auto adjust = [delta](wxSize limit) {
        if (limit.x != wxDefaultCoord) limit.x += delta.x;
        if (limit.y != wxDefaultCoord) limit.y += delta.y;
        return limit;
    };
    wxSize size = client + frame;
    size.IncTo(GetSizer()->GetMinSize());
    const wxDisplay display(this);
    if (display.IsOk())
        size.DecTo(display.GetClientArea().GetSize());
    SetSizeHints(adjust(minimum), adjust(maximum));
    SetSize(size);
    Layout();
#else
    DialogStyle::StyleContent(*this);
#endif
}

bool DialogWindow::Show(bool show)
{
    if (show && !m_dialog_prepared)
        PrepareDialog();
#ifdef __WXMSW__
    if (show && !IsShown()) {
        ensure_dialog_owner(*this);
        if (m_dialog_header)
            DialogStyle::style_native_fields(*this);
    }
#endif
    if (!show)
        modeless_dialogs.hidden(*this);

    const auto change_visibility = [this, show] {
        const bool changed = wxDialog::Show(show);
        if (show && changed && IsShown())
            modeless_dialogs.shown(*this);
#ifdef __WXMSW__
        // Frameless forms that supply their own title bar only need the
        // exterior shadow. Preserve custom regions and existing outlines.
        if (show && changed && IsShown() && !m_dialog_outline && !PresetDialogOutline::attached(*this)) {
            m_dialog_outline = std::make_shared<PresetDialogOutline>(*this, true);
            Bind(wxEVT_MOVE, [this](wxMoveEvent& event) {
                if (IsShown()) m_dialog_outline->reveal_shadow();
                event.Skip();
            });
            Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
                if (IsShown()) m_dialog_outline->reveal_shadow();
                event.Skip();
            });
        }
        // Some forms consume wxEVT_SHOW to initialise their controls. Keep
        // the frame lifecycle independent of whether those handlers Skip().
        if (changed && m_dialog_outline) {
            m_dialog_outline->set_visible(IsShown());
            if (IsShown()) {
                if (m_dialog_outline->shadow_only()) {
                    m_dialog_outline->reveal_shadow();
                } else {
                    RefreshDialogChrome();
                    CallAfter([this] {
                        if (IsShown()) {
                            SyncOutline();
                            m_dialog_outline->reveal_shadow();
                        }
                    });
                }
            }
        }
#endif
        return changed;
    };
#ifdef __WXMSW__
    if (show && !IsShown() && m_dialog_outline && !m_dialog_outline->shadow_only()) {
        const HWND hwnd = GetHandle();
        const BOOL cloak = TRUE;
        const bool cloaked = SUCCEEDED(::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)));
        Slic3r::ScopeGuard reveal([hwnd, cloaked] {
            if (cloaked && ::IsWindow(hwnd)) {
                const BOOL uncloak = FALSE;
                ::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
            }
        });
        const bool changed = change_visibility();
        if (changed && IsShown())
            ::RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        return changed;
    }
#elif defined(__WXOSX__)
    if (show && !IsShown())
        set_rounded_dialog_window(GetHandle(), FromDIP(preset_dialog_corner_radius));
#endif
    return change_visibility();
}

void DialogWindow::SetDialogContentSizer(wxSizer* content, bool footer_chrome, HeaderSize header_size)
{
    m_dialog_prepared = true;
#ifdef __WXMSW__
    // A DPIDialog may install its content during construction, before Show()
    // prepares the frame. StyledDialog has already initialized it at creation.
    if (!m_dialog_outline) {
        const long style = GetWindowStyleFlag();
        SetWindowStyleFlag((style & ~(wxBORDER_MASK | wxCAPTION | wxCLOSE_BOX | wxMINIMIZE_BOX | wxMAXIMIZE_BOX)) |
                           wxBORDER_NONE | wxCLIP_CHILDREN);
        InitDialogFrame(style);
    }
    m_header_size = header_size;
    m_dialog_outline->set_footer_chrome(footer_chrome);
    m_dialog_header = new wxPanel(this);
    auto* header = m_dialog_header.get();
    header->SetBackgroundColour(DialogStyle::Chrome());
    header->SetBackgroundStyle(wxBG_STYLE_PAINT);
    header->Bind(wxEVT_PAINT, [this, header](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(header);
        const wxRect bounds = header->GetClientRect();
        DialogStyle::PaintChrome(dc, bounds);
        const int line = FromDIP(1);
        dc.SetPen(wxPen(DialogStyle::Divider(), line));
        dc.DrawLine(0, bounds.height - line, bounds.width, bounds.height - line);
        wxFont font = Label::Body_14;
        font.SetPointSize(m_header_size == HeaderSize::Compact ? 10 : 12);
        font.SetWeight(wxFONTWEIGHT_MEDIUM);
        font.WXAdjustToPPI(header->GetDPI());
        dc.SetFont(font);
        dc.SetTextForeground(DialogStyle::Text());
        const int inset = FromDIP(12);
        const int reserved = header->GetSizer() ? header->GetSizer()->GetMinSize().x : 0;
        const int available = std::max(1, bounds.width - 2 * inset - reserved);
        const wxString title = wxControl::Ellipsize(GetTitle(), dc, wxELLIPSIZE_END, available);
        dc.DrawText(title, inset, (bounds.height - dc.GetTextExtent(title).y) / 2);
    });
    header->Bind(wxEVT_LEFT_DOWN, [this, header](wxMouseEvent& event) {
        const wxPoint screen = header->ClientToScreen(event.GetPosition());
        const int hit = HitTestFrame(ScreenToClient(screen));
        ::PostMessage(GetHandle(), WM_NCLBUTTONDOWN, hit == HTCLIENT ? HTCAPTION : hit,
                      MAKELPARAM(screen.x, screen.y));
    });

    m_dialog_close = new Button(header, wxEmptyString);
    auto* close = m_dialog_close.get();
    close->Show((m_caption_buttons & wxCLOSE_BOX) != 0);
    close->SetCanFocus(false);
    close->SetName(_L("Close"));
    close->SetToolTip(_L("Close"));
    close->SetPaddingSize(wxSize(0, 0));
    UpdateHeaderSize();
    close->SetBackgroundStyle(wxBG_STYLE_PAINT);
    BindParameterControlFeedback(*close);
    close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Close(); });
    close->Bind(wxEVT_PAINT, [this, header, close](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(close);
        wxRect chrome = header->GetClientRect();
        chrome.Offset(-close->GetPosition());
        DialogStyle::PaintChrome(dc, chrome);
        const auto mouse = wxGetMouseState();
        if (close->GetScreenRect().Contains(mouse.GetPosition()))
            PopupListStyle::PaintRow(dc, *close, close->GetClientRect(),
                                    PopupListStyle::HoverColour(mouse.LeftIsDown() && close->HasCapture()));
        const wxBitmap icon = create_scaled_bitmap(wxGetApp().dark_mode() ? "preset_editor_close_dark" :
                                                   "preset_editor_close_light", close,
                                                   20);
        const auto size = close->GetClientSize() - icon.GetLogicalSize();
        dc.DrawBitmap(icon, size.x / 2, size.y / 2, true);
    });
    auto* header_row = new wxBoxSizer(wxHORIZONTAL);
    header_row->AddStretchSpacer();
    const auto toggle_maximize = [this] { Maximize(!::IsZoomed(GetHandle())); };
    if (m_caption_buttons & wxMAXIMIZE_BOX)
        header->Bind(wxEVT_LEFT_DCLICK, [toggle_maximize](wxMouseEvent&) { toggle_maximize(); });
    for (const auto flag : {wxMINIMIZE_BOX, wxMAXIMIZE_BOX}) {
        if (!(m_caption_buttons & flag))
            continue;
        const bool minimize = flag == wxMINIMIZE_BOX;
        auto* button = new Button(header, wxEmptyString);
        button->SetCanFocus(false);
        button->SetName(minimize ? _L("Minimize") : _L("Maximize"));
        button->SetToolTip(button->GetName());
        button->SetPaddingSize(wxSize(0, 0));
        button->SetMinSize(FromDIP(wxSize(24, 24)));
        button->SetBackgroundStyle(wxBG_STYLE_PAINT);
        BindParameterControlFeedback(*button);
        button->Bind(wxEVT_BUTTON, [this, minimize, toggle_maximize](wxCommandEvent&) {
            if (minimize) Iconize(true);
            else toggle_maximize();
        });
        button->Bind(wxEVT_PAINT, [this, header, button, minimize](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(button);
            wxRect chrome = header->GetClientRect();
            chrome.Offset(-button->GetPosition());
            DialogStyle::PaintChrome(dc, chrome);
            if (button->GetScreenRect().Contains(wxGetMousePosition()))
                PopupListStyle::PaintRow(dc, *button, button->GetClientRect(),
                                         PopupListStyle::HoverColour(button->HasCapture()));
            const int size = FromDIP(10);
            wxRect glyph = wxRect(0, 0, size, size).CentreIn(button->GetClientRect());
            dc.SetPen(wxPen(DialogStyle::Text(), FromDIP(1)));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            if (minimize) {
                dc.DrawLine(glyph.x, glyph.GetBottom(), glyph.GetRight(), glyph.GetBottom());
            } else if (::IsZoomed(GetHandle())) {
                const int shift = FromDIP(2);
                glyph.Deflate(shift / 2);
                dc.DrawRectangle(glyph);
                glyph.Offset(-shift, shift);
                dc.SetBrush(wxBrush(DialogStyle::Chrome()));
                dc.DrawRectangle(glyph);
            } else {
                dc.DrawRectangle(glyph);
            }
        });
        header_row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    }
    header_row->Add(close, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    header->SetSizer(header_row);

    auto* inner = new wxBoxSizer(wxVERTICAL);
    inner->Add(header, 0, wxEXPAND);
    inner->Add(content, 1, wxEXPAND);
    auto* outer = new wxBoxSizer(wxVERTICAL);
    outer->Add(inner, 1, wxEXPAND | wxALL, FromDIP(1));
    SetSizer(outer);
    SyncOutline();
#else
    wxUnusedVar(footer_chrome);
    wxUnusedVar(header_size);
    SetSizer(content);
#endif
}

Button* DialogWindow::AddConfirmFooter(wxSizer& layout, const wxString& confirm_label, bool compact)
{
    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    wxUnusedVar(compact);
    const auto add_button = [footer, actions](int id, const wxString& label) {
        auto* button = new Button(footer, label, wxEmptyString, 0, 0, id);
        DialogStyle::StyleAction(*button, id == wxID_OK);
        actions->Add(button, 0, wxALIGN_CENTER_VERTICAL);
        return button;
    };
    auto* cancel = add_button(wxID_CANCEL, _L("Cancel"));
    cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    actions->AddSpacer(FromDIP(8));
    auto* confirm = add_button(wxID_OK, confirm_label);
    actions->AddSpacer(FromDIP(12));
    DialogStyle::SetFooterActions(*footer, actions);
    layout.Add(footer, 0, wxEXPAND);
    return confirm;
}

void DialogWindow::SetDialogBottomLeftColour(const wxColour& colour)
{
#ifdef __WXMSW__
    m_dialog_outline->set_bottom_left_colour(colour);
    if (IsShown())
        SyncOutline();
#else
    wxUnusedVar(colour);
#endif
}

void DialogWindow::RefreshDialogChrome()
{
    Refresh(false);
#ifdef __WXMSW__
    if (m_dialog_header)
        m_dialog_header->Refresh(false);
    if (m_dialog_close)
        m_dialog_close->Refresh(false);
    if (IsShown())
        SyncOutline();
#endif
}

#ifdef __WXMSW__
void DialogWindow::UpdateHeaderSize()
{
    const int height = FromDIP(DialogStyle::header_height_dip);
    const int close_size = FromDIP(24);
    m_dialog_outline->set_title_height(height);
    if (m_dialog_header->GetMinSize().y == height && m_dialog_close->GetMinSize() == wxSize(close_size, close_size))
        return;

    m_dialog_header->SetMinSize(wxSize(-1, height));
    for (auto* button : m_dialog_header->GetChildren())
        button->SetMinSize(wxSize(close_size, close_size));
    if (GetSizer())
        Layout();
}

void DialogWindow::SyncOutline()
{
    if (!m_dialog_outline || m_dialog_outline->shadow_only())
        return;
    if (m_dialog_outline->sync(wxGetApp().dark_mode())) {
        m_fallback_size = {};
        return;
    }
    const wxSize size = GetSize();
    const int radius = m_dialog_outline->corner_radius();
    if ((size != m_fallback_size || radius != m_fallback_radius) &&
        set_preset_dialog_region(*this, size, 2 * radius)) {
        m_fallback_size = size;
        m_fallback_radius = radius;
    }
}

int DialogWindow::HitTestFrame(const wxPoint& point) const
{
    if (!HasFlag(wxRESIZE_BORDER))
        return HTCLIENT;
    const wxSize size = GetClientSize();
    const int edge = FromDIP(6);
    if (point.x < edge)
        return point.y < edge ? HTTOPLEFT : point.y >= size.y - edge ? HTBOTTOMLEFT : HTLEFT;
    if (point.x >= size.x - edge)
        return point.y < edge ? HTTOPRIGHT : point.y >= size.y - edge ? HTBOTTOMRIGHT : HTRIGHT;
    if (point.y < edge)
        return HTTOP;
    if (point.y >= size.y - edge)
        return HTBOTTOM;
    return HTCLIENT;
}

WXLRESULT DialogWindow::MSWWindowProc(WXUINT message, WXWPARAM wparam, WXLPARAM lparam)
{
    if (!m_dialog_outline || m_dialog_outline->shadow_only())
        return wxDialog::MSWWindowProc(message, wparam, lparam);
    if (message == WM_NCCALCSIZE || message == WM_NCPAINT)
        return 0;
    if (message == WM_NCACTIVATE && !::IsIconic(GetHandle()))
        return TRUE;
    if (message == WM_NCHITTEST)
        return HitTestFrame(ScreenToClient(wxPoint(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam))));
    return wxDialog::MSWWindowProc(message, wparam, lparam);
}
#endif

StyledInputDialog::StyledInputDialog(wxWindow* parent, const wxString& title, const wxString& message)
    : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_layout(new wxBoxSizer(wxVERTICAL))
{
    SetFont(Label::Body_14);
    SetForegroundColour(DialogStyle::Text());
    if (!message.empty()) {
        auto* text = new wxStaticText(this, wxID_ANY, wxEmptyString);
        text->SetLabelText(message);
        text->SetForegroundColour(DialogStyle::Text());
        text->Wrap(FromDIP(410));
        m_layout->Add(text, 0, wxTOP | wxLEFT | wxRIGHT, FromDIP(20));
    }
}

Button* StyledInputDialog::SetInput(wxWindow& control)
{
    auto* input = dynamic_cast<wxTextCtrl*>(&control);
    const bool list = dynamic_cast<DialogStyle::ScrollView*>(&control) != nullptr;
    if (list || (input && input->IsMultiLine()))
        m_layout->Add(DialogStyle::ScrollArea(control, list), 1, wxEXPAND | wxALL, FromDIP(20));
    else
        m_layout->Add(&control, 1, wxEXPAND | wxALL, FromDIP(20));
    Button* ok = AddConfirmFooter(*m_layout, _L("OK"), true);
    ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (Validate() && TransferDataFromWindow())
            EndModal(wxID_OK);
    });
    SetDialogContentSizer(m_layout, true, HeaderSize::Compact);
    SetEscapeId(wxID_CANCEL);
    SetDefaultItem(ok);
    Fit();
    CentreOnParent();
    control.SetFocus();
    return ok;
}

void StyledInputDialog::on_dpi_changed(const wxRect&)
{
    Fit();
    RefreshDialogChrome();
}

StyledTextEntryDialog::StyledTextEntryDialog(wxWindow* parent, const wxString& message, const wxString& title,
                                             const wxString& initial, bool multiline)
    : StyledInputDialog(parent, title, message)
{
    if (multiline) {
        m_text = DialogStyle::MultilineText(this, initial, wxBORDER_NONE, FromDIP(wxSize(430, 80)));
        m_text->SetFont(::Label::Body_14);
        const int rows = std::clamp(m_text->GetNumberOfLines(), 4, 8);
        m_text->SetMinSize(wxSize(FromDIP(430), rows * m_text->GetCharHeight()));
        m_text->SetBackgroundColour(DialogStyle::Sidebar());
        m_text->SetForegroundColour(DialogStyle::Text());
        SetInput(*m_text);
    } else {
        auto* editor = new TextInput(this, initial, wxEmptyString, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(340, 30)));
        m_text = editor->GetTextCtrl();
        SetInput(*editor);
    }
    m_text->SelectAll();
    m_text->SetFocus();
}

wxString StyledTextEntryDialog::GetValue() const
{
    return m_text->GetValue();
}

StyledProgressDialog::StyledProgressDialog(wxWindow* parent, const wxString& title, Mode mode)
    : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
                   mode == Mode::Rebuild ? wxCAPTION | wxDIALOG_NO_PARENT :
                   mode == Mode::FileImport ? wxCAPTION | wxCLOSE_BOX : wxCAPTION)
    , m_mode(mode)
{
    auto* content = new wxBoxSizer(wxVERTICAL);
    m_message = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                 wxST_NO_AUTORESIZE);
    m_message->SetFont(::Label::Body_14);
    m_message->SetForegroundColour(DialogStyle::Text());
    m_message->SetBackgroundColour(DialogStyle::Surface());
    content->Add(m_message, 0, wxEXPAND | wxBOTTOM, FromDIP(14));

    m_bar = new ::ProgressBar(this);
    m_bar->SetBackgroundColour(DialogStyle::Surface());
    m_bar->SetProgressForedColour(DialogStyle::Divider());
    m_bar->SetProgressBackgroundColour(wxColour("#1FCA63"));
    content->Add(m_bar, 0, wxEXPAND);
    auto* layout = new wxBoxSizer(wxVERTICAL);
    layout->Add(content, 1, wxEXPAND | wxALL, FromDIP(20));

    if (mode == Mode::FileImport) {
        auto* footer = new wxPanel(this);
        DialogStyle::StyleFooter(*footer);
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->AddStretchSpacer();
        m_cancel = new Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
        DialogStyle::StyleAction(*m_cancel);
        m_cancel->SetPaddingSize(FromDIP(wxSize(10, 0)));
        row->Add(m_cancel, 0, wxALIGN_CENTER_VERTICAL);
        DialogStyle::SetFooterActions(*footer, row, 12);
        layout->Add(footer, 0, wxEXPAND);
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Cancel(); }, wxID_CANCEL);
    }
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        Cancel();
        if (event.CanVeto())
            event.Veto();
    });
    SetDialogContentSizer(layout, m_cancel != nullptr, HeaderSize::Compact);
}

StyledProgressDialog::~StyledProgressDialog()
{
    if (IsShown()) Hide();
}

void StyledProgressDialog::Cancel()
{
    if (!m_cancel || m_finished || m_cancelled) return;
    m_cancelled = true;
    m_full_message = _L("Canceling...");
    FitContent();
    m_message->SetToolTip(m_full_message);
    m_cancel->Disable();
}

void StyledProgressDialog::CancelForExit()
{
    if (m_mode != Mode::FileImport || m_finished)
        return;
    Cancel();
    SetTitle(_L("Application is closing"));
    m_full_message = _L("Cancelling import and closing...");
    FitContent();
    m_message->SetToolTip(m_full_message);
    Update();
}

bool StyledProgressDialog::SetProgress(int value, const wxString& message)
{
    // A rebuild replaces the main frame while the progress dialog stays open.
    if (m_mode == Mode::Rebuild && IsShown())
        modeless_dialogs.shown(*this);
    if (m_finished) return true;
    // While the archive worker unwinds, keep pumping paint and input events
    // without overwriting the cancellation message or reopening a hidden dialog.
    if (m_cancelled && !IsShown()) return false;
    if (!m_cancelled && !message.empty() && message != m_full_message) {
        m_full_message = message;
        if (m_mode != Mode::Rebuild) m_message->SetToolTip(message);
        FitContent();
    }
    if (!m_cancelled)
        m_bar->SetValue(std::clamp(value, 0, 100));
    if (!IsShown()) {
        if (m_full_message.empty()) FitContent();
        if (GetParent()) CentreOnParent();
        else CentreOnScreen();
        Show();
#ifdef __WXOSX__
        if (m_cancel) Raise();
#endif
    }
    if (auto* loop = wxEventLoopBase::GetActive())
        loop->YieldFor(wxEVT_CATEGORY_UI | (m_cancel ? wxEVT_CATEGORY_USER_INPUT : 0));
    Update();
    if (value >= 100 && !m_cancelled) {
        m_finished = true;
        Hide();
    }
    return !m_cancelled;
}

void StyledProgressDialog::FitContent()
{
    const int width = FromDIP(360);
    wxClientDC dc(m_message);
    dc.SetFont(m_message->GetFont());
    wxString wrapped;
    const auto extent = ::Label::split_lines(dc, width - FromDIP(4), m_full_message, wrapped);
    m_message->SetLabelText(wrapped);
    m_message->SetMinSize(wxSize(width, std::max(extent.y, dc.GetCharHeight()) + FromDIP(2)));
    if (m_cancel)
        m_cancel->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    m_bar->SetHeight(FromDIP(8));
    Fit();
    Layout();
}

void StyledProgressDialog::on_dpi_changed(const wxRect&)
{
    FitContent();
    RefreshDialogChrome();
}

} // namespace Slic3r::GUI
