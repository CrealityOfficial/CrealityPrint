#include "ReleaseNote.hpp"
#include "Widgets/DialogRaster.hpp"
#include "Widgets/DialogScroll.hpp"
#include "I18N.hpp"

#include "libslic3r/GlobalConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Thread.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Preview.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "Widgets/ProgressDialog.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/StaticBox.hpp"
#include "Widgets/WebView.hpp"
#include "Jobs/BoostThreadWorker.hpp"
#include "Jobs/PlaterWorker.hpp"

#include "slic3r/GUI//Widgets/AMSControl.hpp"

#include <wx/regex.h>
#include <wx/progdlg.h>
#include <wx/clipbrd.h>
#include <wx/dcgraph.h>
#include <wx/dcclient.h>
#include <wx/stdpaths.h>
#include <wx/filename.h>
#include <wx/dir.h>
#include <miniz.h>
#include <algorithm>
#include "Plater.hpp"
#include "BitmapCache.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/common_header/common_header.h"
#include <boost/log/trivial.hpp>
namespace Slic3r { namespace GUI {

wxDEFINE_EVENT(EVT_SECONDARY_CHECK_CONFIRM, wxCommandEvent);
wxDEFINE_EVENT(EVT_SECONDARY_CHECK_CANCEL, wxCommandEvent);
wxDEFINE_EVENT(EVT_SECONDARY_CHECK_DONE, wxCommandEvent);
wxDEFINE_EVENT(EVT_SECONDARY_CHECK_RESUME, wxCommandEvent);
wxDEFINE_EVENT(EVT_LOAD_VAMS_TRAY, wxCommandEvent);
wxDEFINE_EVENT(EVT_CHECKBOX_CHANGE, wxCommandEvent);
wxDEFINE_EVENT(EVT_ENTER_IP_ADDRESS, wxCommandEvent);
wxDEFINE_EVENT(EVT_CLOSE_IPADDRESS_DLG, wxCommandEvent);
wxDEFINE_EVENT(EVT_CHECK_IP_ADDRESS_FAILED, wxCommandEvent);
wxDEFINE_EVENT(EVT_SECONDARY_CHECK_RETRY, wxCommandEvent);
wxDEFINE_EVENT(EVT_PRINT_ERROR_STOP, wxCommandEvent);
wxDEFINE_EVENT(EVT_UPDATE_NOZZLE, wxCommandEvent);
wxDEFINE_EVENT(EVT_JUMP_TO_HMS, wxCommandEvent);
wxDEFINE_EVENT(EVT_JUMP_TO_LIVEVIEW, wxCommandEvent);

namespace {
// These notice bodies are native labels in a scrolled panel. Leave the
// separate WebView-based version window and its content untouched.
void set_notice_text(Label* label, const wxString& text, int width_dip, bool warning = false)
{
    wxClientDC dc(label);
    dc.SetFont(label->GetFont());
    wxString wrapped;
    const int width = label->FromDIP(width_dip);
    const wxSize extent = Label::split_lines(dc, width - label->FromDIP(4), text, wrapped);
    label->SetLabelText(wrapped);
    label->SetForegroundColour(warning ? wxColour("#E88120") : DialogStyle::Text());
    label->SetBackgroundColour(DialogStyle::Surface());
    label->SetMinSize(wxSize(width, extent.y + label->FromDIP(2)));
}

wxScrolledWindow* add_notice_body(wxDialog* owner, wxSizer& layout)
{
    auto* body = new DialogStyle::ScrollView(owner, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxVSCROLL);
    body->SetScrollRate(0, owner->FromDIP(10));
    body->SetBackgroundColour(DialogStyle::Surface());
    body->SetSizer(new wxBoxSizer(wxVERTICAL));
    layout.Add(DialogStyle::ScrollArea(*body), 1, wxEXPAND | wxALL, owner->FromDIP(20));
    return body;
}

void fit_notice_body(wxDialog* dialog, wxScrolledWindow* body, int width_dip = 400)
{
    const int height = body->GetSizer()->GetMinSize().y;
    body->SetMinSize(wxSize(dialog->FromDIP(width_dip), std::clamp(height, dialog->FromDIP(32), dialog->FromDIP(340))));
    dialog->Fit();
    dialog->Layout();
    body->FitInside();
    body->Scroll(0, 0);
    body->Layout();
}

wxCheckBox* add_notice_checkbox(wxDialog* owner, wxSizer& layout, bool& value)
{
    auto* box = new wxCheckBox(owner, wxID_ANY, _L("Don't show again"));
    box->SetBackgroundColour(DialogStyle::Surface());
    box->SetForegroundColour(DialogStyle::Text());
    box->SetFont(Label::Body_14);
    box->Bind(wxEVT_CHECKBOX, [&value](wxCommandEvent& event) { value = event.IsChecked(); });
    layout.Add(box, 0, wxLEFT | wxRIGHT | wxBOTTOM, owner->FromDIP(20));
    return box;
}

struct NoticeActions
{
    wxPanel* panel;
    wxBoxSizer* row = new wxBoxSizer(wxHORIZONTAL);

    NoticeActions(wxDialog* owner, wxSizer& layout) : panel(new wxPanel(owner))
    {
        DialogStyle::StyleFooter(*panel);
        row->AddStretchSpacer();
        layout.Add(panel, 0, wxEXPAND);
    }

    Button* add(const wxString& title, bool primary = false, int id = wxID_ANY)
    {
        auto* button = new Button(panel, title, wxEmptyString, 0, 0, id);
        DialogStyle::StyleAction(*button, primary);
        row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, panel->FromDIP(8));
        return button;
    }

    void finish() { DialogStyle::SetFooterActions(*panel, row, 12); }
};
} // namespace

ReleaseNoteDialog::ReleaseNoteDialog(Plater *plater /*= nullptr*/)
    : DPIDialog(static_cast<wxWindow *>(wxGetApp().mainframe), wxID_ANY, _L("Release Note"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    SetBackgroundColour(DialogStyle::Surface());
    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_text_up_info = new Label(this, Label::Head_16, wxEmptyString);
    layout->Add(m_text_up_info, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, FromDIP(20));
    m_text_up_subInfo = new Label(this, Label::Body_14, wxEmptyString);
    m_text_up_subInfo->SetForegroundColour(DialogStyle::Text());
    layout->Add(m_text_up_subInfo, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(20));
    m_vebview_release_note = add_notice_body(this, *layout);
    NoticeActions actions(this, *layout);
    actions.add(_L("Close"), false, wxID_CANCEL)->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    actions.finish();
    SetSizer(layout);
    fit_notice_body(this, m_vebview_release_note, 520);
    CentreOnParent();
}

ReleaseNoteDialog::~ReleaseNoteDialog() {}


void ReleaseNoteDialog::on_dpi_changed(const wxRect &suggested_rect)
{
}

void ReleaseNoteDialog::update_release_note(wxString release_note, std::string version)
{
    set_notice_text(m_text_up_info, wxString::Format(_L("version %s update information :"), version), 520);
    m_vebview_release_note->GetSizer()->Clear(true);
    auto* note = new Label(m_vebview_release_note, Label::Body_14, wxEmptyString);
    set_notice_text(note, release_note, 500);
    m_vebview_release_note->GetSizer()->Add(note);
    fit_notice_body(this, m_vebview_release_note, 520);
    CentreOnParent();
}

UpdatePluginDialog::UpdatePluginDialog(wxWindow* parent /*= nullptr*/)
    : DPIDialog(static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("Network plug-in update"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    SetBackgroundColour(DialogStyle::Surface());
    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_text_up_info = new Label(this, Label::Head_16, wxEmptyString);
    layout->Add(m_text_up_info, 0, wxEXPAND | wxTOP | wxLEFT | wxRIGHT, FromDIP(20));
    m_text_up_info->Hide();
    m_vebview_release_note = add_notice_body(this, *layout);
    m_vebview_release_note->Hide();
    operation_tips = new Label(this, Label::Body_14, wxEmptyString);
    set_notice_text(operation_tips, _L("Click OK to update the Network plug-in when Creality Print launches next time."), 432);
    layout->Add(operation_tips, 0, wxEXPAND | wxALL, FromDIP(20));
    NoticeActions actions(this, *layout);
    actions.add(_L("Cancel"), false, wxID_NO)->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_NO); });
    actions.add(_L("OK"), true, wxID_OK)->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    actions.finish();
    SetSizer(layout);
    Fit();
    CentreOnParent();
}

UpdatePluginDialog::~UpdatePluginDialog() {}


void UpdatePluginDialog::on_dpi_changed(const wxRect& suggested_rect)
{
}

void UpdatePluginDialog::update_info(std::string json_path)
{
    std::string version_str, description_str;
    wxString version;
    wxString description;

    try {
        boost::nowide::ifstream ifs(json_path);
        json j;
        ifs >> j;

        version_str = j["version"];
        description_str = j["description"];
    }
    catch (nlohmann::detail::parse_error& err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << json_path << " got a nlohmann::detail::parse_error, reason = " << err.what();
        return;
    }

    version = from_u8(version_str);
    description = from_u8(description_str);

    set_notice_text(m_text_up_info, wxString::Format(_L("A new Network plug-in(%s) available, Do you want to install it?"), version), 432);
    m_text_up_info->Show();
    m_vebview_release_note->GetSizer()->Clear(true);
    m_vebview_release_note->Show(!description.empty());
    if (!description.empty()) {
        auto* note = new Label(m_vebview_release_note, Label::Body_14, wxEmptyString);
        set_notice_text(note, description, 412);
        m_vebview_release_note->GetSizer()->Add(note);
    }
    fit_notice_body(this, m_vebview_release_note, 432);
    CentreOnParent();
}

CustomScrolledWindow::CustomScrolledWindow(wxWindow* parent,
                     wxWindowID     id,
                     const wxPoint& pos,
                     const wxSize&  size,
                     long           style)
    : wxScrolledWindow(parent, id, pos, size, style)
{}
void CustomScrolledWindow::OnDraw(wxDC& dc)
{
    // 先调用基类的绘制
    // wxScrolledWindow::OnDraw(dc);

    // 自定义滚动条绘制
    wxRect rect = GetClientRect();

    // 绘制垂直滚动条
    if (HasScrollbar(wxVERTICAL)) {
        int thumbPos  = GetScrollThumb(wxVERTICAL);
        int thumbSize = GetScrollThumb(wxVERTICAL);
        int range     = GetScrollRange(wxVERTICAL);

        // 计算滚动条位置和大小
        int scrollWidth  = FromDIP(8);
        int scrollX      = rect.GetRight() - scrollWidth;
        int scrollHeight = rect.GetHeight();

        // 绘制滚动条背景
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxColour(220, 220, 220));
        dc.DrawRectangle(scrollX, 0, scrollWidth, scrollHeight);

        // 绘制滚动条滑块
        if (range > 0) {
            int thumbHeight = (scrollHeight * thumbSize) / range;
            thumbHeight     = wxMax(thumbHeight, FromDIP(20)); // 最小高度
            int thumbY      = (scrollHeight * thumbPos) / range;

            dc.SetBrush(wxColour(150, 150, 150));
            dc.DrawRoundedRectangle(scrollX, thumbY, scrollWidth, thumbHeight, FromDIP(4));
        }
    }
}

UpdateVersionDialog::UpdateVersionDialog(wxWindow *parent)
    : DPIWebDialog(parent, wxID_ANY, _L("New version of Creality Print"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX| wxRESIZE_BORDER)
{
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
    SetBackgroundColour(*wxWHITE);
    wxBoxSizer *m_sizer_main = new wxBoxSizer(wxVERTICAL);
    auto        m_line_top   = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    m_line_top->SetBackgroundColour(wxColour(166, 169, 170));

    wxBoxSizer* m_sizer_body  = new wxBoxSizer(wxHORIZONTAL);
    wxBoxSizer *m_sizer_right = new wxBoxSizer(wxVERTICAL);

    m_text_up_info = new Label(this, Label::Head_20, wxEmptyString, LB_AUTO_WRAP);
    m_text_up_info->SetForegroundColour(wxColour(0x26, 0x2E, 0x30));
    wxFont existingFont = m_text_up_info->GetFont();
    existingFont.SetWeight(wxFONTWEIGHT_MEDIUM);
    m_text_up_info->SetFont(existingFont);

    m_text_up_subInfo = new Label(this, Label::Body_14, wxEmptyString, LB_AUTO_WRAP);
    m_text_up_subInfo->SetForegroundColour(wxColour(0x26, 0x2E, 0x30));
    existingFont = m_text_up_subInfo->GetFont();
    existingFont.SetWeight(wxFONTWEIGHT_BOLD);
    m_text_up_subInfo->SetFont(existingFont);

    m_simplebook_release_note = new wxSimplebook(this);
    //m_simplebook_release_note->SetSize(wxSize(FromDIP(560), FromDIP(430)));
    //m_simplebook_release_note->SetMinSize(wxSize(FromDIP(560), FromDIP(430)));
    m_simplebook_release_note->SetBackgroundColour(wxColour(0xF8, 0xF8, 0xF8));

    m_scrollwindows_release_note = new wxScrolledWindow(m_simplebook_release_note, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
    m_scrollwindows_release_note->SetScrollRate(5, 5);
    m_scrollwindows_release_note->SetBackgroundColour(wxColour(0xF8, 0xF8, 0xF8));

    //webview
    m_vebview_release_note = CreateTipView(m_simplebook_release_note);
    m_vebview_release_note->SetBackgroundColour(wxColour(0xF8, 0xF8, 0xF8));
    m_vebview_release_note->SetSize(wxSize(FromDIP(660), FromDIP(430)));
    m_vebview_release_note->SetMinSize(wxSize(FromDIP(660), FromDIP(430)));
    m_vebview_release_note->Bind(wxEVT_WEBVIEW_NEWWINDOW, [this](wxWebViewEvent& e) {
        m_vebview_release_note->LoadURL(e.GetURL());
        e.Veto();
    });
    //m_vebview_release_note->SetMaxSize(wxSize(FromDIP(560), FromDIP(430)));
    //m_vebview_release_note->Bind(wxEVT_WEBVIEW_NAVIGATING,[=](wxWebViewEvent& event){
    //    static bool load_url_first = false;
    //    if(load_url_first){
    //        // Orca: not used in Creality Print
    //        // wxLaunchDefaultBrowser(url_line);
    //        event.Veto();
    //    }else{
    //        load_url_first = true;
    //    }

    //});

	fs::path ph(data_dir());
	ph /= "resources/tooltip/releasenote.html";
	if (!fs::exists(ph)) {
		ph = resources_dir();
		ph /= "tooltip/releasenote.html";
	}
	auto url = ph.string();
	std::replace(url.begin(), url.end(), '\\', '/');
	url = "file:///" + url;
    m_vebview_release_note->LoadURL(from_u8(url));

    m_simplebook_release_note->AddPage(m_scrollwindows_release_note, wxEmptyString, false);
    m_simplebook_release_note->AddPage(m_vebview_release_note, wxEmptyString, false);

    wxPanel* btnsBg       = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(40)));
    btnsBg->SetSize(wxSize(-1, FromDIP(40)));
    btnsBg->SetMinSize(wxSize(-1, FromDIP(40)));
    btnsBg->SetBackgroundColour(m_simplebook_release_note->GetBackgroundColour());
    auto sizer_button = new wxBoxSizer(wxHORIZONTAL);
    btnsBg->SetSizer(sizer_button);

    m_bitmap_open_in_browser = new wxStaticBitmap(btnsBg, wxID_ANY, create_scaled_bitmap("open_in_browser", this, 14), wxDefaultPosition,
                                                  wxDefaultSize, 0);
    m_link_open_in_browser   = new wxHyperlinkCtrl(btnsBg, wxID_ANY, _L("Open in browser"), "", wxDefaultPosition, wxDefaultSize,
                                                   wxHL_ALIGN_LEFT);
    m_link_open_in_browser->SetFont(Label::Body_14);
    
    StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(18, 162, 76), StateColor::Pressed), std::pair<wxColour, int>(wxColour(40, 210, 100), StateColor::Hovered),
                            std::pair<wxColour, int>(wxColour(21, 191, 89), StateColor::Normal));

    StateColor btn_bg_white(std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed), std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Hovered),
                            std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));

    m_button_download = new Button(btnsBg, _L("Download"));
    m_button_download->SetBackgroundColor(btn_bg_green);
    m_button_download->SetTextColor(wxColour(255, 255, 255));
    m_button_download->SetBorderColor(wxColour(38, 46, 48));
    m_button_download->SetFont(Label::Body_12);
    m_button_download->SetSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_download->SetMinSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_download->SetCornerRadius(FromDIP(4));

    m_button_download->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        // For minor updates, use local hot update process
        if (!m_is_major_update) {
            // Use saved update packages directly
            if (!wxGetApp().m_update_packages.empty()) {
                wxGetApp().process_update_packages(wxGetApp().m_update_packages, 
                                                   wxGetApp().m_update_version, 
                                                   wxGetApp().m_update_base_package_name,
                                                   wxGetApp().m_update_file_url,
                                                   true, 1);
            }
            EndModal(wxID_NO);
            return;
        } else {
            // For major updates, use original online update process
            EndModal(wxID_YES);
        }
    });

    m_button_skip_version = new Button(btnsBg, _L("Skip this Version"));
    m_button_skip_version->SetBackgroundColor(btn_bg_white);
    m_button_skip_version->SetBorderColor(wxColour(38, 46, 48));
    m_button_skip_version->SetFont(Label::Body_12);
    m_button_skip_version->SetSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_skip_version->SetMinSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_skip_version->SetCornerRadius(FromDIP(4));

    m_button_skip_version->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) { 
        wxGetApp().set_skip_version(true);
        EndModal(wxID_NO);
    });

    m_cb_stable_only = new CheckBox(btnsBg);
    m_cb_stable_only->SetValue(wxGetApp().app_config->get_bool("check_stable_update_only"));
    m_cb_stable_only->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
        wxGetApp().app_config->set_bool("check_stable_update_only", m_cb_stable_only->GetValue());
        e.Skip();
    });

    auto stable_only_label = new Label(btnsBg, _L("Check for stable updates only"));
    stable_only_label->SetForegroundColour(wxColour(38, 46, 48));
    stable_only_label->SetFont(Label::Body_14);
    m_cb_stable_only->Hide();
    stable_only_label->Hide();

    m_button_cancel = new Button(btnsBg, _L("Cancel"));
    m_button_cancel->SetBackgroundColor(btn_bg_white);
    m_button_cancel->SetBorderColor(wxColour(38, 46, 48));
    m_button_cancel->SetFont(Label::Body_12);
    m_button_cancel->SetSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_cancel->SetMinSize(wxSize(FromDIP(72), FromDIP(26)));
    m_button_cancel->SetCornerRadius(FromDIP(4));

    m_button_cancel->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        EndModal(wxID_NO);
    });

    m_sizer_main->Add(m_line_top, 0, wxEXPAND | wxBOTTOM, 0);
    
    sizer_button->Add(m_bitmap_open_in_browser, 0, wxALIGN_CENTER | wxLEFT, FromDIP(7));
    sizer_button->Add(m_link_open_in_browser, 0, wxALIGN_CENTER | wxLEFT, FromDIP(3));
    //sizer_button->Add(m_remind_choice, 0, wxALL | wxEXPAND, FromDIP(5));
    sizer_button->Add(stable_only_label, 0, wxALIGN_CENTRE_VERTICAL | wxLEFT, FromDIP(16));
    sizer_button->Add(m_cb_stable_only, 0, wxALIGN_CENTRE_VERTICAL | wxLEFT, FromDIP(5));
    sizer_button->AddStretchSpacer();
    sizer_button->Add(m_button_cancel, 0, wxALIGN_CENTRE_VERTICAL| wxALL, FromDIP(5));
    sizer_button->Add(m_button_skip_version, 0, wxALIGN_CENTRE_VERTICAL | wxALL, FromDIP(5));
    sizer_button->Add(m_button_download, 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(5));

    //std::string lang = GlobalConfig::getInstance()->getCurrentLanguage();
    //wxString    externUrl;
    //if (lang == "zh_CN") {
    //    externUrl = "https://wiki.creality.com/zh/software/6-0/release-notes-6-x-x";
    //} else {
    //    externUrl = "https://wiki.creality.com/en/software/6-0/release-notes-6-x-x";
    //}

    //wxHyperlinkCtrl* link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Check out the release notes to learn more."), externUrl, wxDefaultPosition,
    //                                            wxDefaultSize,
    //                                            wxHL_ALIGN_LEFT);
    //link->SetVisitedColour(wxColour(0, 0, 255));
    //link->SetFont(Label::Body_14);

    //wxFont font = link->GetFont();
    //font.SetUnderlined(false);
    //link->SetFont(font);
    //link->SetNormalColour(wxColour(255, 0, 0));
    //link->SetVisitedColour(wxColour(255, 0, 0));

    m_sizer_right->Add(m_text_up_info, 0, wxEXPAND | wxTOP, FromDIP(0));
    m_sizer_right->Add(m_text_up_subInfo, 0, wxEXPAND | wxBOTTOM, FromDIP(0));
    m_sizer_right->Add(m_simplebook_release_note, 1, wxEXPAND | wxRIGHT, 0);
    //m_sizer_right->Add(link, 0, wxEXPAND | wxTOP, FromDIP(10));
    m_sizer_right->Add(btnsBg, 0, wxEXPAND | wxBOTTOM | wxLEFT | wxRIGHT, FromDIP(0));
    //m_sizer_right->Add(sizer_button, 0, wxEXPAND | wxRIGHT, FromDIP(20));
    //m_sizer_body->Add(m_brand, 0, wxTOP|wxRIGHT|wxLEFT, FromDIP(15));
    
    //m_sizer_main->Add(m_sizer_right, 2, wxEXPAND | wxALL, 16);
    //m_sizer_right->Add(btnsBg, 0, wxEXPAND, 0);
    //m_sizer_body->Add(0, 0, 0, wxRIGHT, 0);
    m_sizer_body->Add(m_sizer_right, 1, wxBOTTOM | wxEXPAND, FromDIP(8));
    m_sizer_main->Add(m_sizer_body, 1, wxEXPAND, 0);
    m_sizer_main->Add(0, 0, 0, wxBOTTOM, 10);

    SetSizer(m_sizer_main);
    Layout();
    Fit();

    // Ensure dialog fits on screen and set specific size for 1980*1080 resolution
    wxSize screen_size = wxGetDisplaySize();
    wxSize dialog_size = GetSize();
    
    // Ensure dialog fits on screen
    if (dialog_size.x > screen_size.x * 0.8) {
        dialog_size.x = static_cast<int>(screen_size.x * 0.8);
    }
    if (dialog_size.y > screen_size.y * 0.7) {
        dialog_size.y = static_cast<int>(screen_size.y * 0.7);
    }
    
    SetSize(dialog_size);
    SetMinSize(dialog_size);

    Centre(wxBOTH);
    wxGetApp().UpdateDlgDarkUI(this);
}

UpdateVersionDialog::~UpdateVersionDialog() {}


wxWebView* UpdateVersionDialog::CreateTipView(wxWindow* parent)
{
	wxWebView* tipView = WebView::CreateWebView(parent, "");
	tipView->Bind(wxEVT_WEBVIEW_LOADED, &UpdateVersionDialog::OnLoaded, this);
	tipView->Bind(wxEVT_WEBVIEW_NAVIGATED, &UpdateVersionDialog::OnTitleChanged, this);
	tipView->Bind(wxEVT_WEBVIEW_ERROR, &UpdateVersionDialog::OnError, this);
	return tipView;
}

void UpdateVersionDialog::isUser(bool isUser) 
{ 
    m_button_skip_version->Show(!isUser); 
}

void UpdateVersionDialog::set_update_info(bool is_major_update, const std::string& version_str, const std::string& update_url)
{
    m_is_major_update = is_major_update;
    m_version_str = version_str;
    m_update_url = update_url;
}

void UpdateVersionDialog::OnLoaded(wxWebViewEvent& event)
{
    event.Skip();
}

void UpdateVersionDialog::OnTitleChanged(wxWebViewEvent& event)
{
    //ShowReleaseNote();
    event.Skip();
}
void UpdateVersionDialog::OnError(wxWebViewEvent& event)
{
    event.Skip();
}

static std::string url_encode(const std::string& value) {
	std::ostringstream escaped;
	escaped.fill('0');
	escaped << std::hex;
	for (std::string::const_iterator i = value.begin(), n = value.end(); i != n; ++i) {
		std::string::value_type c = (*i);

		// Keep alphanumeric and other accepted characters intact
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			escaped << c;
			continue;
		}

		// Any other characters are percent-encoded
		escaped << std::uppercase;
		escaped << '%' << std::setw(2) << int((unsigned char)c);
		escaped << std::nouppercase;
	}
	return escaped.str();
}

bool UpdateVersionDialog::ShowReleaseNote(std::string content)
{
	auto script = "window.showMarkdown('" + url_encode(content) + "', true);";
    RunScript(script);
    return true;
}

void UpdateVersionDialog::RunScript(std::string script)
{
    WebView::RunScript(m_vebview_release_note, script);
    script.clear();
}

void UpdateVersionDialog::on_dpi_changed(const wxRect &suggested_rect) {
    m_button_download->Rescale();
    m_button_skip_version->Rescale();
    m_button_cancel->Rescale();
}

std::vector<std::string> UpdateVersionDialog::splitWithStl(std::string str,std::string pattern)
{
    std::string::size_type pos;
    std::vector<std::string> result;
    str += pattern;
    int size = str.size();
    for (int i = 0; i < size; i++)
    {
        pos = str.find(pattern, i);
        if (pos < size)
        {
            std::string s = str.substr(i, pos - i);
            result.push_back(s);
            i = pos + pattern.size() - 1;
        }
    }
    return result;
}

void UpdateVersionDialog::update_version_info(wxString release_note, wxString version)
{
    //bbs check whether the web display is used
    bool use_web_link       = false;
    url_line                = "";
    auto split_array        = splitWithStl(into_u8(release_note), "##");

    if (split_array.size() >= 2) {
        for (auto i = 0; i < split_array.size(); i++) {
            std::string url = split_array[i];
            if (std::strstr(url.c_str(), "release-notes") != NULL && std::strstr(url.c_str(), "https://") != NULL) {
                use_web_link = true;
                url_line = url;
                break;
            }
        }
    }


    if (use_web_link) {
        //m_brand->Hide();
        m_text_up_info->Hide();
        m_text_up_subInfo->Hide(); 
        m_simplebook_release_note->SetSelection(1);
        m_vebview_release_note->LoadURL(from_u8(url_line));
        m_link_open_in_browser->SetURL(url_line);
    }
    else {
        m_bitmap_open_in_browser->Hide();
        m_link_open_in_browser->Hide();
        //m_simplebook_release_note->SetMaxSize(wxSize(FromDIP(560), FromDIP(430)));
        auto current_version = _L("Creality Print ") + " V" + std::string(CREALITYPRINT_VERSION) + " " + get_vertion_type();

        m_simplebook_release_note->SetSelection(0);
        m_text_up_info->SetLabel(wxString::Format(_L("New version found: %s, it's recommended to update"), version));
        if(m_text_up_subInfo)
            m_text_up_subInfo->SetLabel(wxString::Format(_L("Current version: %s"), current_version));
        wxBoxSizer* sizer_text_release_note = new wxBoxSizer(wxVERTICAL);
        auto        m_staticText_release_note = new ::Label(m_scrollwindows_release_note, release_note);

        wxSize      size                      = m_scrollwindows_release_note->GetSize();
        m_staticText_release_note->SetMinSize(wxSize(size.GetWidth() - FromDIP(70), -1));
        m_staticText_release_note->SetMaxSize(wxSize(size.GetWidth() - FromDIP(70), -1));
        m_staticText_release_note->Wrap(size.GetWidth() - FromDIP(70));

        sizer_text_release_note->Add(m_staticText_release_note, 0, wxALL, 5);
        m_scrollwindows_release_note->SetSizer(sizer_text_release_note);
        m_scrollwindows_release_note->Layout();
        m_scrollwindows_release_note->Fit();
        
        // Ensure dialog fits on screen
        wxSize screen_size = wxGetDisplaySize();
        wxSize dialog_size(FromDIP(720), FromDIP(680));
        
        if (dialog_size.x > screen_size.x * 0.8) {
            dialog_size.x = static_cast<int>(screen_size.x * 0.8);
        }
        if (dialog_size.y > screen_size.y * 0.7) {
            dialog_size.y = static_cast<int>(screen_size.y * 0.7);
        }
        
        SetMinSize(dialog_size);
        SetMaxSize(dialog_size);
        SetSize(dialog_size);
        Centre(wxBOTH);
    }

    wxGetApp().UpdateDlgDarkUI(this);
    Layout();
    Fit();
}

SecondaryCheckDialog::SecondaryCheckDialog(wxWindow* parent, wxWindowID id, const wxString& title, enum ButtonStyle btn_style, const wxPoint& pos, const wxSize& size, long style, bool not_show_again_check)
    :DPIDialog(parent, id, title, pos, size, style)
{
    SetBackgroundColour(DialogStyle::Surface());
    m_sizer_main = new wxBoxSizer(wxVERTICAL);
    m_vebview_release_note = add_notice_body(this, *m_sizer_main);
    m_show_again_checkbox = not_show_again_check ? add_notice_checkbox(this, *m_sizer_main, not_show_again) : nullptr;
    NoticeActions actions(this, *m_sizer_main);
    m_button_cancel = actions.add(_L("Cancel"), false, wxID_CANCEL);
    m_button_fn = actions.add(_L("Done"));
    m_button_resume = actions.add(_L("resume"));
    m_button_retry = actions.add(_L("Retry"), false, wxID_RETRY);
    m_button_ok = actions.add(_L("Confirm"), true, wxID_OK);
    const auto send = [this](wxEventType type, int id) {
        wxCommandEvent event(type, id);
        event.SetEventObject(this);
        GetEventHandler()->ProcessEvent(event);
        on_hide();
    };
    m_button_ok->Bind(wxEVT_BUTTON, [this, send](wxCommandEvent&) { send(EVT_SECONDARY_CHECK_CONFIRM, GetId()); });
    m_button_retry->Bind(wxEVT_BUTTON, [this, send](wxCommandEvent&) { send(EVT_SECONDARY_CHECK_RETRY, GetId()); });
    m_button_cancel->Bind(wxEVT_BUTTON, [send](wxCommandEvent&) { send(EVT_SECONDARY_CHECK_CANCEL, 0); });
    m_button_fn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { post_event(wxCommandEvent(EVT_SECONDARY_CHECK_DONE)); });
    m_button_resume->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { post_event(wxCommandEvent(EVT_SECONDARY_CHECK_RESUME)); });
    actions.finish();
    SetSizer(m_sizer_main);
    update_title_style(title, btn_style, parent);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { on_hide(); });
    fit_notice_body(this, m_vebview_release_note);
    CentreOnParent();
}

void SecondaryCheckDialog::post_event(wxCommandEvent&& event)
{
    if (event_parent) {
        event.SetString("");
        event.SetEventObject(event_parent);
        wxPostEvent(event_parent, event);
        event.Skip();
    }
}

void SecondaryCheckDialog::update_text(wxString text)
{
    if (!m_staticText_release_note) {
        m_staticText_release_note = new Label(m_vebview_release_note, Label::Body_14, wxEmptyString);
        m_vebview_release_note->GetSizer()->Add(m_staticText_release_note);
    }
    set_notice_text(m_staticText_release_note, text, 380);
    fit_notice_body(this, m_vebview_release_note);
}

void SecondaryCheckDialog::on_show()
{
    if (!IsShown())
        CentreOnParent();
    Show();
    Raise();
}

void SecondaryCheckDialog::on_hide()
{
    if (m_show_again_checkbox && not_show_again && !show_again_config_text.empty())
        wxGetApp().app_config->set(show_again_config_text, "1");
    if (IsModal())
        EndModal(wxID_CANCEL);
    else
        Hide();
}

void SecondaryCheckDialog::update_title_style(wxString title, SecondaryCheckDialog::ButtonStyle style, wxWindow* parent)
{
    SetTitle(title);
    event_parent = parent;
    m_button_style = style;
    m_button_cancel->Show(style == CONFIRM_AND_CANCEL);
    m_button_fn->Show(style == CONFIRM_AND_DONE || style == DONE_AND_RETRY);
    m_button_retry->Show(style == CONFIRM_AND_RETRY || style == DONE_AND_RETRY);
    m_button_resume->Show(style == CONFIRM_AND_RESUME);
    Fit();
    Layout();
    m_button_ok->GetParent()->Layout();
}

void SecondaryCheckDialog::update_btn_label(wxString ok_btn_text, wxString cancel_btn_text)
{
    m_button_ok->SetLabel(ok_btn_text);
    m_button_cancel->SetLabel(cancel_btn_text);
    rescale();
}

SecondaryCheckDialog::~SecondaryCheckDialog()
{

}

void SecondaryCheckDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    rescale(); 
}

void SecondaryCheckDialog::msw_rescale() { 
    Refresh();
}

void SecondaryCheckDialog::rescale()
{
    for (auto* button : {m_button_ok, m_button_retry, m_button_cancel, m_button_fn, m_button_resume})
        button->Rescale();
    Fit();
    Layout();
    m_button_ok->GetParent()->Layout();
}

PrintErrorDialog::PrintErrorDialog(wxWindow* parent, wxWindowID id, const wxString& title, const wxPoint& pos, const wxSize& size, long style)
    :DPIDialog(parent, id, title, pos, size, style)
{
    SetBackgroundColour(DialogStyle::Surface());
    m_sizer_main = new wxBoxSizer(wxVERTICAL);
    m_vebview_release_note = add_notice_body(this, *m_sizer_main);
    auto* content = m_vebview_release_note->GetSizer();
    m_error_prompt_pic_static = new wxStaticBitmap(m_vebview_release_note, wxID_ANY, wxNullBitmap);
    m_error_prompt_pic_static->SetMinSize(FromDIP(wxSize(320, 180)));
    content->Add(m_error_prompt_pic_static, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, FromDIP(12));
    m_error_prompt_pic_static->Hide();
    m_staticText_release_note = new Label(m_vebview_release_note, Label::Body_14, wxEmptyString);
    content->Add(m_staticText_release_note);

    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    m_sizer_button = new wxBoxSizer(wxVERTICAL);
    DialogStyle::SetFooterActions(*footer, m_sizer_button);
    m_sizer_main->Add(footer, 0, wxEXPAND);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { on_hide(); });
    Bind(wxEVT_WEBREQUEST_STATE, &PrintErrorDialog::on_webrequest_state, this);
    SetSizer(m_sizer_main);
    fit_notice_body(this, m_vebview_release_note);
    CentreOnParent();
}

void PrintErrorDialog::post_event(wxCommandEvent&& event)
{
    if (event_parent) {
        event.SetString("");
        event.SetEventObject(event_parent);
        wxPostEvent(event_parent, event);
        event.Skip();
    }
}

void PrintErrorDialog::on_webrequest_state(wxWebRequestEvent& evt)
{
    BOOST_LOG_TRIVIAL(trace) << "monitor: monitor_panel web request state = " << evt.GetState();
    switch (evt.GetState()) {
    case wxWebRequest::State_Completed: {
            wxImage img(*evt.GetResponse().GetStream());
            wxImage resize_img = img.Scale(FromDIP(320), FromDIP(180), wxIMAGE_QUALITY_HIGH);
            wxBitmap error_prompt_pic = resize_img;
            m_error_prompt_pic_static->SetBitmap(error_prompt_pic);
            Layout();
            Fit();

        break;
    }
    case wxWebRequest::State_Failed:
    case wxWebRequest::State_Cancelled:
    case wxWebRequest::State_Unauthorized: {
        m_error_prompt_pic_static->SetBitmap(wxBitmap());
        break;
    }
    case wxWebRequest::State_Active:
    case wxWebRequest::State_Idle: break;
    default: break;
    }
}

void PrintErrorDialog::update_text_image(wxString text, wxString image_url)
{
    set_notice_text(m_staticText_release_note, text, 380);
    if (!image_url.empty()) {
        web_request = wxWebSession::GetDefault().CreateRequest(this, image_url);
        BOOST_LOG_TRIVIAL(trace) << "monitor: create new webrequest, state = " << web_request.GetState() << ", url = " << image_url;
        if (web_request.GetState() == wxWebRequest::State_Idle)
            web_request.Start();
        BOOST_LOG_TRIVIAL(trace) << "monitor: start new webrequest, state = " << web_request.GetState() << ", url = " << image_url;
        m_error_prompt_pic_static->Show();

    }
    else {
        m_error_prompt_pic_static->Hide();
    }
    fit_notice_body(this, m_vebview_release_note);
}

void PrintErrorDialog::on_show()
{
    if (!IsShown())
        CentreOnParent();
    Show();
    Raise();
}

void PrintErrorDialog::on_hide()
{
    if (web_request.IsOk() && web_request.GetState() == wxWebRequest::State_Active)
        web_request.Cancel();
    if (IsModal())
        EndModal(wxID_CANCEL);
    else
        Hide();
}

void PrintErrorDialog::update_title_style(wxString title, std::vector<int> button_style, wxWindow* parent)
{
    SetTitle(title);
    event_parent = parent;
    if (button_style == m_used_button)
        return;

    // The set of printer actions may change when an error is retried.
    // Build a single primary action on the right without changing its event.
    m_sizer_button->Clear(false);
    for (auto& action : m_button_list)
        action.second->Destroy();
    m_button_list.clear();
    m_used_button = button_style;
    std::vector<int> visible;
    int primary = -1;
    for (int id : button_style) {
        if (id < RESUME_PRINTING || id >= ERROR_BUTTON_COUNT ||
            std::find(visible.begin(), visible.end(), id) != visible.end())
            continue;
        if (primary == -1 && (id == OK_BUTTON || id == RESUME_PRINTING || id == FILAMENT_LOAD_RESUME ||
                              id == CONTINUE || id == FILAMENT_EXTRUDED || id == RETRY_FILAMENT_EXTRUDED))
            primary = id;
        visible.push_back(id);
    }
    if (primary != -1) {
        auto action = std::find(visible.begin(), visible.end(), primary);
        std::rotate(action, action + 1, visible.end());
    }
    init_button_list();

    // Long translated actions can occupy more than one standard-height row.
    wxBoxSizer* row = nullptr;
    int used = 0;
    const int limit = std::max(FromDIP(400), std::min(FromDIP(620), wxGetClientDisplayRect().width - FromDIP(60)));
    for (int id : visible) {
        auto found = m_button_list.find(id);
        if (found == m_button_list.end())
            continue;
        auto* button = found->second;
        DialogStyle::StyleAction(*button, id == primary);
        button->SetPaddingSize(FromDIP(wxSize(10, 0)));
        button->SetMinSize(FromDIP(DialogStyle::action_size_dip()));
        button->Show();
        const int width = button->GetEffectiveMinSize().x + FromDIP(8);
        if (!row || used + width > limit) {
            row = new wxBoxSizer(wxHORIZONTAL);
            row->SetMinSize(0, FromDIP(DialogStyle::footer_height_dip));
            row->AddStretchSpacer();
            m_sizer_button->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(12));
            used = 0;
        }
        row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
        used += width;
    }
    Fit();
    Layout();
    m_sizer_button->GetContainingWindow()->Layout();
}

void PrintErrorDialog::init_button(PrintErrorButton style, wxString button_text)
{
    if (std::find(m_used_button.begin(), m_used_button.end(), style) == m_used_button.end())
        return;
    auto* button = new Button(m_sizer_button->GetContainingWindow(), button_text, wxEmptyString, 0, 0,
                              style == STOP_PRINTING ? wxID_DELETE : wxID_ANY);
    button->Hide();
    m_button_list[style] = button;
    button->Bind(wxEVT_BUTTON, [this, style](wxCommandEvent&) {
        switch (style) {
        case RESUME_PRINTING:
        case RESUME_PRINTING_DEFECTS:
        case RESUME_PRINTING_PROBELM_SOLVED:
        case FILAMENT_LOAD_RESUME:
            post_event(wxCommandEvent(EVT_SECONDARY_CHECK_RESUME));
            break;
        case STOP_PRINTING:
            post_event(wxCommandEvent(EVT_PRINT_ERROR_STOP));
            break;
        case CHECK_ASSISTANT:
            post_event(wxCommandEvent(EVT_JUMP_TO_HMS));
            on_hide();
            break;
        case FILAMENT_EXTRUDED:
        case CONTINUE:
            post_event(wxCommandEvent(EVT_SECONDARY_CHECK_DONE));
            break;
        case RETRY_FILAMENT_EXTRUDED:
        case OK_BUTTON: {
            wxCommandEvent event(style == OK_BUTTON ? EVT_SECONDARY_CHECK_CONFIRM : EVT_SECONDARY_CHECK_RETRY, GetId());
            event.SetEventObject(this);
            GetEventHandler()->ProcessEvent(event);
            on_hide();
            break;
        }
        case LOAD_VIRTUAL_TRAY:
            post_event(wxCommandEvent(EVT_LOAD_VAMS_TRAY));
            break;
        case JUMP_TO_LIVEVIEW:
            post_event(wxCommandEvent(EVT_JUMP_TO_LIVEVIEW));
            break;
        default:
            break;
        }
    });
}

void PrintErrorDialog::init_button_list()
{
    init_button(RESUME_PRINTING, _L("Resume Printing"));
    init_button(RESUME_PRINTING_DEFECTS, _L("Resume Printing(defects acceptable)"));
    init_button(RESUME_PRINTING_PROBELM_SOLVED, _L("Resume Printing(problem solved)"));
    init_button(STOP_PRINTING, _L("Stop Printing"));
    init_button(CHECK_ASSISTANT, _L("Check Assistant"));
    init_button(FILAMENT_EXTRUDED, _L("Filament Extruded, Continue"));
    init_button(RETRY_FILAMENT_EXTRUDED, _L("Not Extruded Yet, Retry"));
    init_button(CONTINUE, _L("Finished, Continue"));
    init_button(LOAD_VIRTUAL_TRAY, _L("Load Filament"));
    init_button(OK_BUTTON, _L("OK"));
    init_button(FILAMENT_LOAD_RESUME, _L("Filament Loaded, Resume"));
    init_button(JUMP_TO_LIVEVIEW, _L("View Liveview"));
}

PrintErrorDialog::~PrintErrorDialog()
{

}

void PrintErrorDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    rescale();
}

void PrintErrorDialog::msw_rescale() {
    wxGetApp().UpdateDlgDarkUI(this);
    Refresh();
}

void PrintErrorDialog::rescale()
{
    for (auto& item : m_button_list)
        item.second->Rescale();
    Fit();
    Layout();
}

ConfirmBeforeSendDialog::ConfirmBeforeSendDialog(wxWindow* parent, wxWindowID id, const wxString& title, enum ButtonStyle btn_style, const wxPoint& pos, const wxSize& size, long style, bool not_show_again_check)
    :DPIDialog(parent, id, title, pos, size, style)
{
    SetBackgroundColour(DialogStyle::Surface());
    m_sizer_main = new wxBoxSizer(wxVERTICAL);
    m_vebview_release_note = add_notice_body(this, *m_sizer_main);
    m_show_again_checkbox = not_show_again_check ? add_notice_checkbox(this, *m_sizer_main, not_show_again) : nullptr;
    NoticeActions actions(this, *m_sizer_main);
    m_button_cancel = actions.add(_L("Cancel"), false, wxID_CANCEL);
    m_button_update_nozzle = actions.add(_L("Confirm and Update Nozzle"));
    m_button_ok = actions.add(_L("Confirm"), true, wxID_OK);
    const auto send = [this](wxEventType type, int id) {
        wxCommandEvent event(type, id);
        event.SetEventObject(this);
        GetEventHandler()->ProcessEvent(event);
        on_hide();
    };
    m_button_ok->Bind(wxEVT_BUTTON, [this, send](wxCommandEvent&) { send(EVT_SECONDARY_CHECK_CONFIRM, GetId()); });
    m_button_cancel->Bind(wxEVT_BUTTON, [send](wxCommandEvent&) { send(EVT_SECONDARY_CHECK_CANCEL, 0); });
    m_button_update_nozzle->Bind(wxEVT_BUTTON, [send](wxCommandEvent&) { send(EVT_UPDATE_NOZZLE, 0); });
    actions.finish();
    SetSizer(m_sizer_main);
    m_button_cancel->Show(btn_style == CONFIRM_AND_CANCEL);
    m_button_update_nozzle->Hide();
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { on_hide(); });
    fit_notice_body(this, m_vebview_release_note);
    CentreOnParent();
}

void ConfirmBeforeSendDialog::update_text(wxString text)
{
    update_text(std::vector<ConfirmBeforeSendInfo>{ConfirmBeforeSendInfo(text)});
}

void ConfirmBeforeSendDialog::update_text(std::vector<ConfirmBeforeSendInfo> texts)
{
    auto* rows = m_vebview_release_note->GetSizer();
    rows->Clear(true);
    m_staticText_release_note = nullptr;
    for (const auto& item : texts) {
        auto* label = new Label(m_vebview_release_note, Label::Body_14, wxEmptyString);
        set_notice_text(label, item.text, 380, item.level == ConfirmBeforeSendInfo::Warning);
        if (!m_staticText_release_note)
            m_staticText_release_note = label;
        else
            rows->AddSpacer(FromDIP(8));
        rows->Add(label);
    }
    fit_notice_body(this, m_vebview_release_note);
}

void ConfirmBeforeSendDialog::on_show()
{
    CentreOnParent();
    ShowModal();
}

void ConfirmBeforeSendDialog::on_hide()
{
    if (m_show_again_checkbox != nullptr && not_show_again && show_again_config_text != "")
        wxGetApp().app_config->set(show_again_config_text, "1");
    EndModal(wxID_OK);
}

void ConfirmBeforeSendDialog::update_btn_label(wxString ok_btn_text, wxString cancel_btn_text)
{
    m_button_ok->SetLabel(ok_btn_text);
    m_button_cancel->SetLabel(cancel_btn_text);
    rescale();
}

wxString ConfirmBeforeSendDialog::format_text(wxString str, int warp)
{
    Label st (this, str);
    wxString out_txt      = str;
    wxString count_txt    = "";
    int      new_line_pos = 0;

    for (int i = 0; i < str.length(); i++) {
        auto text_size = st.GetTextExtent(count_txt);
        if (text_size.x < warp) {
            count_txt += str[i];
        } else {
            out_txt.insert(i - 1, '\n');
            count_txt = "";
        }
    }
    return out_txt;
}

ConfirmBeforeSendDialog::~ConfirmBeforeSendDialog()
{

}

void ConfirmBeforeSendDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    rescale();
}

void ConfirmBeforeSendDialog::show_update_nozzle_button(bool show)
{
    m_button_update_nozzle->Show(show);
    rescale();
}

void ConfirmBeforeSendDialog::hide_button_ok()
{
    m_button_ok->Hide();
    rescale();
}

void ConfirmBeforeSendDialog::edit_cancel_button_txt(wxString txt)
{
    m_button_cancel->SetLabel(txt);
    rescale();
}

void ConfirmBeforeSendDialog::disable_button_ok() { m_button_ok->Disable(); }
void ConfirmBeforeSendDialog::enable_button_ok() { m_button_ok->Enable(); }

void ConfirmBeforeSendDialog::rescale()
{
    for (auto* button : {m_button_ok, m_button_cancel, m_button_update_nozzle})
        button->Rescale();
    Fit();
    Layout();
    m_button_ok->GetParent()->Layout();
}

InputIpAddressDialog::InputIpAddressDialog(wxWindow* parent)
    :DPIDialog(static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("LAN Connection Failed (Sending print file)"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    SetBackgroundColour(*wxWHITE);
    m_result = -1;
    wxBoxSizer* m_sizer_body = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer* m_sizer_main = new wxBoxSizer(wxHORIZONTAL);
    wxBoxSizer* m_sizer_main_left = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer* m_sizer_main_right = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer* m_sizer_msg = new wxBoxSizer(wxHORIZONTAL);
    auto        m_line_top = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    m_line_top->SetBackgroundColour(wxColour(166, 169, 170));

    comfirm_before_enter_text = _L("Step 1, please confirm Creality Print and your printer are in the same LAN.");
    comfirm_after_enter_text = _L("Step 2, if the IP and Access Code below are different from the actual values on your printer, please correct them.");


    m_tip1 = new Label(this, Label::Body_14, wxEmptyString);
    set_notice_text(m_tip1, comfirm_before_enter_text, 400);

    auto        m_line_tips = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    m_line_tips->SetBackgroundColour(DialogStyle::Divider());

    m_tip2 = new Label(this, Label::Body_14, wxEmptyString);
    set_notice_text(m_tip2, comfirm_after_enter_text, 400);

    auto m_input_tip_area = new wxBoxSizer(wxHORIZONTAL);
    auto m_input_area = new wxBoxSizer(wxHORIZONTAL);

    m_tips_ip = new Label(this, _L("IP"));
    m_tips_ip->SetMinSize(wxSize(FromDIP(168), -1));
    m_tips_ip->SetMaxSize(wxSize(FromDIP(168), -1));

    m_input_ip = new TextInput(this, wxEmptyString, wxEmptyString);
    m_input_ip->Bind(wxEVT_TEXT, &InputIpAddressDialog::on_text, this);
    m_input_ip->SetMinSize(wxSize(FromDIP(168), FromDIP(28)));
    m_input_ip->SetMaxSize(wxSize(FromDIP(168), FromDIP(28)));

    m_tips_access_code = new Label(this, _L("Access Code"));
    m_tips_access_code->SetMinSize(wxSize(FromDIP(168),-1));
    m_tips_access_code->SetMaxSize(wxSize(FromDIP(168),-1));

    m_input_access_code = new TextInput(this, wxEmptyString, wxEmptyString);
    m_input_access_code->Bind(wxEVT_TEXT, &InputIpAddressDialog::on_text, this);
    m_input_access_code->SetMinSize(wxSize(FromDIP(168), FromDIP(28)));
    m_input_access_code->SetMaxSize(wxSize(FromDIP(168), FromDIP(28)));

    m_input_tip_area->Add(m_tips_ip, 0, wxALIGN_CENTER, 0);
    m_input_tip_area->Add(0, 0, 0, wxLEFT, FromDIP(16));
    m_input_tip_area->Add(m_tips_access_code, 0, wxALIGN_CENTER, 0);
   
    m_input_area->Add(m_input_ip, 0, wxALIGN_CENTER, 0);
    m_input_area->Add(0, 0, 0, wxLEFT, FromDIP(16));
    m_input_area->Add(m_input_access_code, 0, wxALIGN_CENTER, 0);

    m_test_right_msg = new Label(this, Label::Body_13, wxEmptyString, LB_AUTO_WRAP);
    m_test_right_msg->SetForegroundColour(wxColour(38, 166, 154));
    m_test_right_msg->Hide();

    
    m_test_wrong_msg = new Label(this, Label::Body_13, wxEmptyString, LB_AUTO_WRAP);
    m_test_wrong_msg->SetForegroundColour(wxColour(208, 27, 27));
    m_test_wrong_msg->Hide();

    m_tip3 = new Label(this, Label::Body_13, _L("Where to find your printer's IP and Access Code?"), LB_AUTO_WRAP);
    m_tip3->SetMinSize(wxSize(FromDIP(352), -1));
    m_tip3->SetMaxSize(wxSize(FromDIP(352), -1));

    m_tip4 = new Label(this, ::Label::Body_13, _L("Step 3: Ping the IP address to check for packet loss and latency."), LB_AUTO_WRAP);
    m_tip4->SetMinSize(wxSize(FromDIP(352), -1));
    m_tip4->SetMaxSize(wxSize(FromDIP(352), -1));
    
    m_trouble_shoot = new wxHyperlinkCtrl(this, wxID_ANY, "How to trouble shooting", "");

    m_img_help = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("input_access_code_x1_en", this, 198), wxDefaultPosition, wxSize(FromDIP(352), -1), 0);
    

    auto m_sizer_button = new wxBoxSizer(wxHORIZONTAL);

    StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Pressed), std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Hovered),
        std::pair<wxColour, int>(AMS_CONTROL_BRAND_COLOUR, StateColor::Normal));

    StateColor btn_bg_white(std::pair<wxColour, int>(wxColour(206, 206, 206), StateColor::Pressed), std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Hovered),
        std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));

    m_button_ok = new Button(this, _L("Test"));
    m_button_ok->SetBackgroundColor(btn_bg_green);
    m_button_ok->SetBorderColor(*wxWHITE);
    m_button_ok->SetTextColor(wxColour(0xFFFFFE));
    m_button_ok->SetFont(Label::Body_12);
    m_button_ok->SetSize(wxSize(FromDIP(58), FromDIP(24)));
    m_button_ok->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
    m_button_ok->SetCornerRadius(FromDIP(12));
   

    m_button_ok->Bind(wxEVT_LEFT_DOWN, &InputIpAddressDialog::on_ok, this);

    auto m_button_cancel = new Button(this, _L("Close"));
    m_button_cancel->SetBackgroundColor(btn_bg_white);
    m_button_cancel->SetBorderColor(wxColour(38, 46, 48));
    m_button_cancel->SetFont(Label::Body_12);
    m_button_cancel->SetSize(wxSize(FromDIP(58), FromDIP(24)));
    m_button_cancel->SetMinSize(wxSize(FromDIP(58), FromDIP(24)));
    m_button_cancel->SetCornerRadius(FromDIP(12));

    m_button_cancel->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
         on_cancel();
    });

    m_sizer_button->AddStretchSpacer();
    //m_sizer_button->Add(m_button_ok, 0, wxALL, FromDIP(5));
    m_sizer_button->Add(m_button_cancel, 0, wxALL, FromDIP(5));
    m_sizer_button->Layout();


    m_status_bar    = std::make_shared<BBLStatusBarSend>(this);
    m_status_bar->get_panel()->Hide();

    m_worker = std::make_unique<PlaterWorker<BoostThreadWorker>>(this, m_status_bar, "send_worker");

    auto m_step_icon_panel1 = new wxWindow(this, wxID_ANY);
    auto m_step_icon_panel2 = new wxWindow(this, wxID_ANY);
   
    m_step_icon_panel1->SetBackgroundColour(DialogStyle::Surface());
    m_step_icon_panel2->SetBackgroundColour(DialogStyle::Surface());
   

    auto m_sizer_step_icon_panel1 = new wxBoxSizer(wxVERTICAL);
    auto m_sizer_step_icon_panel2 = new wxBoxSizer(wxVERTICAL);
  


    m_img_step1 = new wxStaticBitmap(m_step_icon_panel1, wxID_ANY, create_scaled_bitmap("ip_address_step", this, 6), wxDefaultPosition, wxSize(FromDIP(6), FromDIP(6)), 0);

    auto        m_line_tips_left = new wxPanel(m_step_icon_panel1, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    m_line_tips_left->SetBackgroundColour(DialogStyle::Divider());
    m_img_step2 = new wxStaticBitmap(m_step_icon_panel2, wxID_ANY, create_scaled_bitmap("ip_address_step", this, 6), wxDefaultPosition, wxSize(FromDIP(6), FromDIP(6)), 0);
    m_img_step3 = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("ip_address_step", this, 6), wxDefaultPosition, wxSize(FromDIP(6), FromDIP(6)), 0);

    m_sizer_step_icon_panel1->Add(m_img_step1, 0, wxALIGN_CENTER|wxALL, FromDIP(5));
   

    m_step_icon_panel1->SetSizer(m_sizer_step_icon_panel1);
    m_step_icon_panel1->Layout();
    m_step_icon_panel1->Fit();

    m_step_icon_panel2->SetSizer(m_sizer_step_icon_panel2);
    m_step_icon_panel2->Layout();
    m_step_icon_panel2->Fit();



    m_sizer_step_icon_panel2->Add(m_img_step2, 0, wxALIGN_CENTER|wxALL, FromDIP(5));
    //m_sizer_step_icon_panel3->Add(m_img_step3, 0, wxALIGN_CENTER|wxALL, FromDIP(5));

    m_step_icon_panel1->SetMinSize(wxSize(-1, m_tip1->GetBestSize().y));
    m_step_icon_panel1->SetMaxSize(wxSize(-1, m_tip1->GetBestSize().y));

    m_sizer_msg->Add(0, 0, 0, wxALIGN_CENTER, FromDIP(20));
    m_sizer_msg->Add(m_img_step3, 0, wxALL, FromDIP(5));
    m_sizer_msg->Add(0, 0, 0, wxALIGN_CENTER, FromDIP(8));
    m_sizer_msg->Add(m_tip4, 0, wxALIGN_CENTER | wxEXPAND | wxLEFT, FromDIP(5));
    m_img_step3->Hide();
    m_tip4->Hide();
    m_sizer_msg->Layout();

    m_sizer_main_left->Add(m_step_icon_panel1, 0, wxEXPAND, 0);
    m_sizer_main_left->Add(0, 0, 0, wxTOP, FromDIP(20));
    m_sizer_main_left->Add(m_line_tips_left, 1, wxEXPAND, 0);
    m_sizer_main_left->Add(0, 0, 0, wxTOP, FromDIP(20));
    m_sizer_main_left->Add(m_step_icon_panel2, 0, wxEXPAND, 0);

    m_sizer_main_left->Layout();
    
    m_trouble_shoot->Hide();
   
    m_sizer_main_right->Add(m_tip1, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(20));
    m_sizer_main_right->Add(m_line_tips, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(20));
    m_sizer_main_right->Add(m_tip2, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(12));
    m_sizer_main_right->Add(m_tip3, 0, wxRIGHT | wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_main_right->Add(m_img_help, 0, 0, 0);
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(12));
    m_sizer_main_right->Add(m_input_tip_area, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_main_right->Add(m_input_area, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_main_right->Add(m_button_ok, 0,  wxRIGHT, FromDIP(18));
    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_main_right->Add(m_test_right_msg, 0, wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Add(m_test_wrong_msg, 0, wxRIGHT|wxEXPAND, FromDIP(18));

    m_sizer_main_right->Add(0, 0, 0, wxTOP, FromDIP(16));
    m_sizer_main_right->Add(m_status_bar->get_panel(), 0,wxRIGHT|wxEXPAND, FromDIP(18));
    m_sizer_main_right->Layout();
   
    m_sizer_main->Add(m_sizer_main_left, 0, wxLEFT, FromDIP(18));
    m_sizer_main->Add(m_sizer_main_right, 0, wxLEFT|wxEXPAND, FromDIP(4));
    m_sizer_main->Layout();

    m_sizer_body->Add(m_line_top, 0, wxEXPAND, 0);
    m_sizer_body->Add(0, 0, 0, wxTOP, FromDIP(20));
    m_sizer_body->Add(m_sizer_main, 0, wxEXPAND, 0);
    m_sizer_body->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_body->Add(m_sizer_msg, 0, wxLEFT|wxEXPAND, FromDIP(18));
    m_sizer_body->Add(0, 0, 0, wxTOP, FromDIP(4));
    m_sizer_body->Add(m_trouble_shoot, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(40));

    m_sizer_body->Add(0, 0, 0, wxTOP, FromDIP(8));
    m_sizer_body->Add(m_sizer_button, 0, wxRIGHT | wxEXPAND, FromDIP(25));
    m_sizer_body->Layout();
    
    SetSizer(m_sizer_body);
    Layout();
    Fit();

    CentreOnParent(wxBOTH);
    Move(wxPoint(GetScreenPosition().x, GetScreenPosition().y - FromDIP(50)));
    wxGetApp().UpdateDlgDarkUI(this);
    m_tip1->SetForegroundColour(DialogStyle::Text());
    m_tip2->SetForegroundColour(DialogStyle::Text());

    Bind(EVT_CHECK_IP_ADDRESS_FAILED, &InputIpAddressDialog::on_check_ip_address_failed, this);

    Bind(EVT_CLOSE_IPADDRESS_DLG, [this](auto& e) {
        m_status_bar->reset();
        EndModal(wxID_YES);
    });
    Bind(wxEVT_CLOSE_WINDOW, [this](auto& e) {on_cancel();});

}

void InputIpAddressDialog::on_cancel()
{
    m_worker->cancel_all();
    if (m_result == 0){
        this->EndModal(wxID_YES);
    }else {
        this->EndModal(wxID_CANCEL);
    }
}


void InputIpAddressDialog::update_title(wxString title)
{
    SetTitle(title);
}

void InputIpAddressDialog::set_machine_obj(MachineObject* obj)
{
    m_obj = obj;
    m_input_ip->GetTextCtrl()->SetLabelText(m_obj->dev_ip);
    m_input_access_code->GetTextCtrl()->SetLabelText(m_obj->get_access_code());

    std::string img_str = DeviceManager::get_printer_diagram_img(m_obj->printer_type);
    auto diagram_bmp = create_scaled_bitmap(img_str + "_en", this, 198);
    m_img_help->SetBitmap(diagram_bmp);

    
    auto str_ip = m_input_ip->GetTextCtrl()->GetValue();
    auto str_access_code = m_input_access_code->GetTextCtrl()->GetValue();
    if (isIp(str_ip.ToStdString()) && str_access_code.Length() == 8) {
        m_button_ok->Enable(true);
        StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Hovered),
            std::pair<wxColour, int>(AMS_CONTROL_BRAND_COLOUR, StateColor::Normal));
        m_button_ok->SetTextColor(StateColor::darkModeColorFor("#FFFFFE"));
        m_button_ok->SetBackgroundColor(btn_bg_green);
    }
    else {
        m_button_ok->Enable(false);
        m_button_ok->SetBackgroundColor(wxColour(0x90, 0x90, 0x90));
        m_button_ok->SetBorderColor(wxColour(0x90, 0x90, 0x90));
    }

    Layout();
    Fit();
}

void InputIpAddressDialog::update_test_msg(wxString msg,bool connected)
{
    if (msg.empty()) {
        m_test_right_msg->Hide();
        m_test_wrong_msg->Hide();
    }
    else {
         if(connected){
             m_test_right_msg->Show();
             m_test_right_msg->SetLabelText(msg);
             m_test_right_msg->SetMinSize(wxSize(FromDIP(352), -1));
             m_test_right_msg->SetMaxSize(wxSize(FromDIP(352), -1));
         }
         else{
             m_test_wrong_msg->Show();
             m_test_wrong_msg->SetLabelText(msg);
             m_test_wrong_msg->SetMinSize(wxSize(FromDIP(352), -1));
             m_test_wrong_msg->SetMaxSize(wxSize(FromDIP(352), -1));
         }

         
    }

    Layout();
    Fit();
}

bool InputIpAddressDialog::isIp(std::string ipstr)
{
    istringstream ipstream(ipstr);
    int num[4];
    char point[3];
    string end;
    ipstream >> num[0] >> point[0] >> num[1] >> point[1] >> num[2] >> point[2] >> num[3] >> end;
    for (int i = 0; i < 3; ++i) {
        if (num[i] < 0 || num[i]>255) return false;
        if (point[i] != '.') return false;
    }
    if (num[3] < 0 || num[3]>255) return false;
    if (!end.empty()) return false;
    return true;
}

void InputIpAddressDialog::on_ok(wxMouseEvent& evt)
{
    m_test_right_msg->Hide();
    m_test_wrong_msg->Hide();
    m_img_step3->Hide();
    m_tip4->Hide();
    m_trouble_shoot->Hide();
    Layout();
    Fit();
    wxString ip = m_input_ip->GetTextCtrl()->GetValue();
    wxString str_access_code = m_input_access_code->GetTextCtrl()->GetValue();

    //check support function
    if (!m_obj) return;
    if (!m_obj->is_support_send_to_sdcard) {
        wxString input_str = wxString::Format("%s|%s", ip, str_access_code);
        auto event = wxCommandEvent(EVT_ENTER_IP_ADDRESS);
        event.SetString(input_str);
        event.SetEventObject(this);
        wxPostEvent(this, event);

        auto event_close = wxCommandEvent(EVT_CLOSE_IPADDRESS_DLG);
        event_close.SetEventObject(this);
        wxPostEvent(this, event_close);
        return;
    }

    m_button_ok->Enable(false);
    m_button_ok->SetBackgroundColor(wxColour(0x90, 0x90, 0x90));
    m_button_ok->SetBorderColor(wxColour(0x90, 0x90, 0x90));

    m_worker->wait_for_idle();

    m_status_bar->reset();
    m_status_bar->set_prog_block();
    m_status_bar->set_cancel_callback_fina([this]() {
        BOOST_LOG_TRIVIAL(info) << "print_job: enter canceled";
        m_worker->cancel_all();
   });


    auto m_send_job = std::make_unique<SendJob>(m_obj->dev_id);
    m_send_job->m_dev_ip = ip.ToStdString();
    m_send_job->m_access_code = str_access_code.ToStdString();


#if !BBL_RELEASE_TO_PUBLIC
    m_send_job->m_local_use_ssl_for_mqtt = wxGetApp().app_config->get("enable_ssl_for_mqtt") == "true" ? true : false;
    m_send_job->m_local_use_ssl_for_ftp = wxGetApp().app_config->get("enable_ssl_for_ftp") == "true" ? true : false;
#else
    m_send_job->m_local_use_ssl_for_mqtt = m_obj->local_use_ssl_for_mqtt;
    m_send_job->m_local_use_ssl_for_ftp = m_obj->local_use_ssl_for_ftp;
#endif

    m_send_job->connection_type = m_obj->connection_type();
    m_send_job->cloud_print_only = true;
    m_send_job->has_sdcard = m_obj->has_sdcard();
    m_send_job->set_check_mode();
    m_send_job->set_project_name("verify_job");

    m_send_job->on_check_ip_address_fail([this](int result) {
        this->check_ip_address_failed(result);
    });

    m_send_job->on_check_ip_address_success([this, ip, str_access_code]() {
        wxString input_str = wxString::Format("%s|%s", ip, str_access_code);
        auto event = wxCommandEvent(EVT_ENTER_IP_ADDRESS);
        event.SetString(input_str);
        event.SetEventObject(this);
        wxPostEvent(this, event);
        m_result = 0;
        
        update_test_msg(_L("IP and Access Code Verified! You may close the window"), true);
       
    });

    replace_job(*m_worker, std::move(m_send_job));
}

void InputIpAddressDialog::check_ip_address_failed(int result)
{
    auto evt = new wxCommandEvent(EVT_CHECK_IP_ADDRESS_FAILED);
    evt->SetInt(result);
    wxQueueEvent(this, evt);
}

void InputIpAddressDialog::on_check_ip_address_failed(wxCommandEvent& evt)
{
    m_result = evt.GetInt();
    if (m_result == -2) {
        update_test_msg(_L("Connection failed, please double check IP and Access Code"), false);
    }
    else {
        update_test_msg(_L("Connection failed! If your IP and Access Code is correct, \nplease move to step 3 for troubleshooting network issues"), false);
        m_img_step3->Show();
        m_tip4->Show();
        //m_trouble_shoot->Show();
        Layout();
        Fit();
    }
    
    m_button_ok->Enable(true);
    StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Hovered),
        std::pair<wxColour, int>(AMS_CONTROL_BRAND_COLOUR, StateColor::Normal));
    m_button_ok->SetTextColor(StateColor::darkModeColorFor("#FFFFFE"));
    m_button_ok->SetBackgroundColor(btn_bg_green);
}

void InputIpAddressDialog::on_text(wxCommandEvent& evt)
{
    auto str_ip = m_input_ip->GetTextCtrl()->GetValue();
    auto str_access_code = m_input_access_code->GetTextCtrl()->GetValue();

    if (isIp(str_ip.ToStdString()) && str_access_code.Length() == 8) {
        m_button_ok->Enable(true);
        StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Hovered),
            std::pair<wxColour, int>(AMS_CONTROL_BRAND_COLOUR, StateColor::Normal));
        m_button_ok->SetTextColor(StateColor::darkModeColorFor("#FFFFFE"));
        m_button_ok->SetBackgroundColor(btn_bg_green);
    }
    else {
        m_button_ok->Enable(false);
        m_button_ok->SetBackgroundColor(wxColour(0x90, 0x90, 0x90));
        m_button_ok->SetBorderColor(wxColour(0x90, 0x90, 0x90));
    }
}

InputIpAddressDialog::~InputIpAddressDialog()
{

}

void InputIpAddressDialog::on_dpi_changed(const wxRect& suggested_rect)
{

}


 }} // namespace Slic3r::GUI
