#include "MsgDialog.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/DialogScroll.hpp"
#include "Widgets/DialogList.hpp"
#include "simple/MCPChatPanel.hpp"

#include <wx/settings.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/button.h>
#include <wx/statbmp.h>
#include <wx/scrolwin.h>
#include <wx/display.h>
#include <wx/dataview.h>
#include <wx/clipbrd.h>
#include <wx/checkbox.h>
#include <wx/html/htmlwin.h>
#include <wx/html/htmlcell.h>

#include <boost/algorithm/string/replace.hpp>
#include <boost/log/trivial.hpp>
#include <boost/log/core.hpp>
#include <algorithm>
#include <thread>

#include "libslic3r/libslic3r.h"
#include "libslic3r/LegacyK3Project.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Color.hpp"
#include "GUI.hpp"
#include "I18N.hpp"
//#include "ConfigWizard.hpp"
#include "wxExtensions.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "GUI_App.hpp"
#include "libslic3r/common_header/common_header.h"
#define DESIGN_INPUT_SIZE wxSize(FromDIP(100), -1)

namespace Slic3r {
namespace GUI {
MsgDialog::MsgDialog(wxWindow* parent, const wxString& title, const wxString& headline,
                     long style, wxBitmap bitmap, bool useApplyStyle)
    : StyledDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY,
                   title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , boldfont(wxGetApp().normal_font())
    , content_sizer(new wxBoxSizer(wxVERTICAL))
    , btn_sizer(new wxBoxSizer(wxHORIZONTAL))
    , m_dsa_sizer(new wxBoxSizer(wxHORIZONTAL))
    , m_footer(new wxPanel(this))
{
    boldfont.SetWeight(wxFONTWEIGHT_BOLD);
    SetFont(::Label::Body_14);
    SetForegroundColour(DialogStyle::Text());
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* body = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxBoxSizer(wxVERTICAL);
    logo = new wxStaticBitmap(this, wxID_ANY, bitmap);
    body->Add(logo, 0, wxALIGN_TOP | wxRIGHT, FromDIP(16));
    text->Add(content_sizer, 1, wxEXPAND);
    text->Add(m_dsa_sizer, 0, wxEXPAND);
    body->Add(text, 1, wxALIGN_CENTER_VERTICAL);
    layout->Add(body, 1, wxEXPAND | wxALL, FromDIP(20));

    DialogStyle::StyleFooter(*m_footer);
    btn_sizer->AddStretchSpacer();
    if (useApplyStyle)
        apply_style(style);
    if (bitmap.IsOk()) {
        m_icon.clear();
        logo->Show();
        logo->SetBitmap(bitmap);
    }
    DialogStyle::SetFooterActions(*m_footer, btn_sizer, 12);
    layout->Add(m_footer, 0, wxEXPAND);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    SetEscapeId(wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        if (IsModal())
            EndModal(wxID_CANCEL);
        else
            event.Skip();
    });
}

void MsgDialog::show_dsa_button(const wxString& title)
{
    if (!m_checkbox_dsa) {
        m_checkbox_dsa = new CheckBox(this);
        m_checkbox_dsa->SetFont(::Label::Body_13);
        m_dsa_sizer->Add(m_checkbox_dsa, 0, wxTOP, FromDIP(12));
        m_checkbox_dsa->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            wxCommandEvent change(EVT_CHECKBOX_CHANGE);
            change.SetInt(m_checkbox_dsa->GetValue());
            change.SetEventObject(this);
            wxPostEvent(this, change);
            e.Skip();
        });
    }
    m_checkbox_dsa->SetLabel(title.IsEmpty() ? _L("Don't show again") : title);
    m_checkbox_dsa->SetParameterSwitch();
    finalize();
}

bool MsgDialog::get_checkbox_state() 
{
    if (m_checkbox_dsa) {
        return m_checkbox_dsa->GetValue();
    }
    return false;
}

void MsgDialog::resize_action(Button& action)
{
    action.SetPaddingSize(FromDIP(wxSize(10, 0)));
    action.SetMinSize(FromDIP(DialogStyle::action_size_dip()));
}

void MsgDialog::on_dpi_changed(const wxRect&)
{
    if (!m_icon.empty())
        logo->SetBitmap(create_scaled_bitmap(m_icon, this, 48, false));
    if (m_checkbox_dsa)
        m_checkbox_dsa->SetParameterSwitch();
    for (Button* button : m_buttons)
        resize_action(*button);
    if (m_ask_ai_button)
        resize_action(*m_ask_ai_button);
    Fit();
    RefreshDialogChrome();
}

void MsgDialog::add_diagnostic_action(const nlohmann::json& diagnostic)
{
    if (m_ask_ai_button || !wxGetApp().plater())
        return;
    m_ask_ai_button = new Button(m_footer, _L("Ask AI"), "navigation_ai_agent_active", 0, 16);
    DialogStyle::StyleAction(*m_ask_ai_button);
    resize_action(*m_ask_ai_button);
    btn_sizer->Insert(2, m_ask_ai_button, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
    m_ask_ai_button->Bind(wxEVT_BUTTON, [this, diagnostic](wxCommandEvent&) {
        if (IsModal()) EndModal(wxID_CANCEL);
        else Hide();
        wxGetApp().CallAfter([diagnostic] { AskAIAboutDiagnostic(diagnostic); });
    });
    Layout();
    Fit();
    CenterOnParent();
}

void MsgDialog::SetButtonLabel(wxWindowID id, const wxString& label, bool set_focus)
{
    if (auto* button = get_button(id)) {
        button->SetLabel(label);
        resize_action(*button);
        if (set_focus) {
            SetDefaultItem(button);
            button->SetFocus();
        }
        Fit();
        Layout();
    }
}

Button* MsgDialog::add_button(wxWindowID id, bool set_focus, const wxString& label)
{
    auto* button = new Button(m_footer, label, wxEmptyString, 0, 0, id);
    // Some dialogs offer both OK and Yes (e.g. sync and resync). Reserve
    // the accent and the rightmost position for one affirmative action.
    const bool has_primary = get_button(wxID_OK) || get_button(wxID_YES) || get_button(wxID_RETRY);
    const bool primary = !has_primary && (id == wxID_OK || id == wxID_YES || id == wxID_RETRY);
    DialogStyle::StyleAction(*button, primary);
    resize_action(*button);
    const size_t index = btn_sizer->GetItemCount() - (m_footer->GetSizer() ? 1 : 0) - (has_primary ? 1 : 0);
    btn_sizer->Insert(index, button, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
    m_buttons.push_back(button);
    if (m_footer->GetSizer()) {
        // Sync and overwrite dialogs add actions after MessageDialog has
        // fitted its initial content, sometimes with no buttons at all.
        m_footer->Show();
        Fit();
        Layout();
    }
    button->Bind(wxEVT_BUTTON, [this, id](wxCommandEvent&) {
        if (IsModal()) {
            EndModal(id);
        } else {
            SetReturnCode(id);
            Hide();
        }
    });
    if (set_focus) {
        SetDefaultItem(button);
        button->SetFocus();
    }
    return button;
}

Button* MsgDialog::get_button(wxWindowID id)
{
    for (auto* button : m_buttons)
        if (button->GetId() == id)
            return button;
    return nullptr;
}

void MsgDialog::set_message_icon(long style)
{
    if (style & wxICON_NONE) {
        logo->Hide();
        return;
    }
    m_icon = style & wxAPPLY            ? "completed" :
             style & wxICON_WARNING     ? "exclamation" :
             style & wxICON_INFORMATION ? "info" :
             style & wxICON_ERROR       ? "error_message" :
             style & wxICON_QUESTION    ? "question" : Slic3r::CxBuildInfo::getIconName();
    logo->SetBitmap(create_scaled_bitmap(m_icon, this, 48, false));
}

void MsgDialog::apply_style(long style)
{
    const bool prefer_cancel = (style & wxCANCEL) && ((style & wxCANCEL_DEFAULT) || !(style & (wxOK | wxYES)));
    const bool prefer_no = (style & wxNO) && (style & wxNO_DEFAULT) && !prefer_cancel;
    if (style & wxOK)     add_button(wxID_OK, !prefer_cancel, _L("OK"));
    if (style & wxYES)    add_button(wxID_YES, !prefer_no && !prefer_cancel, _L("Yes"));
    if (style & wxNO)     add_button(wxID_NO, prefer_no, _L("No"));
    if (style & wxCANCEL) add_button(wxID_CANCEL, prefer_cancel, _L("Cancel"));
    if (style & wxHELP)   add_button(wxID_HELP, false, _L("Help"));
    set_message_icon(style);
}

void MsgDialog::finalize()
{
    m_footer->Show(!m_buttons.empty() || m_ask_ai_button);
    SetMinSize(wxSize(FromDIP(360), wxDefaultCoord));
#ifdef __WXGTK__
    // Startup dialogs can precede GTK's first measurement of the title bar.
    // Request the complete client area, including any late-added checkbox.
    if (!GetParent())
        GetSizer()->Fit(this);
    else
#endif
        Fit();
    Layout();
    RefreshDialogChrome();
    CenterOnParent();
}

int show_dialog_message(const wxString& message, const wxString& caption, long style,
                        wxWindow* parent, int x, int y)
{
    // Startup failures can occur before the application has fonts or an icon bundle.
    auto* app = dynamic_cast<GUI_App*>(wxTheApp);
    if (!wxIsMainThread() || !app || !app->app_config || !app->mainframe)
        return wxMessageBox(message, caption, style, parent, x, y);

    if (!(style & (wxOK | wxYES | wxNO | wxCANCEL)))
        style |= wxOK;
    MessageDialog dialog(parent, message, caption, style);
    if (x != wxDefaultCoord && y != wxDefaultCoord)
        dialog.Move(x, y);
    // wxMessageBox returns style flags. ShowModal returns control identifiers.
    switch (dialog.ShowModal()) {
    case wxID_OK:  return wxOK;
    case wxID_YES: return wxYES;
    case wxID_NO:  return wxNO;
    case wxID_HELP: return wxHELP;
    default:       return wxCANCEL;
    }
}

static wxString legacy_k3_scope_label(const LegacyK3Scope &scope)
{
    const auto numbered = [](const wxString &kind, size_t number, const std::string &name) {
        wxString label = wxString::Format("%s %u", kind, static_cast<unsigned>(number));
        if (!name.empty())
            label += " (" + wxString::FromUTF8(name) + ")";
        return label;
    };
    if (scope.kind == LegacyK3ScopeKind::Material)
        return _L("Material") + " " + wxString::FromUTF8(scope.part_name);
    wxString label = numbered(_L("Object"), scope.object_number, scope.object_name);
    if (scope.kind == LegacyK3ScopeKind::Volume)
        label += " / " + numbered(_L("Part"), scope.part_number, scope.part_name);
    if (scope.kind == LegacyK3ScopeKind::HeightRange)
        label += wxString::Format(" / %s %g - %g mm", _L("Height range"), scope.min_height, scope.max_height);
    return label;
}

static wxString legacy_k3_nozzle_type_label(const std::string &type)
{
    const wxString key = wxString::FromUTF8(type);
    wxString flow;
    if (key.StartsWith("Direct Drive ", &flow))
        return _L("Direct Drive") + " / " + _(flow);
    if (key.StartsWith("Bowden ", &flow))
        return _L("Bowden") + " / " + _(flow);
    return key;
}

static wxString legacy_k3_candidate_label(const LegacyK3LocalCandidate &candidate, const ConfigOptionDef *def, bool common)
{
    wxString value = candidate.inherited ? _L("Inherit from the parent setting") : wxString::FromUTF8(candidate.value);
    if (!candidate.inherited && def != nullptr && !def->sidetext.empty() && !value.EndsWith("%")) {
        // Dual-unit settings store a percent sign only on percentage values.
        const std::string unit = def->sidetext.substr(0, def->sidetext.find(" or %"));
        value += " " + _(unit);
    }
    wxArrayString sources;
    for (const auto &source : candidate.sources) {
        wxString nozzle = wxString::Format(_L("Nozzle %d"), static_cast<int>(source.nozzle));
        if (common)
            nozzle += " / " + legacy_k3_nozzle_type_label(source.type);
        sources.Add(nozzle);
    }
    return value + "  (" + wxJoin(sources, ',') + ")";
}

bool choose_legacy_k3_process_values(wxWindow *parent, const std::vector<LegacyK3LocalConflict> &conflicts,
                                     std::vector<size_t> &choices)
{
    DialogWindow dialog(parent, wxID_ANY, _L("Choose settings for this 3MF"), wxDefaultPosition, wxDefaultSize,
                    wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    dialog.SetBackgroundColour(*wxWHITE);
    const int margin = dialog.FromDIP(12);
    const wxSize work_area = wxDisplay(&dialog).GetClientArea().GetSize();
    const int width = std::min(dialog.FromDIP(620), work_area.x * 9 / 10);
    auto *layout = new wxBoxSizer(wxVERTICAL);
    auto *intro = new wxStaticText(&dialog, wxID_ANY,
        _L("The old project saved several values for the same local setting. Select one value for each setting to continue."));
    intro->Wrap(width - 2 * margin);
    layout->Add(intro, 0, wxALL | wxEXPAND, margin);

    auto *scroll = new DialogStyle::ScrollView(&dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxTAB_TRAVERSAL);
    scroll->SetBackgroundColour(*wxWHITE);
    scroll->SetScrollRate(0, dialog.FromDIP(12));
    auto *rows = new wxBoxSizer(wxVERTICAL);
    std::vector<wxDataViewListCtrl *> lists;
    for (const LegacyK3LocalConflict &conflict : conflicts) {
        const ConfigOptionDef *def = print_config_def.get(conflict.key);
        wxString parameter = wxString::FromUTF8(conflict.key);
        if (def != nullptr && !def->label.empty()) {
            parameter = _(def->full_label.empty() ? def->label : def->full_label);
            if (!def->category.empty())
                parameter = _(def->category) + " / " + parameter;
        }
        const bool common = conflict.nozzle_type.empty();
        const wxString type = common ? _L("Shared across nozzle types") : legacy_k3_nozzle_type_label(conflict.nozzle_type);
        const wxString heading = legacy_k3_scope_label(conflict.scope) + "\n" + parameter
            + wxString::Format("  (%g mm / %s)", conflict.diameter, type);
        auto *label = new wxStaticText(scroll, wxID_ANY, wxEmptyString);
        label->SetLabelText(heading);
        label->Wrap(width - 4 * margin);
        rows->Add(label, 0, wxBOTTOM | wxEXPAND, dialog.FromDIP(3));

        wxArrayString items;
        for (const auto &candidate : conflict.candidates)
            items.Add(legacy_k3_candidate_label(candidate, def, common));
        auto* list = DialogStyle::CreateList(scroll, wxDefaultSize, wxDV_NO_HEADER);
        list->SetName(heading);
        int column_width = 1;
        for (const auto& item : items)
            column_width = std::max(column_width, list->GetTextExtent(item).x + dialog.FromDIP(16));
        DialogStyle::AppendTextColumn(*list, wxEmptyString, column_width);
        for (const auto& item : items)
            list->AppendItem({item});

        const int lines = static_cast<int>(std::min<size_t>(items.size(), 5));
        list->SetMinSize(wxSize(1, lines * DialogStyle::ListRowHeight(*list) + list->GetWindowBorderSize().y));
        rows->Add(DialogStyle::ScrollArea(*list, true), 0, wxEXPAND | wxBOTTOM, margin);
        lists.push_back(list);
    }
    scroll->SetSizer(rows);
    layout->Add(DialogStyle::ScrollArea(*scroll), 1, wxEXPAND | wxLEFT | wxRIGHT, margin);

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    auto* cancel = new Button(&dialog, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
    auto* accept = new Button(&dialog, _L("Continue import"), wxEmptyString, 0, 0, wxID_OK);
    actions->Add(cancel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, dialog.FromDIP(8));
    actions->Add(accept, 0, wxALIGN_CENTER_VERTICAL);
    layout->Add(actions, 0, wxEXPAND | wxALL, margin);
    cancel->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_CANCEL); });
    accept->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_OK); });
    dialog.SetEscapeId(wxID_CANCEL);
    accept->Disable();
    for (auto* list : lists)
        list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [accept, &lists](wxDataViewEvent &) {
            accept->Enable(std::all_of(lists.begin(), lists.end(),
                [](wxDataViewListCtrl* item) { return item->GetSelectedRow() != wxNOT_FOUND; }));
        });

    dialog.SetSizer(layout);
    const int chrome_height = layout->CalcMin().y - scroll->GetEffectiveMinSize().y;
    dialog.SetClientSize(width, std::min(chrome_height + rows->CalcMin().y, work_area.y * 3 / 4));
    dialog.Layout();
    scroll->FitInside();
    wxGetApp().UpdateDlgDarkUI(&dialog);
    dialog.CentreOnParent();
    if (dialog.ShowModal() != wxID_OK)
        return false;

    choices.clear();
    for (auto* list : lists)
        choices.push_back(static_cast<size_t>(list->GetSelectedRow()));
    return true;
}

// This is a local, selectable message renderer. wxHtmlWindow otherwise
// restores native bars every time it lays out a page, including on resize.
class MessageBody final : public wxHtmlWindow
{
public:
    using wxHtmlWindow::wxHtmlWindow;
#ifdef __WXMSW__
protected:
    void DoShowScrollbars(wxScrollbarVisibility, wxScrollbarVisibility) override
    {
        wxHtmlWindow::DoShowScrollbars(wxSHOW_SB_NEVER, wxSHOW_SB_NEVER);
    }
#endif
};

static void add_msg_content(wxWindow* parent, wxBoxSizer* content, wxString message,
                            bool monospaced = false, bool marked = false)
{
    const wxDisplay display(parent);
    const wxSize work_area = display.IsOk() ? display.GetClientArea().GetSize() : parent->FromDIP(wxSize(1024, 768));
    const int width = std::max(parent->FromDIP(160), std::min(parent->FromDIP(marked || monospaced ? 640 : 460),
                                                              work_area.x - parent->FromDIP(160)));
    const int height = std::max(parent->FromDIP(80), std::min(parent->FromDIP(360), work_area.y - parent->FromDIP(220)));
    const wxFont font = ::Label::Body_14.IsOk() ? ::Label::Body_14 : parent->GetFont();
    message.Replace("\r\n", "\n");
    if (!marked && !monospaced) {
        wxClientDC dc(parent);
        dc.SetFont(font);
        wxString wrapped;
        const wxSize extent = ::Label::split_lines(dc, width, message, wrapped) + parent->FromDIP(wxSize(4, 4));
        if (extent.y <= height && extent.x <= width + parent->FromDIP(4)) {
            auto* text = new wxStaticText(parent, wxID_ANY, wxEmptyString);
            text->SetFont(font);
            text->SetForegroundColour(DialogStyle::Text());
            text->SetBackgroundColour(DialogStyle::Surface());
            text->SetLabelText(wrapped);
            text->SetMinSize(extent);
            content->Add(text, 0, wxEXPAND);
            return;
        }
        message = std::move(wrapped);
    }

    // Preserve selectable markup, tables and diagnostic code. Constrain the
    // viewport, never the complete dialog, so actions remain reachable.
    auto* html = new MessageBody(parent, wxID_ANY, wxDefaultPosition, wxSize(width, height),
                                  wxHW_SCROLLBAR_AUTO | wxBORDER_NONE);
    const auto ink = DialogStyle::Text();
    const auto surface = DialogStyle::Surface();
    html->SetBackgroundColour(surface);
    html->SetBorders(0);
    const int pt = font.GetPointSize();
    const int sizes[] = {pt, pt, pt, pt, pt, pt, pt};
    html->SetFonts(font.GetFaceName(), wxGetApp().code_font().GetFaceName(), sizes);
    std::string escaped = xml_escape(message.ToUTF8().data(), marked);
    if (monospaced)
        escaped = "<pre><code>" + escaped + "</code></pre>";
    else
        boost::replace_all(escaped, "\n", "<br>");
    html->SetPage("<html><body bgcolor=\"" + surface.GetAsString(wxC2S_HTML_SYNTAX) +
                  "\"><font color=\"" + ink.GetAsString(wxC2S_HTML_SYNTAX) + "\">" +
                  wxString::FromUTF8(escaped) + "</font></body></html>");
    const auto* page = html->GetInternalRepresentation();
    const int desired = page ? page->GetHeight() + parent->FromDIP(20) : height;
    html->SetMinSize(wxSize(width, std::min(desired, height)));
    content->Add(DialogStyle::ScrollArea(*html, true), 1, wxEXPAND);
}

// ErrorDialog

ErrorDialog::ErrorDialog(wxWindow *parent, const wxString &msg, bool monospaced_font)
    : MsgDialog(parent, wxString::Format(_(L("%s error")), SLIC3R_APP_FULL_NAME), 
                        wxString::Format(_(L("%s has encountered an error")), SLIC3R_APP_FULL_NAME), wxOK)
	, msg(msg)
{
    add_msg_content(this, content_sizer, msg, monospaced_font);

    set_message_icon(wxICON_ERROR);
    finalize();
}

StyledConfirmDialog::StyledConfirmDialog(wxWindow* parent, const wxString& title, const wxString& message,
                                         long style, bool remember_choice,
                                         const wxString& yes_label, const wxString& no_label, Presentation presentation)
    : StyledDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_presentation(presentation)
    , m_prompt(message)
    , m_icon(style & wxICON_QUESTION ? "question" :
             style & wxICON_WARNING ? "exclamation" :
             style & wxICON_INFORMATION ? "info" : Slic3r::CxBuildInfo::getIconName())
{
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* body = new wxPanel(this);
    body->SetBackgroundColour(DialogStyle::Surface());
    auto* content = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxBoxSizer(wxVERTICAL);

    m_logo = new wxStaticBitmap(body, wxID_ANY, wxNullBitmap);
    content->Add(m_logo, 0, wxALIGN_TOP | wxRIGHT, FromDIP(16));

    // Lists of conflicting presets can be longer than the display. Keep the actions visible.
    wxScrolledWindow* scroll = nullptr;
    if (m_presentation != Presentation::NeutralChoice && message.Contains("\n")) {
        scroll = new DialogStyle::ScrollView(body, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxVSCROLL | wxHSCROLL);
        scroll->SetBackgroundColour(DialogStyle::Surface());
        scroll->SetSizer(new wxBoxSizer(wxVERTICAL));
        text->Add(DialogStyle::ScrollArea(*scroll, true), 0, wxEXPAND);
    }
    m_message = new wxStaticText(scroll ? static_cast<wxWindow*>(scroll) : body, wxID_ANY, wxEmptyString);
    m_message->SetFont(::Label::Body_14);
    m_message->SetForegroundColour(DialogStyle::Text());
    (scroll ? scroll->GetSizer() : text)->Add(m_message, 0, wxEXPAND);
    if (remember_choice) {
        m_remember = new CheckBox(body);
        m_remember->SetLabel(_L("Remember my choice."));
        m_remember->SetFont(::Label::Body_13);
        text->Add(m_remember, 0, wxTOP, FromDIP(12));
    }
    content->Add(text, 1, wxALIGN_CENTER_VERTICAL);
    auto* body_sizer = new wxBoxSizer(wxVERTICAL);
    body_sizer->Add(content, 0, wxEXPAND | wxALL, FromDIP(20));
    body->SetSizer(body_sizer);
    layout->Add(body, 1, wxEXPAND);

    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    const auto add_action = [this, footer, actions](int id, const wxString& label) {
        auto* button = new Button(footer, label, wxEmptyString, 0, 0, id);
        DialogStyle::StyleAction(*button, id == wxID_YES || id == wxID_OK);
        actions->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
        button->Bind(wxEVT_BUTTON, [this, id](wxCommandEvent&) { EndModal(id); });
        m_actions.push_back(button);
        return button;
    };
    const bool restart = presentation == Presentation::Restart;
    auto* cancel = restart && (style & wxCANCEL) ? add_action(wxID_CANCEL, _L("Cancel")) : nullptr;
    auto* primary = (style & wxYES) ? add_action(wxID_YES, yes_label.empty() ? _L("Yes") : yes_label)
                                    : add_action(wxID_OK, _L("OK"));
    auto* default_button = primary;
    if (style & wxNO) {
        auto* no = add_action(wxID_NO, no_label.empty() ? _L("No") : no_label);
        if (style & wxNO_DEFAULT)
            default_button = no;
    }
    if (style & wxCANCEL) {
        if (!cancel)
            cancel = add_action(wxID_CANCEL, _L("Cancel"));
        if (style & wxCANCEL_DEFAULT)
            default_button = cancel;
    }

    DialogStyle::SetFooterActions(*footer, actions, 12);
    layout->Add(footer, 0, wxEXPAND);
    SetDialogContentSizer(layout, true, restart ? HeaderSize::Standard : HeaderSize::Compact);

    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        if (IsModal())
            EndModal(wxID_CANCEL);
        else
            event.Skip();
    });
    SetAffirmativeId(primary->GetId());
    SetEscapeId(wxID_CANCEL);
    SetDefaultItem(default_button);
    on_dpi_changed(wxRect());
    CenterOnParent();
    // Keep Cancel as the safe default without drawing a focus ring until Tab is used.
    if (restart && scroll)
        scroll->SetFocusIgnoringChildren();
    else
        default_button->SetFocus();
}

bool StyledConfirmDialog::remembers_choice() const
{
    return m_remember && m_remember->GetValue();
}

void StyledConfirmDialog::on_dpi_changed(const wxRect&)
{
    m_logo->SetBitmap(create_scaled_bitmap(m_icon, this, 48, false));
    if (m_presentation != Presentation::Default) {
        // Measure the wrapped prompt at the current DPI, including lines without spaces.
        wxClientDC dc(m_message);
        dc.SetFont(m_message->GetFont());
        wxString wrapped;
        const wxSize extent = ::Label::split_lines(dc, FromDIP(480), m_prompt, wrapped);
        m_message->SetLabelText(wrapped);
        m_message->SetMinSize(extent + FromDIP(wxSize(4, 4)));
    } else {
        m_message->SetLabelText(m_prompt);
        m_message->Wrap(FromDIP(352));
    }
    if (auto* scroll = dynamic_cast<wxScrolledWindow*>(m_message->GetParent())) {
        scroll->SetScrollRate(FromDIP(12), FromDIP(12));
        const wxSize content = scroll->GetSizer()->CalcMin();
        const int height = std::min(content.y, FromDIP(320));
        const int bar = content.y > height ? wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, this) : 0;
        scroll->SetMinSize(wxSize(std::min(content.x, FromDIP(480)) + bar, height));
        scroll->FitInside();
    }
    if (m_remember)
        m_remember->SetParameterSwitch();
    for (auto* button : m_actions) {
        button->SetPaddingSize(FromDIP(wxSize(10, 0)));
        button->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
    }
    GetSizer()->SetSizeHints(this);
    RefreshDialogChrome();
}

SaveProjectConfirmDialog::SaveProjectConfirmDialog(wxWindow* parent, long buttons, bool remember_choice)
    : StyledConfirmDialog(parent, wxString(SLIC3R_APP_FULL_NAME) + " - " + _L("Save"),
                          _L("The current project has unsaved changes, save it before continue?"),
                          buttons, remember_choice)
{
}

// WarningDialog

WarningDialog::WarningDialog(wxWindow *parent,
                             const wxString& message,
                             const wxString& caption/* = wxEmptyString*/,
                             long style/* = wxOK*/)
    : MsgDialog(parent, caption.IsEmpty() ? wxString::Format(_L("%s warning"), SLIC3R_APP_FULL_NAME) : caption, 
                        wxString::Format(_L("%s has a warning")+":", SLIC3R_APP_FULL_NAME), style)
{
    add_msg_content(this, content_sizer, message);
    finalize();
}

// MessageDialog

MessageDialog::MessageDialog(wxWindow* parent,
    const wxString& message,
    const wxString& caption/* = wxEmptyString*/,
    long style/* = wxOK*/)
    : MsgDialog(parent, caption.IsEmpty() ? wxString::Format(_L("%s info"), SLIC3R_APP_FULL_NAME) : caption, wxEmptyString, style)
{
    add_msg_content(this, content_sizer, message);
    finalize();
}


// RichMessageDialog

RichMessageDialog::RichMessageDialog(wxWindow* parent,
    const wxString& message,
    const wxString& caption/* = wxEmptyString*/,
    long style/* = wxOK*/)
    : MsgDialog(parent, caption.IsEmpty() ? wxString::Format(_L("%s info"), SLIC3R_APP_FULL_NAME) : caption, wxEmptyString, style)
{
    add_msg_content(this, content_sizer, message);
    finalize();
}

RichMessageDialog::RichMessageDialog(
    wxWindow* parent, const wxString& message, int useApplyStyle, const wxString& caption/* = wxEmptyString*/, long style/* = wxOK*/)
    : MsgDialog(parent, caption.IsEmpty() ? wxString::Format(_L("%s info"), SLIC3R_APP_FULL_NAME) : caption, wxEmptyString, style, wxNullBitmap, (bool)useApplyStyle)
{

}

int RichMessageDialog::ShowModal()
{
    if (!GetCustomYesLabel().empty())    SetButtonLabel(wxID_YES, GetCustomYesLabel());
    if (!GetCustomNoLabel().empty())     SetButtonLabel(wxID_NO, GetCustomNoLabel());
    if (!GetCustomOKLabel().empty())     SetButtonLabel(wxID_OK, GetCustomOKLabel());
    if (!GetCustomCancelLabel().empty()) SetButtonLabel(wxID_CANCEL, GetCustomCancelLabel());
    if (!GetCustomHelpLabel().empty())   SetButtonLabel(wxID_HELP, GetCustomHelpLabel());
    if (!m_checkBoxText.IsEmpty()) {
        show_dsa_button(m_checkBoxText);
        m_checkbox_dsa->SetValue(m_checkBoxValue);
    }
    Layout();

    return MsgDialog::ShowModal();
}

bool RichMessageDialog::IsCheckBoxChecked() const
{
    if (m_checkbox_dsa)
        return m_checkbox_dsa->GetValue();

    return m_checkBoxValue;
}

ChangeBtnRichMsgDlg::ChangeBtnRichMsgDlg(wxWindow*       parent, const wxString& message, bool useApplyStyle, 
                                     const wxString& caption /* = wxEmptyString*/,
                                     long            style /* = wxOK*/)
    : RichMessageDialog(parent, message, (int)useApplyStyle, caption, style)
{
    if (!useApplyStyle)
        apply_style(style);

    add_msg_content(this, content_sizer, message);
    finalize();
}

void ChangeBtnRichMsgDlg::apply_style(long style) {
    if (style & wxOK)
        add_button(wxID_OK, true, _L("Cancel Export"));
    if (style & wxYES)
        add_button(wxID_YES, true, _L("Yes"));
    if (style & wxNO)
        add_button(wxID_NO, false, _L("No"));
    if (style & wxCANCEL)
        add_button(wxID_CANCEL, false, _L("Continue Export"));

    set_message_icon(style);
}

// InfoDialog
InfoDialog::InfoDialog(wxWindow* parent, const wxString &title, const wxString& msg, bool is_marked_msg/* = false*/, long style/* = wxOK | wxICON_INFORMATION*/)
    : MsgDialog(parent, wxString::Format(_L("%s information"), SLIC3R_APP_FULL_NAME), title, style)
	, msg(msg)
{
    add_msg_content(this, content_sizer, msg, false, is_marked_msg);
    finalize();
}

wxString get_wraped_wxString(const wxString& in, size_t line_len /*=80*/)
{
    wxString out;

    for (size_t i = 0; i < in.size();) {
        // Overwrite the character (space or newline) starting at ibreak?
        bool   overwrite = false;
        // UTF8 representation of wxString.
        // Where to break the line, index of character at the start of a UTF-8 sequence.
        size_t ibreak    = size_t(-1);
        // Overwrite the character at ibreak (it is a whitespace) or not?
        size_t j = i;
        for (size_t cnt = 0; j < in.size();) {
            if (bool newline = in[j] == '\n'; in[j] == ' ' || in[j] == '\t' || newline) {
                // Overwrite the whitespace.
                ibreak    = j ++;
                overwrite = true;
                if (newline)
                    break;
            } else if (in[j] == '/'
#ifdef _WIN32
                 || in[j] == '\\'
#endif // _WIN32
                 ) {
                // Insert after the slash.
                ibreak    = ++ j;
                overwrite = false;
            } else
                j += get_utf8_sequence_length(in.c_str() + j, in.size() - j);
            if (++ cnt == line_len) {
                if (ibreak == size_t(-1)) {
                    ibreak    = j;
                    overwrite = false;
                }
                break;
            }
        }
        if (j == in.size()) {
            out.append(in.begin() + i, in.end());
            break;
        }
        assert(ibreak != size_t(-1));
        out.append(in.begin() + i, in.begin() + ibreak);
        out.append('\n');
        i = ibreak;
        if (overwrite)
            ++ i;
    }

    return out;
}

// InfoDialog
DownloadDialog::DownloadDialog(wxWindow *parent, const wxString &msg, const wxString &title, bool is_marked_msg /* = false*/, long style /* = wxOK | wxICON_INFORMATION*/)
    : MsgDialog(parent, title, msg, style, wxNullBitmap, false), msg(msg)
{
    set_message_icon(style);
    add_msg_content(this, content_sizer, msg, false, is_marked_msg);
    add_button(wxID_YES, false, _L("Download"));
    add_button(wxID_CANCEL, true, _L("Skip"));
    
    finalize();
}


void DownloadDialog::SetExtendedMessage(const wxString &extendedMessage) 
{
    content_sizer->Clear(true);
    add_msg_content(this, content_sizer, msg + "\n" + extendedMessage);
    Layout();
    Fit();
}

DeleteConfirmDialog::DeleteConfirmDialog(wxWindow* parent, const wxString& title, const wxString& message)
    : MsgDialog(parent, title, wxEmptyString, wxICON_WARNING)
{
    add_msg_content(this, content_sizer, message);
    add_button(wxID_CANCEL, true, _L("Cancel"));
    auto* remove = add_button(wxID_DELETE, false, _L("Delete"));
    // The preset editor expects wxID_OK only for explicit deletion.
    remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    finalize();
}

Newer3mfVersionDialog::Newer3mfVersionDialog(wxWindow *parent, const Semver *file_version, const Semver *cloud_version, wxString new_keys)
    : DPIDialog(parent ? parent : nullptr, wxID_ANY, wxString(SLIC3R_APP_FULL_NAME " - ") + _L("Newer 3mf version"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    , m_file_version(file_version)
    , m_cloud_version(cloud_version)
    , m_new_keys(new_keys)
{
    this->SetBackgroundColour(*wxWHITE);
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    wxBoxSizer *main_sizer = new wxBoxSizer(wxVERTICAL);
    // top line
    auto m_line_top = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
    m_line_top->SetBackgroundColour(wxColour(0xA6, 0xa9, 0xAA));
    main_sizer->Add(m_line_top, 0, wxEXPAND, 0);
    main_sizer->Add(0, 0, 0, wxTOP, FromDIP(5));

    wxBoxSizer *    content_sizer = new wxBoxSizer(wxHORIZONTAL);
    wxStaticBitmap *info_bitmap   = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("info", nullptr, 60), wxDefaultPosition, wxSize(FromDIP(70), FromDIP(70)), 0);
    wxBoxSizer *    msg_sizer     = get_msg_sizer();
    content_sizer->Add(info_bitmap, 0, wxEXPAND | wxALL, FromDIP(5));
    content_sizer->Add(msg_sizer, 0, wxEXPAND | wxALL, FromDIP(5));
    main_sizer->Add(content_sizer, 0, wxEXPAND | wxALL, FromDIP(5));
    main_sizer->Add(get_btn_sizer(), 0, wxEXPAND | wxALL, FromDIP(5));

    this->SetSizer(main_sizer);
    Layout();
    Fit();
    wxGetApp().UpdateDlgDarkUI(this);
}

wxBoxSizer *Newer3mfVersionDialog::get_msg_sizer()
{
    wxBoxSizer *vertical_sizer     = new wxBoxSizer(wxVERTICAL);
    bool        file_version_newer = (*m_file_version) > (*m_cloud_version);
    wxStaticText *text1;
    wxBoxSizer *     horizontal_sizer = new wxBoxSizer(wxHORIZONTAL);
    wxString    msg_str;
    if (file_version_newer) { 
        text1 = new wxStaticText(this, wxID_ANY, _L("The 3mf file version is in Beta and it is newer than the current CrealityPrint  version."));
        wxStaticText *   text2       = new wxStaticText(this, wxID_ANY, _L("If you would like to try Creality Print Beta, you may click to"));
        wxHyperlinkCtrl *github_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Download Beta Version"), "https://github.com/bambulab/BambuStudio/releases");
        horizontal_sizer->Add(text2, 0, wxEXPAND, 0);
        horizontal_sizer->Add(github_link, 0, wxEXPAND | wxLEFT, 5);
        
    } else {
        text1 = new wxStaticText(this, wxID_ANY, _L("The 3mf file version is newer than the current Creality Print version."));
        wxStaticText *text2 = new wxStaticText(this, wxID_ANY, _L("Update your Creality Print could enable all functionality in the 3mf file."));
        horizontal_sizer->Add(text2, 0, wxEXPAND, 0);
    }
    Semver        app_version = *(Semver::parse(SLIC3R_VERSION));
    wxStaticText *cur_version = new wxStaticText(this, wxID_ANY, _L("Current Version: ") + app_version.to_string());

    vertical_sizer->Add(text1, 0, wxEXPAND | wxTOP, FromDIP(5));
    vertical_sizer->Add(horizontal_sizer, 0, wxEXPAND | wxTOP, FromDIP(5));
    vertical_sizer->Add(cur_version, 0, wxEXPAND | wxTOP, FromDIP(5));
    if (!file_version_newer) {
        wxStaticText *latest_version = new wxStaticText(this, wxID_ANY, _L("Latest Version: ") + m_cloud_version->to_string());
        vertical_sizer->Add(latest_version, 0, wxEXPAND | wxTOP, FromDIP(5));
    }

    wxStaticText *unrecognized_keys = new wxStaticText(this, wxID_ANY, m_new_keys);
    vertical_sizer->Add(unrecognized_keys, 0, wxEXPAND | wxTOP, FromDIP(10));

    return vertical_sizer;
}

wxBoxSizer *Newer3mfVersionDialog::get_btn_sizer()
{
    wxBoxSizer *horizontal_sizer = new wxBoxSizer(wxHORIZONTAL);
    horizontal_sizer->Add(0, 0, 1, wxEXPAND, 0);
    StateColor btn_bg_grey(
        std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed),
        std::pair<wxColour, int>(wxColour(150, 150, 155), StateColor::Hovered),
        std::pair<wxColour, int>(wxColour(255, 255, 255), StateColor::Normal)
    );
    StateColor btn_bg_white(std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed), std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Hovered),
                            std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    bool       file_version_newer = (*m_file_version) > (*m_cloud_version);
    if (!file_version_newer) {
        m_update_btn = new Button(this, _L("Update"));
        m_update_btn->SetBackgroundColor(btn_bg_grey);
        m_update_btn->SetBorderColor(*wxWHITE);
        m_update_btn->SetTextColor(wxColour(0xFFFFFE));
        m_update_btn->SetFont(Label::Body_12);
        m_update_btn->SetSize(wxSize(FromDIP(58), FromDIP(24)));
        m_update_btn->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
        m_update_btn->SetCornerRadius(FromDIP(12));
        horizontal_sizer->Add(m_update_btn, 0, wxRIGHT, FromDIP(10));

        m_update_btn->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
            EndModal(wxID_OK);
            if (wxGetApp().app_config->has("app", "cloud_software_url")) {
                std::string download_url = wxGetApp().app_config->get("app", "cloud_software_url");
                wxLaunchDefaultBrowser(download_url);
            } else {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "Bambu Studio conf has no cloud_software_url and file_version: " << m_file_version->to_string()
                                        << " and cloud_version: " << m_cloud_version->to_string();
            }
        });
    }
    
    if (!file_version_newer) {
        m_later_btn = new Button(this, _L("Not for now"));
        m_later_btn->SetBackgroundColor(btn_bg_white);
        m_later_btn->SetBorderColor(wxColour(38, 46, 48));
    } else {
        m_later_btn = new Button(this, _L("OK"));
        m_later_btn->SetBackgroundColor(btn_bg_grey);
        m_later_btn->SetBorderColor(*wxWHITE);
        m_later_btn->SetTextColor(wxColour(0xFFFFFE));
    }
    m_later_btn->SetFont(Label::Body_12);
    m_later_btn->SetSize(wxSize(FromDIP(58), FromDIP(24)));
    m_later_btn->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
    m_later_btn->SetCornerRadius(FromDIP(12));
    horizontal_sizer->Add(m_later_btn, 0, wxRIGHT, FromDIP(10));
    m_later_btn->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        EndModal(wxID_OK);
    });
    return horizontal_sizer;
}

AutoMappingLoginMsgDialog::AutoMappingLoginMsgDialog(wxWindow*       parent,
                                                     const wxString& message,
                                                     const wxString& caption /* = wxEmptyString*/,
                                                     long            style /* = wxOK*/)
    : MsgDialog(parent, caption.IsEmpty() ? wxString::Format(_L("%s info"), SLIC3R_APP_FULL_NAME) : caption, wxEmptyString, style, wxNullBitmap, false)
{
    apply_style(style);
    add_msg_content(this, content_sizer, message);
    finalize();
}

void AutoMappingLoginMsgDialog::apply_style(long style) {
    if (style & wxOK) add_button(wxID_OK, true, _L("OK"));
    if (style & wxCANCEL) add_button(wxID_CANCEL, false, _L("Cancel"));
    if (style & wxYES) add_button(wxID_YES, true, _L("Login"));

    set_message_icon(style);
}

} // namespace GUI

} // namespace Slic3r
