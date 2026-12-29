#include "Preferences.hpp"
#include "print_manage/Device/LanPrinterProxy.hpp"
#include "OptionsGroup.hpp"
#include "GUI_App.hpp"
#include "simple/MCPChatPanel.hpp"
#include "GLCanvas3D.hpp"
#include "GpuSurfacePaint/Policy/Acceleration.hpp"
#include "GpuSurfacePaint/Policy/PaintPrewarm.hpp"
#ifdef __APPLE__
#include "GpuSurfacePaint/Policy/MacPaintSupport.hpp"
#include "../Utils/TestHelper.hpp"
#elif defined(__WXMSW__)
#include "GpuSurfacePaint/Policy/WindowsPaintSupport.hpp"
#endif
#include "slic3r/GUI/WebViewDialog.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "libslic3r/AppConfig.hpp"
#include <string>
#include <algorithm>
#include <wx/event.h>
#include <wx/dcclient.h>
#include <wx/gdicmn.h>
#include <wx/hyperlink.h>
#include <wx/language.h>
#include <wx/colour.h>
#include <wx/window.h>
#include <wx/wupdlock.h>
#include <wx/wrapsizer.h>
#include <wx/statbmp.h>
#include <wx/notebook.h>
#ifdef __WXMSW__
#include <wx/eventfilter.h>
#include <wx/popupwin.h>
#include <wx/msw/wrapwin.h>
#endif
#include "Notebook.hpp"
#include "wxExtensions.hpp"
#include "OG_CustomCtrl.hpp"
#include "wx/graphics.h"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/RadioBox.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/TextDisplay.hpp"
#include "WebModelLibraryView.hpp"
#include <wx/listimpl.cpp>
#include <map>
#include <wx/string.h>
#include "slic3r/GUI//Widgets/AMSControl.hpp"
#include "AnalyticsDataUploadManager.hpp"

#ifdef __WINDOWS__
#ifdef _MSW_DARK_MODE
#include "dark_mode.hpp"
#endif // _MSW_DARK_MODE
#endif //__WINDOWS__
#include "print_manage/AppMgr.hpp"
#include "libslic3r/common_header/common_header.h"
#include "buildinfo.h"
#ifdef __linux__
#include <algorithm>
#include <wx/display.h>
#include <wx/settings.h>
#include <wx/stattext.h>
#endif
namespace Slic3r { namespace GUI {

WX_DEFINE_LIST(RadioSelectorList);
wxDEFINE_EVENT(EVT_PREFERENCES_SELECT_TAB, wxCommandEvent);


class PreferencesScrolledWindow final : public SettingsScrolledWindow
#ifdef __WXMSW__
    , private wxEventFilter
#endif
{
public:
    PreferencesScrolledWindow(wxWindow* parent, const wxSize& size, long style)
        : SettingsScrolledWindow(parent, wxID_ANY, wxDefaultPosition, size, style)
    {
#ifdef __WXMSW__
        SetScrollRate(0, 1);
        Bind(wxEVT_MOUSEWHEEL, &PreferencesScrolledWindow::OnWheel, this);
        wxEvtHandler::AddFilter(this);
#else
        SetScrollRate(5, 5);
#endif
    }

    bool ShouldScrollToChildOnFocus(wxWindow*) override { return false; }

#ifdef __WXMSW__
    ~PreferencesScrolledWindow() override { wxEvtHandler::RemoveFilter(this); }

    void AttachPreferencesScrollbar(wxWindow* bar)
    {
        AttachScrollbar(bar, 1, true, ScrollBackground::Solid);
        bar->Bind(wxEVT_MOUSEWHEEL, &PreferencesScrolledWindow::OnWheel, this);
    }

private:
    void OnWheel(wxMouseEvent& event)
    {
        if (!HandlePixelScrollWheel(event))
            event.Skip();
    }

    int FilterEvent(wxEvent& event) override
    {
        if (event.GetEventType() != wxEVT_MOUSEWHEEL || !IsShownOnScreen())
            return Event_Skip;
        auto* source = dynamic_cast<wxWindow*>(event.GetEventObject());
        if (!source || source == this)
            return Event_Skip;

        // Native controls can consume wheel events before they reach the viewport.
        // Open drop-downs handle their own scrolling.
        auto* parent = source;
        while (parent && parent != this) {
            if (parent->IsTopLevel() || dynamic_cast<wxPopupWindow*>(parent))
                return Event_Skip;
            parent = parent->GetParent();
        }
        auto& wheel = static_cast<wxMouseEvent&>(event);
        if (parent != this || !GetClientRect().Contains(ScreenToClient(source->ClientToScreen(wheel.GetPosition()))))
            return Event_Skip;
        if (wheel.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || wheel.ShiftDown())
            return Event_Skip;
        return HandlePixelScrollWheel(wheel) ? Event_Processed : Event_Skip;
    }
#endif
};
#ifdef __linux__
// GTK grows fonts with GDK_DPI_SCALE but FromDIP() does not, so fixed-width titles
// cut their text (GitHub #440). Widening each label on its own is not enough either:
// rows are independent horizontal sizers, so per-row label widths leave the control
// columns misaligned. Fix both at once: collect every Body_13 row label across the
// dialog and set ALL of them to the same width = the widest natural text extent.
// Labels never truncate and every control column starts at the same x, at any DPI
// scale. Section titles use the bold Head_13 font and are not touched; Windows and
// macOS are unchanged. Labels that are capped with an explicit max width and
// ellipsized (e.g. the Clear-my-choice rows, 340 DIP) are handled too: at GDK
// scales their text needs more than the cap, so their min/max are set to the
// natural text extent (uncapped).
static void collect_body13_row_labels(wxWindow* root, std::vector<wxStaticText*>& labels,
                                      std::vector<wxStaticText*>& capped, int& max_w)
{
    for (wxWindow* child : root->GetChildren()) {
        if (auto* text = dynamic_cast<wxStaticText*>(child)) {
            const wxString label = text->GetLabel();
            const int      need_w = text->GetTextExtent(label).x + text->FromDIP(4);
            if (!text->HasFlag(wxST_ELLIPSIZE_MASK) && text->GetMaxSize().x == wxDefaultCoord
                && !label.Contains('\n') && text->GetFont() == Label::Body_13) {
                if (need_w > max_w)
                    max_w = need_w;
                labels.push_back(text);
            } else if (text->HasFlag(wxST_ELLIPSIZE_END) && text->GetMaxSize().x != wxDefaultCoord
                       && !label.Contains('\n') && text->GetFont() == Label::Body_13) {
                if (need_w > max_w)
                    max_w = need_w;
                capped.push_back(text);
            }
        }
        collect_body13_row_labels(child, labels, capped, max_w);
    }
}

static void sync_row_label_widths(wxWindow* root)
{
    std::vector<wxStaticText*> labels;
    std::vector<wxStaticText*> capped;
    int max_w = 0;
    collect_body13_row_labels(root, labels, capped, max_w);
    for (wxStaticText* text : labels) {
        const int keep_y = std::max(text->GetMinSize().y, text->GetTextExtent(text->GetLabel()).y);
        text->SetMinSize(wxSize(max_w, keep_y));
    }
    for (wxStaticText* text : capped) {
        text->SetMinSize(wxSize(max_w, -1));
        text->SetMaxSize(wxSize(max_w, -1));
    }
}
#endif

wxBoxSizer *PreferencesDialog::create_item_title(wxString title, wxWindow *parent, wxString tooltip)
{
    wxBoxSizer *m_sizer_title = new wxBoxSizer(wxHORIZONTAL);

    auto m_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    m_title->SetForegroundColour(DESIGN_GRAY800_COLOR);
    m_title->SetFont(::Label::Head_13);
    m_title->Wrap(-1);
    //m_title->SetToolTip(tooltip);

    auto m_line = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
    m_line->SetName("preferences.divider");
    m_line->SetBackgroundColour(DESIGN_GRAY400_COLOR);

    m_sizer_title->Add(m_title, 0, wxALIGN_CENTER | wxALL, 3);
    m_sizer_title->Add(0, 0, 0,  wxLEFT, 9);
    //m_sizer_title->Add(m_line, 0, wxEXPAND, 0);
    wxBoxSizer *sizer_line = new wxBoxSizer(wxVERTICAL);
    sizer_line->Add( m_line, 0, wxEXPAND, 0 );
    m_sizer_title->Add( sizer_line, 1, wxALIGN_CENTER, 0 );
    //m_sizer_title->Add( 0, 0, 0, wxEXPAND|wxLEFT, 80 );

    return m_sizer_title;
}

wxBoxSizer *PreferencesDialog::create_item_combobox(wxString title, wxWindow *parent, wxString tooltip, std::string param,
                                                    const std::vector<wxString>& label_list,
                                                    const std::vector<std::string>& value_list,
                                                    std::function<void(int)> callback)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMMON_INPUT_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);

    for (const wxString& label : label_list)
        combobox->Append(label);

    const std::string current_value = app_config->get(param);
    int selection = 0;
    if (!current_value.empty()) {
        if (value_list.empty()) {
            selection = atoi(current_value.c_str());
        } else {
            auto it = std::find(value_list.begin(), value_list.end(), current_value);
            if (it != value_list.end())
                selection = static_cast<int>(std::distance(value_list.begin(), it));
        }
    }
    if (!label_list.empty())
        combobox->SetSelection(std::clamp(selection, 0, static_cast<int>(label_list.size()) - 1));

    m_sizer_combox->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    //// save config
    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, value_list, callback](wxCommandEvent &e) {
        const int selection = e.GetSelection();
        if (!value_list.empty() && selection >= 0 && selection < static_cast<int>(value_list.size()))
            app_config->set(param, value_list[selection]);
        else
            app_config->set(param, std::to_string(selection));
        app_config->save();
        if (callback)
            callback(selection);
        this->notify_preferences_changed();
        e.Skip();
    });
    return m_sizer_combox;
}

// Labels may be much wider than the original row, especially in translation.
static void set_restart_label(wxStaticText* label, const wxString& title, int width_dip)
{
    wxClientDC dc(label);
    dc.SetFont(label->GetFont());
    wxString wrapped;
    const auto extent = ::Label::split_lines(dc, label->FromDIP(width_dip),
                                              format_wxstr(_L("%1% (effective after restart)"), title), wrapped);
    label->SetLabelText(wrapped);
    label->SetMinSize(extent + label->FromDIP(wxSize(5, 2)));
}

void PreferencesDialog::EndModal(int retCode)
{
    // The nested confirmation must finish before wxDialog hides Preferences.
    wxRecursionGuard guard(m_ending_modal);
    if (guard.IsInside())
        return;

    std::map<std::string, std::string> changes;
    wxString items;
    for (const auto& option : m_restart_options) {
        const auto value = option.read();
        if (value != option.initial) {
            changes.emplace(option.key, value);
            items += L"\u2022 " + option.title + "\n";
        }
    }

    if (!changes.empty() && IsShown() && !IsBeingDeleted() && wxGetApp().can_recreate_gui()) {
        const wxString message = _L("The following settings have changed and require a restart to take effect:") +
                                 "\n\n" + items + "\n" + _L("Restart Creality Print now?");
        StyledConfirmDialog confirm(this, _L("Restart application"), message,
                                    wxICON_QUESTION | wxYES | wxCANCEL | wxCANCEL_DEFAULT,
                                    false, wxEmptyString, wxEmptyString, StyledConfirmDialog::Presentation::Restart);
        if (confirm.ShowModal() == wxID_YES)
            m_confirmed_restart_preferences = std::move(changes);
    }

    StyledDialog::EndModal(retCode);
}

wxBoxSizer *PreferencesDialog::create_item_language_combobox(
    wxString title, wxWindow *parent, wxString tooltip, int padding_left, std::string param, std::vector<const wxLanguageInfo *> vlist)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
#ifdef __linux__
    // GTK aligns all single-line titles in sync_row_label_widths() after layout.
    set_restart_label(combo_title, title, -1);
    const int gap = FromDIP(LAYOUT_COMMON_INTERVAL);
#else
    set_restart_label(combo_title, title, 180);
    const int gap = std::max(0, DESIGN_TITLE_SIZE.x + FromDIP(LAYOUT_COMMON_INTERVAL) - combo_title->GetMinSize().x);
#endif
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);


    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMMON_INPUT_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);
    const auto language = app_config->get(param);
    for (size_t i = 0; i < vlist.size(); ++i) {
        auto language_name = vlist[i]->Description;

        if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CHINESE_SIMPLIFIED)) {
            language_name = wxString::FromUTF8("\xe4\xb8\xad\xe6\x96\x87\x28\xe7\xae\x80\xe4\xbd\x93\x29");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CHINESE_TAIWAN)) {
            language_name = wxString::FromUTF8("\xe4\xb8\xad\xe6\x96\x87\x28\xe7\xb9\x81\xe4\xbd\x93\x29");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_SPANISH)) {
            language_name = wxString::FromUTF8("\x45\x73\x70\x61\xc3\xb1\x6f\x6c");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_GERMAN)) {
            language_name = wxString::FromUTF8("Deutsch");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CZECH)) {
            language_name = wxString::FromUTF8("Czech");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_SWEDISH)) {
            language_name = wxString::FromUTF8("\x53\x76\x65\x6e\x73\x6b\x61"); //Svenska
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_DUTCH)) {
            language_name = wxString::FromUTF8("Nederlands");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_FRENCH)) {
            language_name = wxString::FromUTF8("\x46\x72\x61\x6E\xC3\xA7\x61\x69\x73");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_HUNGARIAN)) {
            language_name = wxString::FromUTF8("Magyar");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_JAPANESE)) {
            language_name = wxString::FromUTF8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_ITALIAN)) {
            language_name = wxString::FromUTF8("\x69\x74\x61\x6c\x69\x61\x6e\x6f");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_KOREAN)) {
            language_name = wxString::FromUTF8("\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_RUSSIAN)) {
            language_name = wxString::FromUTF8("\xd0\xa0\xd1\x83\xd1\x81\xd1\x81\xd0\xba\xd0\xb8\xd0\xb9");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_UKRAINIAN)) {
            language_name = wxString::FromUTF8("Ukrainian");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_TURKISH)) {
            language_name = wxString::FromUTF8("Turkish");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_POLISH)) {
            language_name = wxString::FromUTF8("Polski");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CATALAN)) {
            language_name = wxString::FromUTF8("Catalan");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_PORTUGUESE_BRAZILIAN)) {
            language_name = wxString::FromUTF8("Português (Brasil)");
        }
        else if (vlist[i]->Language == wxLANGUAGE_VIETNAMESE) {
            language_name = wxString::FromUTF8("Ti\xe1\xba\xbfng Vi\xe1\xbb\x87t");
        }
        else if (vlist[i]->Language == wxLANGUAGE_INDONESIAN) {
            language_name = wxString::FromUTF8("Bahasa Indonesia");
        }
        else if (vlist[i]->Language == wxLANGUAGE_THAI) {
            language_name = wxString::FromUTF8("\xe0\xb9\x84\xe0\xb8\x97\xe0\xb8\xa2");
        }

        combobox->Append(language_name);
    }
    const auto find_language = [&vlist](const std::string& code) -> int {
        const auto locale = wxString::FromUTF8(code);
        for (size_t i = 0; i < vlist.size(); ++i)
            if (vlist[i]->CanonicalName == locale)
                return static_cast<int>(i);
        if (code.size() >= 2) {
            for (size_t i = 0; i < vlist.size(); ++i)
                if (vlist[i]->CanonicalName.StartsWith(locale.Left(2)))
                    return static_cast<int>(i);
        }
        return wxNOT_FOUND;
    };
    const auto canonical = [vlist](int index) -> std::string {
        return index >= 0 && static_cast<size_t>(index) < vlist.size()
            ? std::string(vlist[index]->CanonicalName.ToUTF8().data()) : std::string();
    };
    const int initial_selection = find_language(language);
    combobox->SetSelection(initial_selection);
    auto read = [combobox, canonical, language]() {
        const auto code = canonical(combobox->GetSelection());
        return code.empty() ? language : code;
    };
    m_restart_options.push_back({param, title, read(), read});

    combobox->Bind(wxEVT_COMBOBOX, [this, combobox, initial_selection](wxCommandEvent& event) {
        const int selected = event.GetSelection();
        if (selected == wxNOT_FOUND || selected == initial_selection)
            return;

        // The dropdown sends its selection before dismissing. Once it closes,
        // use the normal confirmation so all pending changes share one restart.
        CallAfter([this, combobox, selected] {
            if (IsModal() && IsShown() && !m_ending_modal && combobox->GetSelection() == selected)
                Close();
        });
    });

    m_sizer_combox->AddSpacer(gap);
    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);
    return m_sizer_combox;
}

wxBoxSizer *PreferencesDialog::create_item_region_combobox(wxString title, wxWindow *parent, wxString tooltip, std::vector<wxString> vlist)
{
    std::vector<wxString> local_regions = {"Asia-Pacific", "China", "Europe", "North America", "Others"};

    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMMON_INPUT_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);

    m_sizer_combox->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    std::vector<wxString>::iterator iter;
    for (iter = vlist.begin(); iter != vlist.end(); iter++) { combobox->Append(*iter); }

    AppConfig * config       = GUI::wxGetApp().app_config;

    int         current_region = 0;
    if (!config->get("region").empty()) {
        std::string country_code = config->get("region");
        for (auto i = 0; i < vlist.size(); i++) {
            if (local_regions[i].ToStdString() == country_code) {
                combobox->SetSelection(i);
                current_region = i;
            }
        }
    }

    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, combobox, current_region, local_regions](wxCommandEvent &e) {
        auto region_index = e.GetSelection();
        auto region       = local_regions[region_index];

        /*auto area   = "";
        if (region == "CHN" || region == "China")
            area = "CN";
        else if (region == "USA")
            area = "US";
        else if (region == "Asia-Pacific")
            area = "Others";
        else if (region == "Europe")
            area = "US";
        else if (region == "North America")
            area = "US";
        else
            area = "Others";*/
        combobox->SetSelection(region_index);
        NetworkAgent* agent = wxGetApp().getAgent();
        AppConfig* config = GUI::wxGetApp().app_config;
        if (agent) {
            MessageDialog msg_wingow(this, _L("Changing the region will log out your account.\n") + "\n" + _L("Do you want to continue?"), L("Region selection"),
                                     wxICON_QUESTION | wxOK | wxCANCEL);
            if (msg_wingow.ShowModal() == wxID_CANCEL) {
                combobox->SetSelection(current_region);
                return;
            } else {
                wxGetApp().request_user_logout();
                config->set("region", region.ToStdString());
                auto area = config->get_country_code();
                if (agent) {
                    agent->set_country_code(area);
                }
                EndModal(wxID_CANCEL);
            }
        } else {
            config->set("region", region.ToStdString());
        }

        wxGetApp().update_publish_status();

        // The printer catalogue is region specific: refetch machineList.json for the new
        // region and refresh the cached machine list, otherwise the add-printer tree keeps
        // the previous region's series until the next restart.
        wxGetApp().refresh_machine_list_for_region();
        NotifyAIChatRegionChanged();

        #ifdef __APPLE__
            this->notify_preferences_changed();
        #else
            wxGetApp().reload_homepage();
            wxGetApp().reload_region_sensitive_views();
        #endif
        CallAfter([this,region] {
            wxGetApp().send_app_message("region|" + region.ToStdString(),true);
         });
        
        e.Skip();
    });

    return m_sizer_combox;
}

wxBoxSizer *PreferencesDialog::create_item_loglevel_combobox(wxString title, wxWindow *parent, wxString tooltip, std::vector<wxString> vlist)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto                            combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);

    std::vector<wxString>::iterator iter;
    for (iter = vlist.begin(); iter != vlist.end(); iter++) { combobox->Append(*iter); }

    auto severity_level = app_config->get("log_severity_level");
    if (!severity_level.empty()) { combobox->SetValue(severity_level); }

    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    //// save config
    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &e) {
        auto level = Slic3r::get_string_logging_level(e.GetSelection());
        Slic3r::set_logging_level(Slic3r::level_string_to_boost(level));
        app_config->set("log_severity_level",level);
        e.Skip();
     });
    return m_sizer_combox;
}


wxBoxSizer *PreferencesDialog::create_item_multiple_combobox(
    wxString title, wxWindow *parent, wxString tooltip, int padding_left, std::string param, std::vector<wxString> vlista, std::vector<wxString> vlistb)
{
    std::vector<wxString> params;
    Split(app_config->get(param), "/", params);

    std::vector<wxString>::iterator iter;

   wxBoxSizer *m_sizer_tcombox= new wxBoxSizer(wxHORIZONTAL);
   m_sizer_tcombox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

   auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
   combo_title->SetToolTip(tooltip);
   combo_title->Wrap(-1);
   combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
   combo_title->SetFont(::Label::Body_13);
   m_sizer_tcombox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

   auto combobox_left = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
   combobox_left->SetFont(::Label::Body_13);


   for (iter = vlista.begin(); iter != vlista.end(); iter++) { combobox_left->Append(*iter); }
   combobox_left->SetValue(std::string(params[0].mb_str()));
   m_sizer_tcombox->Add(combobox_left, 0, wxALIGN_CENTER, 0);

   auto combo_title_add = new wxStaticText(parent, wxID_ANY, wxT("+"), wxDefaultPosition, wxDefaultSize, 0);
   combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
   combo_title->SetFont(::Label::Body_13);
   combo_title_add->Wrap(-1);
   m_sizer_tcombox->Add(combo_title_add, 0, wxALIGN_CENTER | wxALL, 3);

   auto combobox_right = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
   combobox_right->SetFont(::Label::Body_13);

   for (iter = vlistb.begin(); iter != vlistb.end(); iter++) { combobox_right->Append(*iter); }
   combobox_right->SetValue(std::string(params[1].mb_str()));
   m_sizer_tcombox->Add(combobox_right, 0, wxALIGN_CENTER, 0);

    // save config
    combobox_left->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, combobox_right](wxCommandEvent &e) {
        auto config = e.GetString() + wxString("/") + combobox_right->GetValue();
        app_config->set(param, std::string(config.mb_str()));
        e.Skip();
    });

    combobox_right->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, combobox_left](wxCommandEvent &e) {
        auto config = combobox_left->GetValue() + wxString("/") + e.GetString();
        app_config->set(param, std::string(config.mb_str()));
        e.Skip();
    });

    return m_sizer_tcombox;
}

wxBoxSizer *PreferencesDialog::create_item_input(wxString title, wxString title2, wxWindow *parent, wxString tooltip, std::string param, std::function<void(wxString)> onchange)
{
    wxBoxSizer *sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto        input_title   = new wxStaticText(parent, wxID_ANY, title);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto       input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);

    auto second_title = new wxStaticText(parent, wxID_ANY, title2, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    sizer_input->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this, param, input, onchange](wxCommandEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        app_config->set(param, std::string(value.mb_str()));
        app_config->save();
        onchange(value);
        e.Skip();
    });

    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, param, input, onchange](wxFocusEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        app_config->set(param, std::string(value.mb_str()));
        onchange(value);
        e.Skip();
    });

    return sizer_input;
}

wxBoxSizer *PreferencesDialog::create_item_backup_input(wxString title, wxWindow *parent, wxString tooltip, std::string param)
{
    wxBoxSizer *m_sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto input_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);


    auto second_title = new wxStaticText(parent, wxID_ANY, _L("Second"), wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    m_sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    m_sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    m_sizer_input->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);


    input->GetTextCtrl()->Bind(wxEVT_COMMAND_TEXT_UPDATED, [this, param, input](wxCommandEvent &e) {
        m_backup_interval_time = input->GetTextCtrl()->GetValue();
        e.Skip();
    });

    std::function<void()> backup_interval = [this, param, input]() {
        m_backup_interval_time = input->GetTextCtrl()->GetValue();
        app_config->set("backup_interval", std::string(m_backup_interval_time.mb_str()));
        app_config->save();
        long backup_interval = 0;
        m_backup_interval_time.ToLong(&backup_interval);
        Slic3r::set_backup_interval(backup_interval);
    };

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [backup_interval](wxCommandEvent &e) {
        backup_interval();
        e.Skip();
    });

     input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [backup_interval](wxFocusEvent &e) {
        backup_interval();
        e.Skip();
    });

    if (app_config->get("backup_switch") == "true") {
        input->Enable(true);
        input->Refresh();
    } else {
        input->Enable(false);
        input->Refresh();
    }

    if (param == "backup_interval") { m_backup_interval_textinput = input; }
    return m_sizer_input;
}


wxBoxSizer *PreferencesDialog::create_item_switch(wxString title, wxWindow *parent, wxString tooltip ,std::string param)
{
    wxBoxSizer *m_sizer_switch = new wxBoxSizer(wxHORIZONTAL);
    auto switch_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    switch_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    switch_title->SetFont(::Label::Body_13);
    switch_title->SetToolTip(tooltip);
    switch_title->Wrap(-1);
    auto switchbox = new ::SwitchButton(parent, wxID_ANY);

    /*auto index = app_config->get(param);
    if (!index.empty()) { combobox->SetSelection(atoi(index.c_str())); }*/

    m_sizer_switch->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    m_sizer_switch->Add(switch_title, 0, wxALIGN_CENTER | wxALL, 3);
    m_sizer_switch->Add( 0, 0, 1, wxEXPAND, 0 );
    m_sizer_switch->Add(switchbox, 0, wxALIGN_CENTER, 0);
    m_sizer_switch->Add( 0, 0, 0, wxEXPAND|wxLEFT, 40 );

    //// save config
    switchbox->Bind(wxEVT_TOGGLEBUTTON, [this, param](wxCommandEvent &e) {
        /* app_config->set(param, std::to_string(e.GetSelection()));
         app_config->save();*/
         e.Skip();
    });
    return m_sizer_switch;
}

wxBoxSizer* PreferencesDialog::create_item_arrange_checkbox(wxString title, wxWindow* parent, int padding_left, std::string param)
{
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxSize(FromDIP(200), -1), 0);
    checkbox_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue((app_config->get(param) == "1") ? true : false);
    // m_dark_mode_ckeckbox = checkbox;

    m_sizer_checkbox->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    //// save config
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param](wxCommandEvent& e) {
        app_config->set(param, checkbox->GetValue() ? "1" : "0");
        app_config->save();
//         wxGetApp().Update_dark_mode_flag();
//         //dark mode
// #ifdef _MSW_DARK_MODE
//         wxGetApp().force_colors_update();
//         wxGetApp().update_ui_from_settings();
//         set_dark_mode();
// #endif
//         SimpleEvent evt = SimpleEvent(EVT_GLCANVAS_COLOR_MODE_CHANGED);
//         wxPostEvent(wxGetApp().plater(), evt);
        e.Skip();
        });

    return m_sizer_checkbox;
}


wxBoxSizer* PreferencesDialog::create_item_darkmode_checkbox(wxString title, wxWindow* parent, wxString tooltip, int padding_left, std::string param)
{
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxSize(FromDIP(200), -1), 0);
    checkbox_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    // auto size = checkbox_title->GetTextExtent(title);
    // checkbox_title->SetMinSize(wxSize(size.x + FromDIP(40), -1));
    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue((app_config->get(param) == "1") ? true : false);
    m_dark_mode_ckeckbox = checkbox;

    m_sizer_checkbox->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

#ifdef __linux__
    // Use the shared restart prompt. Applying a theme to a live GTK frame
    // leaves cached panel colours out of sync with its native widgets.
    checkbox->SetValue(wxGetApp().dark_mode());
    auto read = [checkbox]() -> std::string { return checkbox->GetValue() ? "1" : "0"; };
    m_restart_options.push_back({param, title, read(), read});
    set_restart_label(checkbox_title, title, 450);
    checkbox_title->SetMinSize(wxSize(FromDIP(450), checkbox_title->GetMinSize().y));
#else
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param](wxCommandEvent& e) {
        const bool dark = checkbox->GetValue();
        app_config->set(param, dark ? "1" : "0");
        app_config->save();
        wxGetApp().Update_dark_mode_flag();

        SimpleEvent evt = SimpleEvent(EVT_GLCANVAS_COLOR_MODE_CHANGED);
#ifdef _MSW_DARK_MODE
        {
            wxWindowUpdateLocker dlg_lock(this);
            std::unique_ptr<wxWindowUpdateLocker> main_lock;
            if (wxGetApp().mainframe)
                main_lock = std::make_unique<wxWindowUpdateLocker>(wxGetApp().mainframe);

            wxGetApp().force_colors_update();
            wxGetApp().update_ui_from_settings();
            // Update 3D OpenGL canvases and ImGui theme synchronously before thawing
            // so the 3D scene and native UI flip in the same paint pass.
            if (auto* plater = wxGetApp().plater())
                plater->ProcessWindowEvent(evt);
            // Run after update_ui_from_settings() so update_dark_children_ui(mainframe)
            // does not re-invert PreferencesDialog labels back to dark text in dark mode.
            set_dark_mode();
        }
#ifdef __WXMSW__
        if (wxGetApp().mainframe) {
            ::RedrawWindow(wxGetApp().mainframe->GetHandle(), nullptr, nullptr,
                           RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        }
#endif
        RefreshDialogChrome();
#ifdef __WXMSW__
        ::RedrawWindow(GetHandle(), nullptr, nullptr,
                       RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
#endif
#endif
#ifdef CUSTOMIZED
        Slic3r::CxBuildInfo::setDarkMode(dark);
        std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
        SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
#endif
#ifndef _MSW_DARK_MODE
        if (auto* plater = wxGetApp().plater())
            wxPostEvent(plater, evt);
#endif
        CallAfter([dark] {
            wxGetApp().send_app_message(std::string("dark_mode|") + (dark ? "1" : "0"), true);
        });
        e.Skip();
    });
#endif

    checkbox->SetToolTip(tooltip);
    return m_sizer_checkbox;
}

wxBoxSizer* PreferencesDialog::create_item_zoom_to_mouse_checkbox(wxString title, wxWindow* parent, wxString tooltip, int padding_left, std::string param)
{
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxSize(FromDIP(200), -1), 0);
    checkbox_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue((app_config->get(param) == "true") ? true : false);

    m_sizer_checkbox->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    //// save config
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param](wxCommandEvent& e) {
        app_config->set(param, checkbox->GetValue() ? "true" : "false");
        app_config->save();

//#ifdef _MSW_DARK_MODE
//        wxGetApp().force_colors_update();
//        wxGetApp().update_ui_from_settings();
//        set_dark_mode();
//#endif
//        DM::AppMgr::Ins().SystemThemeChanged();
//        SimpleEvent evt = SimpleEvent(EVT_GLCANVAS_COLOR_MODE_CHANGED);
//        wxPostEvent(wxGetApp().plater(), evt);
        e.Skip();
        });

    //checkbox->SetToolTip(tooltip);
    return m_sizer_checkbox;
}

static wxColour paint_hint_colour()
{
    return wxGetApp().dark_mode() ? wxColour("#8AB9F6") : wxColour("#2967A9");
}

static wxColour paint_unavailable_colour()
{
    return wxGetApp().dark_mode() ? wxColour("#F4BB6A") : wxColour("#98530A");
}

static wxBitmap paint_hint_icon(wxWindow* parent, bool unavailable)
{
    // Preserve the icon's antialiased alpha and the current window DPI.
    const wxBitmap source = create_scaled_bitmap(unavailable ? "more_info" : "model_time", parent, 14);
    wxImage image = source.ConvertToImage();
    const wxColour colour = unavailable ? paint_unavailable_colour() : paint_hint_colour();
    image.SetRGB(wxRect(image.GetSize()), colour.Red(), colour.Green(), colour.Blue());
    wxBitmap tinted(image);
    tinted.SetScaleFactor(source.GetScaleFactor());
    return tinted;
}

#if defined(__APPLE__) || defined(__WXMSW__)
struct PaintUnavailableHint {
    wxString summary;
    wxString detail;
};

#ifdef __APPLE__
static MacPaintIssue mac_paint_preference_issue(GLCanvas3D* canvas)
{
    if (Test::enable_test && Test::gpu_paint_preference_issue != MacPaintIssue::None)
        return Test::gpu_paint_preference_issue;
    if (!gpu_paint_environment_allows_acceleration()) return MacPaintIssue::Environment;
    if (!canvas || !canvas->make_current_for_postinit()) return MacPaintIssue::NoContext;
    if (gpu_paint_current_driver_blocked()) return MacPaintIssue::BlockedDriver;
    return paint_compute::metal_preference_issue();
}

static PaintUnavailableHint mac_paint_hint(MacPaintIssue issue)
{
    switch (issue) {
    case MacPaintIssue::SystemVersion:
        return {_L("Requires macOS 15.0 or later"), _L("If your Mac supports it, update macOS and try again.")};
    case MacPaintIssue::BuildSdk:
        return {_L("Update Creality Print to use GPU painting"), _L("This build lacks Metal support for GPU painting.")};
    case MacPaintIssue::Environment:
        return {_L("Disabled by the launch environment"), _L("Check CREALITY_GPU_PAINT and restart Creality Print.")};
    case MacPaintIssue::NoContext:
        return {_L("3D view not ready. Try again shortly."), _L("Return to Prepare, then reopen Preferences.")};
    case MacPaintIssue::NoDevice:
        return {_L("No Metal device available"), _L("GPU painting requires a compatible Metal device and OpenGL 3.2.")};
    case MacPaintIssue::OpenGLVersion:
        return {_L("Requires OpenGL 3.2"), _L("GPU painting requires a compatible Metal device and OpenGL 3.2.")};
    case MacPaintIssue::MissingInterface:
        return {_L("Required graphics features unavailable"), _L("GPU painting requires a compatible Metal device and OpenGL 3.2.")};
    case MacPaintIssue::BlockedDriver:
        return {_L("Incompatible graphics driver"), _L("Check for macOS updates and restart Creality Print.")};
    case MacPaintIssue::ShaderLibrary:
    case MacPaintIssue::ShaderFunction:
    case MacPaintIssue::Pipeline:
    case MacPaintIssue::ClearPipeline:
        return {_L("GPU shader initialization failed"), _L("Check for macOS updates and restart Creality Print.")};
    case MacPaintIssue::CommandQueue:
        return {_L("GPU initialization failed"), _L("Check for macOS updates and restart Creality Print.")};
    case MacPaintIssue::WorkgroupSize:
    case MacPaintIssue::BufferLength:
    case MacPaintIssue::ComputeLimits:
        return {_L("Insufficient GPU compute resources"), {}};
    default:
        return {_L("GPU acceleration unavailable"), {}};
    }
}

#else
static PaintUnavailableHint windows_paint_hint(WindowsPaintIssue issue)
{
    switch (issue) {
    case WindowsPaintIssue::Environment:
        return {_L("Disabled by the launch environment"), _L("Check CREALITY_GPU_PAINT and restart Creality Print.")};
    case WindowsPaintIssue::NoContext:
        return {_L("3D view not ready. Try again shortly."), _L("Return to Prepare, then reopen Preferences.")};
    case WindowsPaintIssue::OpenGLVersion:
        return {_L("Requires OpenGL 4.3"), _L("Update your graphics driver and restart Creality Print.")};
    case WindowsPaintIssue::BlockedDriver:
        return {_L("Incompatible graphics driver"),
                _L("NVIDIA driver 385.69 is incompatible with the Quadro P1000.") + "\n" +
                _L("Update your graphics driver and restart Creality Print.")};
    case WindowsPaintIssue::MissingInterface:
        return {_L("Required graphics features unavailable"), _L("Update your graphics driver and restart Creality Print.")};
    case WindowsPaintIssue::ComputeLimits:
        return {_L("Insufficient GPU compute resources"), {}};
    default:
        return {_L("GPU acceleration unavailable"), {}};
    }
}
#endif

static void add_unavailable_paint_hint(wxWindow* parent, wxBoxSizer* row, const wxString& summary, const wxString& tooltip)
{
    auto* icon = new wxStaticBitmap(parent, wxID_ANY, paint_hint_icon(parent, true));
    icon->SetName("preferences.gpu_paint_info");
    icon->SetToolTip(tooltip);
    auto* text = new wxStaticText(parent, wxID_ANY, summary, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    text->SetName("preferences.gpu_paint_unavailable");
    text->SetFont(::Label::Body_12);
    text->SetForegroundColour(paint_unavailable_colour());
    text->SetToolTip(tooltip);
    // Keep the title and reason on one line, even with long translations.
    text->SetMinSize(wxSize(0, -1));
    row->Add(icon, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, parent->FromDIP(4));
    row->Add(text, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, parent->FromDIP(5));
}
#endif

static wxString pending_paint_hint(Plater& plater, GLCanvas3D& canvas)
{
    if (!plater.is_view3D_shown() || !plater.IsShownOnScreen())
        return _L("Applies on return to Prepare");

    auto& tools = canvas.get_gizmos_manager();
    if (tools.is_paint_gizmo() || tools.get_current_type() == GLGizmosManager::SimplePaint)
        return _L("Applies in Prepare after painting");
    if (tools.get_current_type() != GLGizmosManager::Undefined)
        return _L("Applies after editing");
    return _L("Applies when the current task finishes");
}

void PreferencesDialog::set_dark_mode()
{
#ifdef __WINDOWS__
#ifdef _MSW_DARK_MODE
    wxWindowUpdateLocker no_updates(this);
    wxGetApp().UpdateDlgDarkUI(this);

    const bool dark = wxGetApp().dark_mode();
    const wxColour surface = DialogStyle::Surface();
    const wxColour text_colour = DialogStyle::Text();
    const wxColour muted_colour = dark ? wxColour("#818183") : wxColour("#6B6B6B");
    const wxColour link_colour = dark ? wxColour("#4287FF") : wxColour("#387DFF");

    SetBackgroundColour(surface);
    m_scrolledWindow->SetBackgroundColour(surface);
    if (m_scrollbar) {
        m_scrollbar->SetBackgroundColour(surface);
        m_scrollbar->Refresh(false);
    }

    auto refresh_subtree = [&](auto&& self, wxWindow* win) -> void {
        if (!win)
            return;
        if (auto* text = dynamic_cast<wxStaticText*>(win)) {
            text->SetForegroundColour(text->GetName() == "preferences.gpu_paint_pending" ? paint_hint_colour() :
                                      text->GetName() == "preferences.gpu_paint_unavailable" ? paint_unavailable_colour() :
                                      text->GetName() == "preferences.muted_label" ? muted_colour : text_colour);
            text->SetBackgroundColour(surface);
            text->Refresh(false);
        } else if (auto* icon = dynamic_cast<wxStaticBitmap*>(win); icon &&
                   (icon->GetName() == "preferences.gpu_paint_clock" || icon->GetName() == "preferences.gpu_paint_info")) {
            icon->SetBitmap(paint_hint_icon(icon, icon->GetName() == "preferences.gpu_paint_info"));
            icon->SetBackgroundColour(surface);
        } else if (auto* link = dynamic_cast<wxHyperlinkCtrl*>(win)) {
            link->SetBackgroundColour(surface);
            link->SetNormalColour(link_colour);
            link->SetHoverColour(link_colour);
            link->SetVisitedColour(link_colour);
            link->Refresh(false);
        } else if (dynamic_cast<StyledRadioButton*>(win)) {
            win->SetForegroundColour(text_colour);
            win->SetBackgroundColour(surface);
            win->Refresh(false);
        } else if (win->GetName() == "preferences.surface_panel") {
            win->SetBackgroundColour(surface);
            win->Refresh(false);
        }
        for (wxWindow* child : win->GetChildren())
            self(self, child);
    };

    for (wxWindow* page : m_scrolledWindow->GetChildren()) {
        page->SetBackgroundColour(surface);
        page->Refresh(false);
        refresh_subtree(refresh_subtree, page);
    }
    RefreshDialogChrome();
#endif
#endif
}

wxBoxSizer *PreferencesDialog::create_item_checkbox(wxString title, wxWindow *parent, wxString tooltip, int padding_left,
                                                    std::string param, bool requires_restart)
{
    wxBoxSizer *m_sizer_checkbox  = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue(app_config->get_bool(param));

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    if (requires_restart) {
        auto read = [checkbox]() -> std::string { return checkbox->GetValue() ? "true" : "false"; };
        m_restart_options.push_back({param, title, read(), read});

        set_restart_label(checkbox_title, title, 450);
        checkbox_title->SetToolTip(tooltip);
        checkbox->SetToolTip(tooltip);
        m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
        return m_sizer_checkbox;
    }

    auto size = checkbox_title->GetTextExtent(title);
    checkbox_title->SetMinSize(wxSize(size.x + FromDIP(5), -1));
    checkbox_title->Wrap(-1);
    wxBoxSizer* paint_mode_hint = nullptr;
#if defined(__APPLE__) || defined(__WXMSW__)
    wxString unavailable_summary;
#endif
    if (param == "enable_gpu_paint") {
        auto* plater = wxGetApp().plater();
        auto* canvas = plater ? plater->get_current_canvas3D() : nullptr;
#ifdef __APPLE__
        const auto issue = paint_prewarm.allows_gpu() ? mac_paint_preference_issue(canvas) : MacPaintIssue::Unknown;
        const bool supported = issue == MacPaintIssue::None;
#else
        GpuPaintAccelerationGate gate;
        const bool allowed = gpu_paint_environment_allows_acceleration();
        const bool context_ready = allowed && paint_prewarm.allows_gpu() && canvas && canvas->make_current_for_postinit();
        const bool supported = context_ready && gate.device_supported();
#endif
        checkbox->SetName("preferences.enable_gpu_paint");
        checkbox->SetValue(supported && app_config->get_bool(param));
        checkbox->Enable(supported);
        // Keep the label enabled: Windows embosses disabled static text instead
        // of using our theme foreground. This gray has a dark-theme mapping.
        if (!checkbox->IsEnabled()) {
            checkbox_title->SetName("preferences.muted_label");
            checkbox_title->SetForegroundColour(wxColour("#6B6B6B"));
        }
        if (!paint_prewarm.allows_gpu()) {
            tooltip = paint_prewarm.state() == PaintPrewarm::State::Failed
                ? _L("GPU painting failed to initialize. CPU painting will be used until you restart the application.")
                : _L("GPU painting is being checked. CPU painting is available.");
#if defined(__APPLE__) || defined(__WXMSW__)
            unavailable_summary = tooltip;
#endif
        }
#if defined(__APPLE__) || defined(__WXMSW__)
        else if (!supported) {
#ifdef __APPLE__
            const auto hint = mac_paint_hint(issue);
#else
            // Query the device independently of the user's saved on/off choice.
            // Never probe GL if the preferences dialog could not bind a context.
            const auto issue = windows_paint_issue(allowed, context_ready ? gate.device_reason() : "no_current_context");
            const auto hint = windows_paint_hint(issue);
#endif
            tooltip = hint.summary + "\n";
            if (!hint.detail.empty()) tooltip += hint.detail + "\n";
            tooltip += _L("You can still paint using the CPU.");
            unavailable_summary = hint.summary;
        }
#else
        else if (!allowed)
            tooltip = _L("GPU-accelerated painting has been disabled by the environment.");
        else if (!supported)
            tooltip = _L("GPU-accelerated painting is unavailable on this system. CPU painting will be used.");
#endif
        else {
            const wxString detail = _L("Setting saved. The new painting mode takes effect in Prepare when editing and other tasks are complete.");
            auto* clock = new wxStaticBitmap(parent, wxID_ANY, paint_hint_icon(parent, false));
            clock->SetName("preferences.gpu_paint_clock");
            clock->SetToolTip(detail);
            auto* hint = new wxStaticText(parent, wxID_ANY, pending_paint_hint(*plater, *canvas));
            hint->SetName("preferences.gpu_paint_pending");
            hint->SetFont(::Label::Body_12);
            hint->SetForegroundColour(paint_hint_colour());
            hint->SetToolTip(detail);

            paint_mode_hint = new wxBoxSizer(wxHORIZONTAL);
            paint_mode_hint->Add(clock, 0, wxALIGN_CENTER_VERTICAL);
            paint_mode_hint->Add(hint, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(5));
            paint_mode_hint->ShowItems(checkbox->GetValue() != gpu_paint_acceleration_enabled());

            // Wrap the clock and text as a unit below the title. The checkbox
            // stays aligned with the first line even for a long translation.
            auto* labels = new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES);
            auto* first_line = new wxBoxSizer(wxHORIZONTAL);
            first_line->SetMinSize(-1, checkbox->GetEffectiveMinSize().y);
            first_line->Add(checkbox_title, 0, wxALIGN_CENTER_VERTICAL);
            labels->Add(first_line, 0, wxALIGN_CENTER_VERTICAL);
            labels->AddSpacer(FromDIP(7)); // Title already includes 5 DIP of trailing space.
            labels->Add(paint_mode_hint, 0, wxALIGN_CENTER_VERTICAL);
            m_sizer_checkbox->GetItem(checkbox)->SetFlag(wxALIGN_TOP);
            m_sizer_checkbox->Add(labels, 1, wxEXPAND | wxLEFT, 3);

            // The nested wrap sizer learns its width during layout. Measure
            // it before the panel's normal size handler computes row heights.
            parent->Bind(wxEVT_SIZE, [parent, hint](wxSizeEvent& event) {
                if (hint->IsShown())
                    parent->Layout();
                event.Skip();
            });
        }
        checkbox_title->SetToolTip(tooltip);
        // Capability only controls availability. Never overwrite a saved user
        // choice because this device (or its current context) is unsupported.
    }

    if (!paint_mode_hint)
        m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);
#if defined(__APPLE__) || defined(__WXMSW__)
    if (!unavailable_summary.empty())
        add_unavailable_paint_hint(parent, m_sizer_checkbox, unavailable_summary, tooltip);
#endif

    if (param == "user_exp") {
        auto* panel = new wxPanel(parent, wxID_ANY);
        panel->SetName("preferences.surface_panel");
        bool     is_dark = Slic3r::GUI::wxGetApp().dark_mode();
        wxColour color   = DialogStyle::Surface();
        wxColour textColor = is_dark ? wxColor("#4287FF") : wxColour("#387DFF");
        panel->SetBackgroundColour(color);

        wxString text = _L("(Content of the collected data)");
        std::string default_url = "https://wiki.creality.com/en/software/6-0/privacy";
        if (wxGetApp().app_config->get("language").find("zh") == 0) {
            default_url = "https://wiki.creality.com/zh/software/6-0/privacy";
        }

        wxHyperlinkCtrl* link = new wxHyperlinkCtrl(panel, wxID_ANY, text, wxString::FromUTF8(default_url.c_str()),
                                                    wxDefaultPosition, wxDefaultSize, wxHL_DEFAULT_STYLE);
        link->SetFont(::Label::Body_13);
        link->SetBackgroundColour(color);
        link->SetNormalColour(textColor);
        link->SetHoverColour(textColor);
        link->SetVisitedColour(textColor);
        link->Bind(wxEVT_HYPERLINK, [=](wxHyperlinkEvent&) {
            std::string url = "https://wiki.creality.com/en/software/6-0/privacy";
            if (wxGetApp().app_config->get("language").find("zh") == 0) {
                 url = "https://wiki.creality.com/zh/software/6-0/privacy";
            }
            wxGetApp().open_browser_with_warning_dialog(url);
        });

        wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
        sizer->Add(link, 0, wxALL, FromDIP(5));
        panel->SetSizer(sizer);

        m_sizer_checkbox->Add(panel, 0, wxALIGN_CENTER | wxALL, 3);
        boost::filesystem::path device_file = boost::filesystem::path(Slic3r::data_dir()) / "privacyInfo.json";
        std::string             version     = std::string(CREALITYPRINT_VERSION);
        boost::nowide::ifstream t(device_file.string());
        std::stringstream       buffer;
        buffer << t.rdbuf();
       try{
        json privacyData = json::parse(buffer);
            if (privacyData.contains("list")) {
                for (auto& v : privacyData["list"]) {
                    if (v["version"] == version) {
                        checkbox->SetValue(v["check"]);
                        break;
                    }
                }
            }
        }catch(std::exception& e){
            
        }
    
    }


     //// save config
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param, paint_mode_hint](wxCommandEvent &e) {
        if (param == "is_factory_mode") {
            // GUI_App switches the mode and refreshes the settings tabs; the app resets it on every start.
            wxGetApp().set_factory_mode(checkbox->GetValue());
            sync_developer_mode_controls();
            e.Skip();
            return;
        }
        if (param == "enable_gpu_paint" && !checkbox->IsEnabled())
            return;
        if (param == "enable_gpu_paint") {
            auto* plater = wxGetApp().plater();
            wxString error;
            if (!plater || !plater->change_gpu_paint_mode(checkbox->GetValue(), this, error)) {
                checkbox->SetValue(app_config->get_bool(param));
                if (!error.empty())
                    MessageDialog(this, error, _L("GPU-accelerated painting"), wxOK | wxICON_WARNING).ShowModal();
                return;
            }
        }
        app_config->set_bool(param, checkbox->GetValue());
        if (param == RemotePrint::LanPrinterProxy::config_key)
            RemotePrint::LanPrinterProxy::bypass.store(checkbox->GetValue());
        app_config->save();
        if (paint_mode_hint) {
            paint_mode_hint->ShowItems(checkbox->GetValue() != gpu_paint_acceleration_enabled());
            checkbox->GetParent()->Layout();
            m_scrolledWindow->Layout();
            m_scrolledWindow->FitInside();
        }

        // if (param == "staff_pick_switch") {
        //     bool pbool = app_config->get("staff_pick_switch") == "true";
        //     wxGetApp().switch_staff_pick(pbool);
        // }

        if(param == "user_exp") {
            json& privacy_data = wxGetApp().get_privacy_data();
            if (privacy_data.contains("list")) {
                for (auto& v : privacy_data["list"]) {
                    v["check"] = checkbox->GetValue();
                }
            }

            wxGetApp().save_privacy_version();

            wxGetApp().reload_homepage();
        }

         // backup
        if (param == "backup_switch") {
            bool pbool = app_config->get("backup_switch") == "true" ? true : false;
            std::string backup_interval = "10";
            app_config->get("backup_interval", backup_interval);
            Slic3r::set_backup_interval(pbool ? boost::lexical_cast<long>(backup_interval) : 0);
            if (m_backup_interval_textinput != nullptr) { m_backup_interval_textinput->Enable(pbool); }
        }

        if (param == "sync_user_preset") {
            bool sync = app_config->get("sync_user_preset") == "true" ? true : false;
            if (sync) {
                wxGetApp().start_sync_user_preset();
            } else {
                wxGetApp().stop_sync_user_preset();
            }
            notify_sync_user_preset_changed();
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " sync_user_preset: " << (sync ? "true" : "false");
        }

        #ifdef __WXMSW__
        if (param == "associate_3mf") {
             bool pbool = app_config->get("associate_3mf") == "true" ? true : false;
             if (pbool) {
                 wxGetApp().associate_files(L"3mf");
             } else {
                 wxGetApp().disassociate_files(L"3mf");
             }
        }

        if (param == "associate_stl") {
            bool pbool = app_config->get("associate_stl") == "true" ? true : false;
            if (pbool) {
                wxGetApp().associate_files(L"stl");
            } else {
                wxGetApp().disassociate_files(L"stl");
            }
        }

        if (param == "associate_step") {
            bool pbool = app_config->get("associate_step") == "true" ? true : false;
            if (pbool) {
                wxGetApp().associate_files(L"step");
            } else {
                wxGetApp().disassociate_files(L"step");
            }
        }

        if (param == "installed_networking") {
            bool pbool = app_config->get_bool("installed_networking");
            if (pbool) {
                GUI::wxGetApp().CallAfter([] { GUI::wxGetApp().ShowDownNetPluginDlg(); });
            }
        }

#endif // __WXMSW__

        if (param == "developer_mode") {
            m_developer_mode_def = app_config->get("developer_mode");
            if (m_developer_mode_def == "true") {
                Slic3r::GUI::wxGetApp().save_mode(comDevelop);
            } else {
                Slic3r::GUI::wxGetApp().save_mode(comAdvanced);
            }
        }

        // webview  dump_vedio
        if (param == "internal_developer_mode") {
            m_internal_developer_mode_def = app_config->get("internal_developer_mode");
            if (m_internal_developer_mode_def == "true") {
                Slic3r::GUI::wxGetApp().update_internal_development();
                Slic3r::GUI::wxGetApp().mainframe->show_log_window();
            } else {
                Slic3r::GUI::wxGetApp().update_internal_development();
            }
        }

        e.Skip();
    });

    //// for debug mode
    if (param == "developer_mode") { m_developer_mode_ckeckbox = checkbox; }
    if (param == "internal_developer_mode") { m_internal_developer_mode_ckeckbox = checkbox; }
    if (param == "is_factory_mode") { m_factory_mode_checkbox = checkbox; }


    checkbox->SetToolTip(tooltip);
    return m_sizer_checkbox;
}

wxBoxSizer* PreferencesDialog::create_item_button(
    wxString title, wxString title2, wxWindow* parent, wxString tooltip, wxString tooltip2, std::function<void()> onclick, bool button_on_left/* = false*/)
{
    wxBoxSizer *m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto m_staticTextPath = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    m_staticTextPath->SetMaxSize(wxSize(FromDIP(340), -1));
    m_staticTextPath->SetForegroundColour(DESIGN_GRAY900_COLOR);
    m_staticTextPath->SetFont(::Label::Body_13);
    m_staticTextPath->Wrap(-1);
    m_staticTextPath->SetToolTip(tooltip);

    auto* button = new Button(parent, title2);
    DialogStyle::StyleAction(*button);
    const wxSize label_size = button->GetTextExtent(title2);
    button->SetMinSize(wxSize(std::max(FromDIP(58), label_size.x + FromDIP(24)),
                              std::max(FromDIP(28), label_size.y + FromDIP(8))));
    button->SetToolTip(tooltip2);
    button->Bind(wxEVT_BUTTON, [onclick](wxCommandEvent&) { onclick(); });

    if (button_on_left) {
        m_sizer_checkbox->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
        m_sizer_checkbox->Add(m_staticTextPath, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    } else {
        m_sizer_checkbox->Add(m_staticTextPath, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
        m_sizer_checkbox->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    }

    return m_sizer_checkbox;
}

wxBoxSizer* PreferencesDialog ::create_item_downloads(wxWindow* parent)
{

    bool is_dark = wxGetApp().dark_mode();

    wxBoxSizer* hbox_sizer = new wxBoxSizer(wxHORIZONTAL);
    hbox_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
#if CUSTOM_CXCLOUD
    // StateColor download_input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    auto item_panel = new ::TextDisplay(parent, wxEmptyString, is_dark ? "open_dialog" : "open_dialog_light", wxDefaultPosition, DESIGN_COMMON_INPUT_SIZE, wxTE_PROCESS_ENTER);

    auto download_title = new wxStaticText(parent, wxID_ANY, _L("Downloads"), wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    download_title->SetForegroundColour(is_dark? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    download_title->SetFont(::Label::Body_13);
    download_title->Wrap(-1);

    wxString download_path = wxString::FromUTF8(app_config->get("download_path"));
    item_panel->Bind(wxEVT_LEFT_DOWN, [this, item_panel](auto& e) {
        // Recheck in case the directory was removed while Preferences was open.
        const auto path = wxGetApp().resolve_download_path();
        const wxString defaultPath = path.empty() ? wxGetHomeDir() : wxString::FromUTF8(path);
        wxDirDialog dialog(this, _L("Choose Download Directory"), defaultPath, wxDD_NEW_DIR_BUTTON);

        if (dialog.ShowModal() == wxID_OK) {
            wxString    download_path     = dialog.GetPath();
            item_panel->SetLabel(download_path);

            string user_down_path = download_path.ToUTF8().data();
            if(app_config->get("download_path")!=user_down_path)
            {
                app_config->set("download_path", user_down_path);
                wxGetApp().reinit_downloader();
                if (wxGetApp().mainframe) {
                    if (auto* library = wxGetApp().mainframe->get_modellibrary_view())
                        library->UpdateDownloadDirectory();
                }
            }
            

            item_panel->Layout();
        }

        e.Skip();
    });

    hbox_sizer->Add(download_title, 0, wxALIGN_CENTER | wxALL, 3);
    hbox_sizer->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    hbox_sizer->Add(item_panel, 0, wxALIGN_CENTER, 0);


    wxColour bg_color = is_dark ? wxColour("#383636") : wxColour("#FFFFFF");
    item_panel->SetLabel(download_path);

    // item_panel->SetTextColor(bg_color);

    // hbox_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    // hbox_sizer->Add(static_text_path, 0, wxALIGN_CENTER_VERTICAL | wxALL | wxALL, 0);
    // hbox_sizer->AddSpacer(FromDIP(30));
    // hbox_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);

    hbox_sizer->Layout();
#endif
    return hbox_sizer;

}

wxWindow *PreferencesDialog ::create_item_radiobox(wxString title, wxWindow *parent, wxString tooltip, int padding_left, int groupid, std::string param)
{
    wxWindow *item = new wxWindow(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(28)));
    item->SetBackgroundColour(*wxWHITE);

    RadioBox *radiobox = new RadioBox(item);
    radiobox->SetPosition(wxPoint(padding_left, (item->GetSize().GetHeight() - radiobox->GetSize().GetHeight()) / 2));
    radiobox->Bind(wxEVT_LEFT_DOWN, &PreferencesDialog::OnSelectRadio, this);

    RadioSelector *rs = new RadioSelector;
    rs->m_groupid     = groupid;
    rs->m_param_name  = param;
    rs->m_radiobox    = radiobox;
    rs->m_selected    = false;
    m_radio_group.Append(rs);

    wxStaticText *text = new wxStaticText(item, wxID_ANY, title, wxDefaultPosition, wxDefaultSize);
    text->SetPosition(wxPoint(padding_left + radiobox->GetSize().GetWidth() + 10, (item->GetSize().GetHeight() - text->GetSize().GetHeight()) / 2));

    radiobox->SetToolTip(tooltip);
    text->SetToolTip(tooltip);
    return item;
}

#ifdef WIN32
wxBoxSizer* PreferencesDialog::create_item_link_association(wxWindow* parent, wxString url_prefix, wxString website_name)
{
    wxString title = _L("Associate") + (boost::format(" %1%://") % url_prefix.c_str()).str();
    wxString tooltip = _L("Associate") + " " + url_prefix + ":// " + _L("with CrealityPrint so that CrealityPrint can open models from") + " " + website_name;

    std::wstring registered_bin; // not used, just here to provide a ref to check fn
    bool reg_to_current_instance = wxGetApp().check_url_association(url_prefix.ToStdWstring(), registered_bin);

    auto* h_sizer = new wxBoxSizer(wxHORIZONTAL); // contains checkbox and other elements on the first line
    h_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    // build checkbox
    auto checkbox = new ::CheckBox(parent);
    checkbox->SetToolTip(tooltip);
    checkbox->SetValue(reg_to_current_instance); // If registered to the current instance, checkbox should be checked
    checkbox->Enable(!reg_to_current_instance); // Since unregistering isn't supported, checkbox is disabled when checked

    h_sizer->Add(checkbox, 0, wxALIGN_CENTER, 0);
    h_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    // build text next to checkbox
    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title);
    checkbox_title->SetToolTip(tooltip);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);
    auto size = checkbox_title->GetTextExtent(title);
    checkbox_title->SetMinSize({ size.x + FromDIP(5), -1 });
    checkbox_title->Wrap(-1);
    h_sizer->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto* v_sizer = new wxBoxSizer(wxVERTICAL);
    v_sizer->Add(h_sizer);

    // build text below checkbox that indicates the instance currently registered to handle the link type
    auto* registered_instance_title = new wxStaticText(parent, wxID_ANY, "");
    registered_instance_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    registered_instance_title->SetFont(::Label::Body_13);
    registered_instance_title->Wrap(-1);

    // update the text below checkbox
    auto update_current_association_str = [=, &reg_to_current_instance](){
        // get registered binary for given link type
        std::wstring registered_bin;
        reg_to_current_instance = wxGetApp().check_url_association(url_prefix.wc_str(), registered_bin);

        // format registered binary to get only the path and remove excess chars
        if (!registered_bin.empty())
            // skip idx 0 because it is the first quotation mark
            registered_bin = registered_bin.substr(1, registered_bin.find(L'\"', 1) - 1);

        wxString current_association_str = _L("Current Association: ");
        if (reg_to_current_instance) {
            current_association_str += _L("Current Instance");
            registered_instance_title->SetToolTip(_L("Current Instance Path: ") + registered_bin);
        } else if (registered_bin.empty())
            current_association_str += _L("None");
        else
            current_association_str += registered_bin;

        registered_instance_title->SetLabel(current_association_str);
        auto size = registered_instance_title->GetTextExtent(current_association_str);
        registered_instance_title->SetMinSize({ size.x + FromDIP(5), -1 });
    };
    update_current_association_str();

    v_sizer->Add(registered_instance_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 60);

    checkbox->Bind(wxEVT_TOGGLEBUTTON, [=](wxCommandEvent& e) {
        wxGetApp().associate_url(url_prefix.ToStdWstring());
        checkbox->Disable();
        update_current_association_str();
        e.Skip();
    });

    return v_sizer;
}
#endif // WIN32

wxBoxSizer* PreferencesDialog::create_item_role_radiobutton(wxString title, wxWindow* parent)
{
    auto boxsizer = new wxBoxSizer(wxHORIZONTAL);
    boxsizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    checkbox_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    checkbox_title->SetFont(::Label::Body_13);
    boxsizer->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);
    auto basic_radio = new StyledRadioButton(parent, _L("Basic"), wxRB_GROUP);
    basic_radio->SetValue(app_config->get("role_type") == "0");
    basic_radio->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent& event) {
        app_config->set("role_type", "0");
        Slic3r::GUI::wxGetApp().save_mode(comSimple, !app_config->has("user_mode"));
    });
    auto professional_radio = new StyledRadioButton(parent, _L("Professional"));
    professional_radio->SetValue(app_config->get("role_type") == "1");
    m_basic_role_radio        = basic_radio;
    m_professional_role_radio = professional_radio;
    professional_radio->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent& event) {
        app_config->set("role_type", "1");
        Slic3r::GUI::wxGetApp().save_mode(comAdvanced, !app_config->has("user_mode"));
    });
#ifdef __WXGTK__
    basic_radio->SetForegroundColour(checkbox_title->GetForegroundColour());
    professional_radio->SetForegroundColour(checkbox_title->GetForegroundColour());
#endif
    boxsizer->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    boxsizer->Add(basic_radio, 0, wxALIGN_CENTER, 0);
    boxsizer->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    boxsizer->Add(professional_radio, 0, wxALIGN_CENTER, 0);
    return boxsizer;
}

wxBoxSizer* PreferencesDialog::create_default_page_radiobutton(wxString title, wxWindow* parent)
{
    auto boxsizer = new wxBoxSizer(wxHORIZONTAL);
    boxsizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    checkbox_title->SetForegroundColour(wxGetApp().dark_mode() ? DESIGN_GRAY300_LIGTH_COLOR : DESIGN_GRAY300_DARK_COLOR);
    checkbox_title->SetFont(::Label::Body_13);
    boxsizer->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);
    // Keep the minimum column width while allowing longer translations and larger fonts.
    auto basic_radio = new StyledRadioButton(parent, _L("Home"), wxRB_GROUP, 75);
    basic_radio->SetValue(app_config->get("default_page") == "0");
    basic_radio->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent& event) {
        app_config->set("default_page", "0");
        //Slic3r::GUI::wxGetApp().save_mode(comSimple, !app_config->has("default_page"));
    });
    auto professional_radio = new StyledRadioButton(parent, _L("Prepare"), 0, 75);
    professional_radio->SetValue(app_config->get("default_page") == "1");
    professional_radio->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent& event) {
        app_config->set("default_page", "1");
        //Slic3r::GUI::wxGetApp().save_mode(comAdvanced, !app_config->has("default_page"));
    });
#ifdef __WXGTK__
    basic_radio->SetForegroundColour(checkbox_title->GetForegroundColour());
    professional_radio->SetForegroundColour(checkbox_title->GetForegroundColour());
#endif
    boxsizer->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    boxsizer->Add(basic_radio, 0, wxALIGN_CENTER, 0);
    boxsizer->AddSpacer(FromDIP(LAYOUT_COMMON_INTERVAL));
    boxsizer->Add(professional_radio, 0, wxALIGN_CENTER, 0);
    return boxsizer;
}

PreferencesDialog::PreferencesDialog(wxWindow *parent, wxWindowID id, const wxString &title, const wxPoint &pos, const wxSize &size, long style)
#ifdef __linux__
    // Resizable so large fonts can be accommodated (GitHub #440).
    : StyledDialog(parent, id, _L("Preferences"), pos, size, style | wxRESIZE_BORDER)
#else
    : StyledDialog(parent, id, _L("Preferences"), pos, size, style)
#endif
{
    SetBackgroundColour(DialogStyle::Surface());
    create();
    wxGetApp().UpdateDlgDarkUI(this); 
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        //try {
        //    NetworkAgent* agent = GUI::wxGetApp().getAgent();
        //    if (agent) {
        //        json j;
        //        std::string value;
        //        value = wxGetApp().app_config->get("auto_calculate");
        //        j["auto_flushing"] = value;
        //        value = wxGetApp().app_config->get("auto_calculate_when_filament_change");
        //        j["auto_calculate_when_filament_change"] = value;
        //        agent->track_event("preferences_changed", j.dump());
        //    }
        //} catch(...) {}

        AnalyticsDataUploadManager::getInstance().triggerUploadTasks(AnalyticsUploadTiming::ON_PREFERENCES_CHANGED,{ AnalyticsDataEventType::ANALYTICS_PREFERENCES_CHANGED });
        AnalyticsEventPayload payload;
        payload.type = AnalyticsDataEventType::ANALYTICS_PREFERENCES_CHANGED;
        AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);

        event.Skip();
        });

    this->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& evt) {
#ifdef __APPLE__
        if (evt.CmdDown() && evt.ShiftDown() && evt.RawControlDown() && evt.GetKeyCode() == 'K')
#else
        if (evt.CmdDown() && evt.ShiftDown() && evt.AltDown() && evt.GetKeyCode() == 'K')
#endif
        {
            app_config->set("role_type", "1");
            //Slic3r::GUI::wxGetApp().save_mode(comDevelop);
            Slic3r::GUI::wxGetApp().openDevelopMode(true);
            sync_developer_mode_controls();
            return;
        }
        evt.Skip();
    });
}

void PreferencesDialog::sync_developer_mode_controls()
{
    if (m_factory_mode_checkbox)
        m_factory_mode_checkbox->SetValue(app_config->get("is_factory_mode") == "true");
    const bool professional = app_config->get("role_type") == "1";
    if (m_professional_role_radio && professional)
        m_professional_role_radio->SetValue(true);
    else if (m_basic_role_radio && !professional)
        m_basic_role_radio->SetValue(true);
}

void PreferencesDialog::create()
{
    app_config             = get_app_config();
    m_backup_interval_time = app_config->get("backup_interval");

    // set icon for dialog
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
    SetSizeHints(wxDefaultSize, wxDefaultSize);

    auto main_sizer = new wxBoxSizer(wxVERTICAL);

#ifdef __linux__
    const long scrolled_style = wxVSCROLL | wxHSCROLL;
#elif defined(__WXMSW__)
    const long scrolled_style = wxVSCROLL | wxCLIP_CHILDREN;
#else
    const long scrolled_style = wxVSCROLL;
#endif
    auto* scrolled = new PreferencesScrolledWindow(this, FromDIP(wxSize(560, 500)), scrolled_style);
    m_scrolledWindow = scrolled;
    m_scrolledWindow->SetBackgroundColour(DialogStyle::Surface());

    m_sizer_body = new wxBoxSizer(wxVERTICAL);

    auto general_page = create_general_page();
#if !BBL_RELEASE_TO_PUBLIC
    auto debug_page   = create_debug_page();
#endif

    m_sizer_body->Add(0, 0, 0, wxTOP, FromDIP(28));
    // m_sizer_body->Add(general_page, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(28));
    m_sizer_body->Add(general_page, 0, wxALIGN_CENTER_HORIZONTAL, FromDIP(38));
#if !BBL_RELEASE_TO_PUBLIC
    m_sizer_body->Add(debug_page, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(38));
#endif
    m_sizer_body->Add(0, 0, 0, wxBOTTOM, FromDIP(28));
    m_scrolledWindow->SetSizer(m_sizer_body);
#ifdef __linux__
    sync_row_label_widths(m_scrolledWindow);
#endif
    m_scrolledWindow->SetVirtualSize(m_sizer_body->GetMinSize());

#ifdef __WXMSW__
    auto* scrolling_row = new wxBoxSizer(wxHORIZONTAL);
    m_scrollbar = new wxWindow(this, wxID_ANY);
    m_scrollbar->SetBackgroundColour(DialogStyle::Surface());
    m_scrollbar->SetMinSize(wxSize(FromDIP(12), -1));
    scrolling_row->Add(m_scrolledWindow, 1, wxEXPAND);
    scrolling_row->Add(m_scrollbar, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(8));
    scrolled->AttachPreferencesScrollbar(m_scrollbar);
    main_sizer->Add(scrolling_row, 1, wxEXPAND);
#else
    main_sizer->Add(m_scrolledWindow, 1, wxEXPAND);
#endif

    SetDialogContentSizer(main_sizer);
#ifdef __linux__
    {
        // Size the scrolled area to the content width, kept inside the display work area (GitHub #440).
        const wxSize content = m_sizer_body->GetMinSize();
        const int    vscroll = wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, this);
        const wxRect area    = wxDisplay(GetParent() ? GetParent() : static_cast<wxWindow*>(this)).GetClientArea();
        const int    width   = std::min(std::max(FromDIP(560), content.x + std::max(vscroll, 0)), area.GetWidth() * 9 / 10);
        const int    height  = std::min(FromDIP(500), area.GetHeight() * 85 / 100);
        m_scrolledWindow->SetMinSize(wxSize(width, height));
    }
    Layout();
    Fit();
#else
    Layout();
    Fit();
    int screen_height = wxGetDisplaySize().GetY();
    if (this->GetSize().GetY() > screen_height)
        this->SetSize(this->GetSize().GetX() + FromDIP(40), screen_height * 4 / 5);
#endif

    CenterOnParent();
    wxPoint start_pos = this->GetPosition();
    if (start_pos.y < 0) { this->SetPosition(wxPoint(start_pos.x, 0)); }

    //select first
    auto event = wxCommandEvent(EVT_PREFERENCES_SELECT_TAB);
    event.SetInt(0);
    event.SetEventObject(this);
    wxPostEvent(this, event);
}

PreferencesDialog::~PreferencesDialog()
{
    m_radio_group.DeleteContents(true);
    m_hash_selector.clear();
}

void PreferencesDialog::on_dpi_changed(const wxRect &suggested_rect) { this->Refresh(); }

void PreferencesDialog::Split(const std::string &src, const std::string &separator, std::vector<wxString> &dest)
{
    std::string            str = src;
    std::string            substring;
    std::string::size_type start = 0, index;
    dest.clear();
    index = str.find_first_of(separator, start);
    do {
        if (index != std::string::npos) {
            substring = str.substr(start, index - start);
            dest.push_back(substring);
            start = index + separator.size();
            index = str.find(separator, start);
            if (start == std::string::npos) break;
        }
    } while (index != std::string::npos);

    substring = str.substr(start);
    dest.push_back(substring);
}

wxWindow* PreferencesDialog::create_general_page()
{
    // Keep tab traversal enabled through every parent of the privacy link.
    // Otherwise DefDlgProc can loop while saving focus on Windows deactivation.
    auto* page = new wxPanel(m_scrolledWindow, wxID_ANY);
    page->SetBackgroundColour(DialogStyle::Surface());
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

    // auto title_general_settings = create_item_title(_L("General Settings"), page, _L("General Settings"));

    // bbs supported languages
    wxLanguage supported_languages[]{
        wxLANGUAGE_ENGLISH,
        wxLANGUAGE_CHINESE_SIMPLIFIED,
        wxLANGUAGE_CHINESE_TAIWAN,
        wxLANGUAGE_GERMAN,
        wxLANGUAGE_CZECH,
        wxLANGUAGE_FRENCH,
        wxLANGUAGE_SPANISH,
        wxLANGUAGE_SWEDISH,
        wxLANGUAGE_DUTCH,
        wxLANGUAGE_HUNGARIAN,
        wxLANGUAGE_JAPANESE,
        wxLANGUAGE_ITALIAN,
        wxLANGUAGE_KOREAN,
        wxLANGUAGE_RUSSIAN,
        wxLANGUAGE_UKRAINIAN,
        wxLANGUAGE_TURKISH,
        wxLANGUAGE_POLISH,
        wxLANGUAGE_CATALAN,
        wxLANGUAGE_PORTUGUESE_BRAZILIAN,
        wxLANGUAGE_VIETNAMESE,
        wxLANGUAGE_INDONESIAN,
        wxLANGUAGE_THAI
    };

    // wxLanguage supported_languages[]{
    //     wxLANGUAGE_ENGLISH,
    //     wxLANGUAGE_CHINESE_SIMPLIFIED,
    //     wxLANGUAGE_CHINESE,
    //     wxLANGUAGE_JAPANESE,
    //     wxLANGUAGE_KOREAN,
    //     wxLANGUAGE_RUSSIAN,
    //     wxLANGUAGE_FRENCH,
    //     wxLANGUAGE_SPANISH,
    //     wxLANGUAGE_PORTUGUESE_BRAZILIAN,
    //     wxLANGUAGE_TURKISH,
    //     wxLANGUAGE_POLISH
    // };

    auto translations = wxTranslations::Get()->GetAvailableTranslations(Slic3r::CxBuildInfo::getProjectName());
    std::vector<const wxLanguageInfo *> language_infos;
    language_infos.emplace_back(wxLocale::GetLanguageInfo(wxLANGUAGE_ENGLISH));
    for (size_t i = 0; i < translations.GetCount(); ++i) {
        const wxLanguageInfo *langinfo = wxLocale::FindLanguageInfo(translations[i]);

        if (langinfo == nullptr) continue;
        int language_num = sizeof(supported_languages) / sizeof(supported_languages[0]);
        for (auto si = 0; si < language_num; si++) {
            if (langinfo->Language == supported_languages[si]) {
                language_infos.emplace_back(langinfo);
            }
        }
        //if (langinfo != nullptr) language_infos.emplace_back(langinfo);
    }
    sort_remove_duplicates(language_infos);
    std::sort(language_infos.begin(), language_infos.end(), [](const wxLanguageInfo *l, const wxLanguageInfo *r) { return l->Description < r->Description; });
    auto item_language = create_item_language_combobox(_L("Language"), page, _L("Language"), 50, "language", language_infos);

    std::vector<wxString> Regions         = {_L("Asia-Pacific"), _L("Chinese Mainland"), _L("Europe"), _L("North America"), _L("Others")};
    auto                  item_region= create_item_region_combobox(_L("Login Region"), page, _L("Login Region"), Regions);

    std::vector<wxString> Units         = {_L("Metric") + " (mm, g)", _L("Imperial") + " (in, oz)"};
    auto item_currency = create_item_combobox(_L("Units"), page, _L("Units"), "use_inches", Units);
    auto item_downloads = create_item_downloads(page);

    auto sizer_radio       = create_item_role_radiobutton(_L("User Role"), page);
#if CUSTOM_CXCLOUD
    auto item_user_sync    = create_item_checkbox(_L("Auto sync user presets(Printer/Filament/Process)"), page, _L("User Sync"), 50,
                                        "sync_user_preset");
    auto item_user_exp    = create_item_checkbox(_L("User Experience Program"), page, _L("User Experience Program"), 50,
                                                  "user_exp");
#endif

    auto item_step_import_setting    = create_item_checkbox(_L("Display Step Import Setting Dialog"), page, _L("Display Step Import Setting Dialog"), 50,
                                                  "enable_step_mesh_setting");
    
    auto enable_gpu_paint_settings =
        create_item_checkbox(_L("GPU-accelerated painting"), page,
            _L("On supported devices with sufficient system memory and GPU memory, GPU acceleration can speed up color, support, seam and fuzzy skin painting. When disabled, painting uses the CPU.") + "\n\n" +
            _L("Changes take effect in Prepare when no editing tool is active. No restart is required."),
            50, "enable_gpu_paint");

    auto enable_lod_settings =
        create_item_checkbox(_L("Improve preparation rendering performance by lod"), page,
                             _L("Improved rendering performance under the scene of multiple plates and many models."), 50, "enable_lod", true);

	auto enable_preview_lod_settings =
        create_item_checkbox(_L("Improve preview rendering performance by lod"), page,
                             _L("Improved rendering performance under the scene of multiple plates and many models."), 50, "enable_preview_lod", true);

    auto remove_moire_settings = create_item_checkbox(_L("Remove moire"), page,
        _L("Reduce moire patterns in G-code preview. When enabled, this takes priority over preview LOD."),
        50, "remove_moire", true);

	auto enable_preview_mem_optimize =
        create_item_checkbox(_L("Memory-Optimized Preview"), page,
                             _L("Enabling this will significantly reduce memory and VRAM usage on the preview page, improving operation smoothness with large models or complex scenes. Please note: This mode may introduce very minor visual artifacts and is best suited for performance-focused scenarios."), 50, "enable_preview_mem_optimize", true);

	auto  enable_advanced_gcode_viewer = create_item_checkbox(_L("Enable advanced Gcode preview"), page,
        _L("Enable advanced Gcode preview."), 50,
        "enable_advanced_gcode_viewer", true);


    //item_user_exp->
    auto item_save_presets = create_item_button(_L("Clear my choice on the unsaved presets."), _L("Clear"), page, L"", _L("Clear my choice on the unsaved presets."), []() {
        wxGetApp().app_config->set("save_preset_choise", "");
    });

    auto item_save_choise = create_item_button(_L("Clear my choice on the unsaved projects."), _L("Clear"), page, L"", _L("Clear my choice on the unsaved projects."), []() {
        wxGetApp().app_config->set("save_project_choise", "");
    });

    auto item_arrange = create_item_arrange_checkbox(_L("Automatically Layout on Model File Import"), page, 50, "is_arrange");
#ifdef __linux__
    auto item_darkmode = create_item_darkmode_checkbox(_L("Enable Dark mode"), page, _L("Enable Dark mode"), 50, "linux_dark_mode");
#elif defined(_WIN32)
    // auto title_darkmode = create_item_title(_L("Dark Mode"), page, _L("Dark Mode"));
    auto item_darkmode = create_item_darkmode_checkbox(_L("Enable Dark mode"), page,_L("Enable Dark mode"), 50, "dark_color_mode");
#endif

    std::vector<wxString> assembly_preview_options = {_L("Auto"), _L("Open"), _L("Close")};
    auto item_assembly_preview = create_item_combobox(_L("Display overview"), page, _L("Display overview"),
                                                      "enable_assemble_view_preview", assembly_preview_options,
                                                      {"Auto", "Open", "Close"},
                                                      [](int) {
                                                          if (auto* plater = wxGetApp().plater()) {
                                                              if (GLCanvas3D* canvas = plater->get_view3D_canvas3D()) {
                                                                  canvas->set_as_dirty();
                                                                  canvas->request_extra_frame();
                                                              }
                                                          }
                                                      });
    auto item_zoom_to_mouse = create_item_zoom_to_mouse_checkbox(_L("Zoom to mouse position"), page,_L("Zoom to mouse position"), 50, "zoom_to_mouse");
#if CUSTOM_CXCLOUD
    auto item_default_page = create_default_page_radiobutton(_L("Default Page"), page);
#endif
    sizer_page->Add(item_language, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(20));
    sizer_page->Add(item_region, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(20));
    sizer_page->Add(item_currency, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(20));
#if CUSTOM_CXCLOUD
    sizer_page->Add(item_downloads, 0, wxTOP, FromDIP(3));
#endif
    sizer_page->AddSpacer(FromDIP(20));

#if defined(_WIN32) || defined(__linux__)
    // sizer_page->Add(title_darkmode, 0, wxTOP | wxEXPAND, FromDIP(20));
    sizer_page->Add(item_darkmode, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
#endif

    sizer_page->Add(item_zoom_to_mouse, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
    sizer_page->Add(item_arrange, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(10));
    sizer_page->Add(sizer_radio, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(10));
#if CUSTOM_CXCLOUD
    sizer_page->Add(item_default_page, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(10));

    sizer_page->Add(item_user_sync, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(10));

    sizer_page->Add(item_user_exp, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
#endif
    sizer_page->Add(enable_gpu_paint_settings, 0, wxEXPAND | wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

    sizer_page->Add(enable_lod_settings, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

	sizer_page->Add(enable_preview_lod_settings, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

    sizer_page->Add(remove_moire_settings, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

	sizer_page->Add(enable_preview_mem_optimize, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

	sizer_page->Add(enable_advanced_gcode_viewer, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

    sizer_page->Add(item_step_import_setting, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));

    sizer_page->Add(item_save_presets, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
    sizer_page->Add(item_save_choise, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
    sizer_page->Add(item_assembly_preview, 0, wxTOP, FromDIP(3));
    sizer_page->AddSpacer(FromDIP(5));
    sizer_page->Add(create_item_checkbox(_L("Bypass proxy for LAN printers"), page,
        _L("Connect directly to LAN printers. Turn this off to use your proxy settings."), 50,
        RemotePrint::LanPrinterProxy::config_key), 0, wxTOP, FromDIP(3));
    if (!wxGetApp().isAlpha()) {
        // The same mode as the Ctrl+Shift+Alt+K shortcut (Cmd+Shift+Ctrl+K on macOS) in this dialog.
        sizer_page->AddSpacer(FromDIP(5));
        sizer_page->Add(create_item_checkbox(_L("Developer mode"), page,
            _L("Unlock the locked settings of Creality presets and show the development settings. "
               "Selects the Professional role. It is turned off when the app is closed."),
            50, "is_factory_mode"), 0, wxTOP, FromDIP(3));
    }

    page->SetSizer(sizer_page);
    page->Fit();
    page->Layout();
    return page;
}

void PreferencesDialog::create_gui_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

    auto title_index_and_tip = create_item_title(_L("Home page and daily tips"), page, _L("Home page and daily tips"));
    auto item_home_page      = create_item_checkbox(_L("Show home page on startup"), page, _L("Show home page on startup"), 50, "show_home_page");
    //auto item_daily_tip      = create_item_checkbox(_L("Show daily tip on startup"), page, _L("Show daily tip on startup"), 50, "show_daily_tips");

    sizer_page->Add(title_index_and_tip, 0, wxTOP, 26);
    sizer_page->Add(item_home_page, 0, wxTOP, 6);
    //sizer_page->Add(item_daily_tip, 0, wxTOP, 6);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

void PreferencesDialog::create_sync_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

     auto title_sync_settingy   = create_item_title(_L("Sync settings"), page, _L("Sync settings"));
    auto item_user_sync        = create_item_checkbox(_L("User sync"), page, _L("User sync"), 50, "user_sync_switch");
    auto item_preset_sync      = create_item_checkbox(_L("Preset sync"), page, _L("Preset sync"), 50, "preset_sync_switch");
    auto item_preferences_sync = create_item_checkbox(_L("Preferences sync"), page, _L("Preferences sync"), 50, "preferences_sync_switch");

    sizer_page->Add(title_sync_settingy, 0, wxTOP, 26);
    sizer_page->Add(item_user_sync, 0, wxTOP, 6);
    sizer_page->Add(item_preset_sync, 0, wxTOP, 6);
    sizer_page->Add(item_preferences_sync, 0, wxTOP, 6);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

void PreferencesDialog::create_shortcuts_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

    auto title_view_control = create_item_title(_L("View control settings"), page, _L("View control settings"));
    std::vector<wxString> keyboard_supported;
    Split(app_config->get("keyboard_supported"), "/", keyboard_supported);

    std::vector<wxString> mouse_supported;
    Split(app_config->get("mouse_supported"), "/", mouse_supported);

    auto item_rotate_view = create_item_multiple_combobox(_L("Rotate of view"), page, _L("Rotate of view"), 10, "rotate_view", keyboard_supported,
                                                               mouse_supported);
    auto item_move_view   = create_item_multiple_combobox(_L("Move of view"), page, _L("Move of view"), 10, "move_view", keyboard_supported, mouse_supported);
    auto item_zoom_view   = create_item_multiple_combobox(_L("Zoom of view"), page, _L("Zoom of view"), 10, "rotate_view", keyboard_supported, mouse_supported);

    auto title_other = create_item_title(_L("Other"), page, _L("Other"));
    auto item_other  = create_item_checkbox(_L("Mouse wheel reverses when zooming"), page, _L("Mouse wheel reverses when zooming"), 50, "mouse_wheel");

    sizer_page->Add(title_view_control, 0, wxTOP, 26);
    sizer_page->Add(item_rotate_view, 0, wxTOP, 8);
    sizer_page->Add(item_move_view, 0, wxTOP, 8);
    sizer_page->Add(item_zoom_view, 0, wxTOP, 8);
    // sizer_page->Add(item_precise_control, 0, wxTOP, 0);
    sizer_page->Add(title_other, 0, wxTOP, 20);
    sizer_page->Add(item_other, 0, wxTOP, 5);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

wxWindow* PreferencesDialog::create_debug_page()
{
    auto page = new wxWindow(m_scrolledWindow, wxID_ANY);
    page->SetBackgroundColour(DialogStyle::Surface());

    m_internal_developer_mode_def = app_config->get("internal_developer_mode");
    m_backup_interval_def = app_config->get("backup_interval");
    m_iot_environment_def = app_config->get("iot_environment");

    wxBoxSizer *bSizer = new wxBoxSizer(wxVERTICAL);


    auto enable_ssl_for_mqtt = create_item_checkbox(_L("Enable SSL(MQTT)"), page, _L("Enable SSL(MQTT)"), 50, "enable_ssl_for_mqtt");
    auto enable_ssl_for_ftp = create_item_checkbox(_L("Enable SSL(FTP)"), page, _L("Enable SSL(MQTT)"), 50, "enable_ssl_for_ftp");
    auto item_internal_developer = create_item_checkbox(_L("Internal developer mode"), page, _L("Internal developer mode"), 50, "internal_developer_mode");

    auto title_log_level = create_item_title(_L("Log Level"), page, _L("Log Level"));
    auto log_level_list  = std::vector<wxString>{_L("fatal"), _L("error"), _L("warning"), _L("info"), _L("debug"), _L("trace")};
    auto loglevel_combox = create_item_loglevel_combobox(_L("Log Level"), page, _L("Log Level"), log_level_list);

    auto title_host = create_item_title(_L("Host Setting"), page, _L("Host Setting"));


    if (m_iot_environment_def == ENV_DEV_HOST) {
        on_select_radio("dev_host");
    } else if (m_iot_environment_def == ENV_QAT_HOST) {
        on_select_radio("qa_host");
    } else if (m_iot_environment_def == ENV_PRE_HOST) {
        on_select_radio("pre_host");
    } else if (m_iot_environment_def == ENV_PRODUCT_HOST) {
        on_select_radio("product_host");
    }


    StateColor btn_bg_white(std::pair<wxColour, int>(AMS_CONTROL_DISABLE_COLOUR, StateColor::Disabled), std::pair<wxColour, int>(AMS_CONTROL_DISABLE_COLOUR, StateColor::Pressed),
        std::pair<wxColour, int>(AMS_CONTROL_DEF_BLOCK_BK_COLOUR, StateColor::Hovered),
        std::pair<wxColour, int>(AMS_CONTROL_WHITE_COLOUR, StateColor::Normal));
    StateColor btn_bd_white(std::pair<wxColour, int>(AMS_CONTROL_WHITE_COLOUR, StateColor::Disabled), std::pair<wxColour, int>(wxColour(38, 46, 48), StateColor::Enabled));

    Button* debug_button = new Button(page, _L("debug save button"));
    debug_button->SetBackgroundColor(btn_bg_white);
    debug_button->SetBorderColor(btn_bd_white);
    debug_button->SetFont(Label::Body_13);


    debug_button->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        // success message box
        MessageDialog dialog(this, _L("save debug settings"), _L("DEBUG settings have saved successfully!"), wxNO_DEFAULT | wxYES_NO | wxICON_INFORMATION);
        dialog.SetSize(400,-1);
        switch (dialog.ShowModal()) {
        case wxID_NO: {
            //if (m_developer_mode_def != app_config->get("developer_mode")) {
            //    app_config->set_bool("developer_mode", m_developer_mode_def == "true" ? true : false);
            //    m_developer_mode_ckeckbox->SetValue(m_developer_mode_def == "true" ? true : false);
            //}
            //if (m_internal_developer_mode_def != app_config->get("internal_developer_mode")) {
            //    app_config->set_bool("internal_developer_mode", m_internal_developer_mode_def == "true" ? true : false);
            //    m_internal_developer_mode_ckeckbox->SetValue(m_internal_developer_mode_def == "true" ? true : false);
            //}

            if (m_backup_interval_def != m_backup_interval_time) { m_backup_interval_textinput->GetTextCtrl()->SetValue(m_backup_interval_def); }

            if (m_iot_environment_def == ENV_DEV_HOST) {
                on_select_radio("dev_host");
            } else if (m_iot_environment_def == ENV_QAT_HOST) {
                on_select_radio("qa_host");
            } else if (m_iot_environment_def == ENV_PRE_HOST) {
                on_select_radio("pre_host");
            } else if (m_iot_environment_def == ENV_PRODUCT_HOST) {
                on_select_radio("product_host");
            }

            break;
        }

        case wxID_YES: {
            // bbs  domain changed
            auto param = get_select_radio(1);

            std::map<wxString, wxString> iot_environment_map;
            iot_environment_map["dev_host"] = ENV_DEV_HOST;
            iot_environment_map["qa_host"]  = ENV_QAT_HOST;
            iot_environment_map["pre_host"] = ENV_PRE_HOST;
            iot_environment_map["product_host"] = ENV_PRODUCT_HOST;

            //if (iot_environment_map[param] != m_iot_environment_def) {
            if (true) {
                NetworkAgent* agent = wxGetApp().getAgent();
                if (param == "dev_host") {
                    app_config->set("iot_environment", ENV_DEV_HOST);
                }
                else if (param == "qa_host") {
                    app_config->set("iot_environment", ENV_QAT_HOST);
                }
                else if (param == "pre_host") {
                    app_config->set("iot_environment", ENV_PRE_HOST);
                }
                else if (param == "product_host") {
                    app_config->set("iot_environment", ENV_PRODUCT_HOST);
                }



                AppConfig* config = GUI::wxGetApp().app_config;
                std::string country_code = config->get_country_code();
                if (agent) {
                    wxGetApp().request_user_logout();
                    agent->set_country_code(country_code);
                }
                ConfirmBeforeSendDialog confirm_dlg(this, wxID_ANY, _L("Warning"), ConfirmBeforeSendDialog::ButtonStyle::ONLY_CONFIRM);
                confirm_dlg.update_text(_L("Switch cloud environment, Please login again!"));
                confirm_dlg.on_show();
            }

            // bbs  backup
            //app_config->set("backup_interval", std::string(m_backup_interval_time.mb_str()));
            app_config->save();
            Slic3r::set_backup_interval(boost::lexical_cast<long>(app_config->get("backup_interval")));

            this->Close();
            break;
        }
        }
    });


    bSizer->Add(enable_ssl_for_mqtt, 0, wxTOP, FromDIP(3));
    bSizer->Add(enable_ssl_for_ftp, 0, wxTOP, FromDIP(3));
    bSizer->Add(item_internal_developer, 0, wxTOP, FromDIP(3));
    bSizer->Add(title_log_level, 0, wxTOP| wxEXPAND, FromDIP(20));
    bSizer->Add(loglevel_combox, 0, wxTOP, FromDIP(3));
    bSizer->Add(title_host, 0, wxTOP| wxEXPAND, FromDIP(20));
    bSizer->Add(debug_button, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(15));

    page->SetSizer(bSizer);
    page->Layout();
    bSizer->Fit(page);
    return page;
}

void PreferencesDialog::on_select_radio(std::string param)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    auto                     groupid = 0;

    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_param_name == param) groupid = rs->m_groupid;
        it = it->GetNext();
    }

    it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_param_name == param) rs->m_radiobox->SetValue(true);
        if (rs->m_groupid == groupid && rs->m_param_name != param) rs->m_radiobox->SetValue(false);
        it = it->GetNext();
    }
}

wxString PreferencesDialog::get_select_radio(int groupid)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_radiobox->GetValue()) { return rs->m_param_name; }
        it = it->GetNext();
    }

    return wxEmptyString;
}

void PreferencesDialog::OnSelectRadio(wxMouseEvent &event)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    auto                     groupid = 0;

    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_radiobox->GetId() == event.GetId()) groupid = rs->m_groupid;
        it = it->GetNext();
    }

    it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_radiobox->GetId() == event.GetId()) rs->m_radiobox->SetValue(true);
        if (rs->m_groupid == groupid && rs->m_radiobox->GetId() != event.GetId()) rs->m_radiobox->SetValue(false);
        it = it->GetNext();
    }
}

void PreferencesDialog::notify_preferences_changed()
{
    if(!app_config)
        return;

    std::vector<wxString> prefs;
    wxString strlang = wxGetApp().current_language_code_safe();
    std::string country_code = app_config->get("region");
    std::string use_inches   = app_config->get("use_inches");
    std::string syncPresetEnabled = app_config->get("sync_user_preset") == "true" ? "1" : "0";

    prefs.push_back(strlang);
    prefs.push_back(wxString(country_code));
    prefs.push_back(wxString(use_inches));
    prefs.push_back(wxString(syncPresetEnabled));

    if(Slic3r::GUI::wxGetApp().mainframe->m_webview)
    {
        Slic3r::GUI::wxGetApp().mainframe->m_webview->sync_preferences(prefs);
    }
    

}

void PreferencesDialog::notify_sync_user_preset_changed()
{
    if (!app_config)
        return;

    std::vector<wxString> prefs;
    std::string           syncPresetEnabled = app_config->get("sync_user_preset") == "true" ? "1" : "0";

    prefs.push_back(wxString(syncPresetEnabled));

    if (Slic3r::GUI::wxGetApp().mainframe->m_webview) {
        Slic3r::GUI::wxGetApp().mainframe->m_webview->sync_user_preset(prefs);
    }
}


}} // namespace Slic3r::GUI
