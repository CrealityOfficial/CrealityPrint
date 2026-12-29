#include "WebGuideDialog.hpp"
#include "ConfigWizard.hpp"

#include <mutex>
#include <exception>
#include <string.h>
#include "GUI_Utils.hpp"
#include "I18N.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/MaterialListManager.hpp"
#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/WebViewDialog.hpp"
#include "libslic3r_version.h"
#include "3DBed.hpp"

#include <algorithm>
#include <string>
#include <wx/sizer.h>
#include <wx/toolbar.h>
#include <wx/textdlg.h>
#ifdef __WXMSW__
#include <wx/bmpbuttn.h>
#include <wx/statbmp.h>
#endif

#include <wx/wx.h>
#include <wx/display.h>
#include <wx/fileconf.h>
#include <wx/file.h>
#include <wx/wfstream.h>

#include <boost/cast.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/filesystem.hpp>

#include "MainFrame.hpp"
#include <tbb/parallel_for_each.h>
#include <boost/dll.hpp>
#include <slic3r/GUI/Widgets/WebView.hpp>
#include <slic3r/Utils/Http.hpp>
#include <libslic3r/miniz_extension.hpp>
#include <libslic3r/Utils.hpp>
#include "CreatePresetsDialog.hpp"

#include <slic3r/GUI/Tab.hpp>
#include "MachineListDownloader.hpp"
#include "SystemId/SystemId.hpp"
#include "UpdateParams.hpp"
#include "buildinfo.h"
#include "libslic3r/common_header/common_header.h"
#include "slic3r/Utils/ProfileFamilyLoader.hpp"
#include "libslic3r/PrinterCover.hpp"
#include "PrinterCoverRoute.hpp"
#include <boost/algorithm/string/replace.hpp>

using namespace nlohmann;

namespace Slic3r { namespace GUI {

json m_ProfileJson;
json m_MachineJson;

static void set_guide_cover_urls(json& profile)
{
    auto& app = wxGetApp();
    if (!app.get_server()->is_started())
        return;
    // Build URLs when replying, after the guide HTTP server has started.
    // Resolve the actual file at request time so downloaded covers replace fallbacks.
    for (auto& model : profile["model"]) {
        if (model.is_object())
            model["cover"] = printer_cover_url(app.get_server_port(),
                model.value("vendor", std::string("Creality")), model.value("model", std::string()));
    }
}


static std::string filament_display_name_with_material_alias(const std::string& filament_name)
{
    const std::string alias = Slic3r::MaterialListManager::instance().display_name_from_preset_name(filament_name);
    if (alias.empty())
        return filament_name;

    std::string base_name = Preset::remove_suffix_modified(filament_name);
    const std::string::size_type printer_suffix_pos = base_name.find(" @");
    const std::string::size_type at_pos = printer_suffix_pos != std::string::npos ? printer_suffix_pos : base_name.find('@');
    return alias + (at_pos != std::string::npos ? base_name.substr(at_pos) : std::string());
}

struct NozzleSelected
    {
        int index;
        bool modify;
        std::string model;
        int selected_size;
        std::vector<std::string> diameters;
        std::vector<int> selected;
    };
static wxString update_custom_filaments()
{
    json m_Res                                                                     = json::object();
    m_Res["command"]                                                               = "update_custom_filaments";
    m_Res["sequence_id"]                                                           = "2000";
    json                                               m_CustomFilaments           = json::array();
    PresetBundle *                                     preset_bundle               = wxGetApp().preset_bundle;
    std::map<std::string, std::vector<Preset const *>> temp_filament_id_to_presets = preset_bundle->filaments.get_filament_presets();
    
    std::vector<std::pair<std::string, std::string>>   need_sort;
    bool                                             need_delete_some_filament = false;
    for (std::pair<std::string, std::vector<Preset const *>> filament_id_to_presets : temp_filament_id_to_presets) {
        std::string filament_id = filament_id_to_presets.first;
        if (filament_id.empty()) continue;
        if (filament_id == "null") {
            need_delete_some_filament = true;
        }
        bool filament_with_base_id = false;
        bool not_need_show = false;
        std::string filament_name;
        for (const Preset *preset : filament_id_to_presets.second) {
            if (preset->is_system || preset->is_project_embedded) {
                not_need_show = true;
                break;
            }
            if (preset->inherits() != "") continue;
            if (!preset->base_id.empty()) filament_with_base_id = true;

            if (!not_need_show) {
                auto filament_vendor = dynamic_cast<ConfigOptionStrings *>(const_cast<Preset *>(preset)->config.option("filament_vendor", false));
                if (filament_vendor && filament_vendor->values.size() && filament_vendor->values[0] == "Generic") not_need_show = true;
            }
            
            if (filament_name.empty()) {
                std::string preset_name = preset->name;
                size_t      index_at    = preset_name.find(" @");
                if (std::string::npos != index_at) { preset_name = preset_name.substr(0, index_at); }
                filament_name = preset_name;
            }
        }
        if (not_need_show) continue;
        if (!filament_name.empty()) {
            if (filament_with_base_id) {
                need_sort.push_back(std::make_pair("[Action Required] " + filament_name, filament_id));
            } else {

                need_sort.push_back(std::make_pair(filament_name, filament_id));
            }
        }
    }
    std::sort(need_sort.begin(), need_sort.end(), [](const std::pair<std::string, std::string> &a, const std::pair<std::string, std::string> &b) { return a.first < b.first; });
    if (need_delete_some_filament) {
        need_sort.push_back(std::make_pair("[Action Required]", "null"));
    }
    json temp_j;
    for (std::pair<std::string, std::string> &filament_name_to_id : need_sort) {
        temp_j["name"] = filament_name_to_id.first;
        temp_j["id"]   = filament_name_to_id.second;
        m_CustomFilaments.push_back(temp_j);
    }
    m_Res["data"]  = m_CustomFilaments;
    wxString strJS = wxString::Format("handleStudioCmd(%s)", wxString::FromUTF8(m_Res.dump(-1, ' ', false, json::error_handler_t::ignore)));
    return strJS;
}

GuideFrame::GuideFrame(GUI_App *pGUI, long style)
    : DPIWebDialog((wxWindow *) (pGUI->mainframe), wxID_ANY, "CrealityPrint", wxDefaultPosition, wxDefaultSize, style),
	m_appconfig_new()
{
    SetBackgroundColour(*wxWHITE);
    // INI
    m_SectionName = "firstguide";
    PrivacyUse    = false;
    InstallNetplugin = false;

    m_MainPtr = pGUI;

    // set the frame icon
    wxBoxSizer *topsizer = new wxBoxSizer(wxVERTICAL);

    wxString TargetUrl = SetStartPage(BBL_WELCOME, false);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(",  set start page to welcome ");

    // Create the webview
    m_browser = WebView::CreateWebView(this, "");
    if (m_browser == nullptr) {
        wxLogError("Could not init m_browser");
        return;
    }
    m_browser->Show();
    m_browser->SetSize(0, 0);
    
    SetSizer(topsizer);

    topsizer->Add(m_browser, wxSizerFlags().Expand().Proportion(1));

    // Log backend information
    // wxLogMessage(wxWebView::GetBackendVersionInfo().ToString());
    // wxLogMessage("Backend: %s Version: %s",
    // m_browser->GetClassInfo()->GetClassName(),wxWebView::GetBackendVersionInfo().ToString());
    // wxLogMessage("User Agent: %s", m_browser->GetUserAgent());


    // Set a more sensible size for web browsing
    wxSize pSize = FromDIP(wxSize(1112, 660));
    SetSize(pSize);

    int screenheight = wxSystemSettings::GetMetric(wxSYS_SCREEN_Y, NULL);
    int screenwidth  = wxSystemSettings::GetMetric(wxSYS_SCREEN_X, NULL);
    int MaxY         = (screenheight - pSize.y) > 0 ? (screenheight - pSize.y) / 2 : 0;
    wxPoint tmpPT((screenwidth - pSize.x) / 2, MaxY);
    Move(tmpPT);
#ifdef __WXMSW__
    this->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
        if ((m_page == BBL_FILAMENT_ONLY || m_page == BBL_MODELS_ONLY) && e.GetKeyCode() == WXK_ESCAPE) {
            if (this->IsModal())
                this->EndModal(wxID_CANCEL);
            else
                this->Close();
        }
        else
            e.Skip();
        });
#endif
    // Connect the webview events
    Bind(wxEVT_WEBVIEW_NAVIGATING, &GuideFrame::OnNavigationRequest, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_NAVIGATED, &GuideFrame::OnNavigationComplete, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_LOADED, &GuideFrame::OnDocumentLoaded, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_ERROR, &GuideFrame::OnError, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_NEWWINDOW, &GuideFrame::OnNewWindow, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_TITLE_CHANGED, &GuideFrame::OnTitleChanged, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_FULLSCREEN_CHANGED, &GuideFrame::OnFullScreenChanged, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &GuideFrame::OnScriptMessage, this, m_browser->GetId());

    // Connect the idle events
    // Bind(wxEVT_IDLE, &GuideFrame::OnIdle, this);
    // Bind(wxEVT_CLOSE_WINDOW, &GuideFrame::OnClose, this);
#if CUSTOM_CXCLOUD
#if UPDATE_ONLINE_MACHINES
    GUI::wxGetApp().check_machine_list();
#endif
#endif
    LoadProfile();
    
    // UI
    //SetStartPage(BBL_REGION);
    
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(",  finished");
    wxGetApp().UpdateDlgDarkUI(this);
    m_browser->EnableAccessToDevTools(); // for debug:
    Bind(wxEVT_SHOW, &GuideFrame::OnShow, this);
}
void GuideFrame::OnShow(wxShowEvent& event)
{
        if (event.IsShown()) {
           SetStartPage(m_page,true);
        }
        event.Skip(); // 不要忘记调用 Skip，以允许其他处理程序运行
    }
GuideFrame::~GuideFrame()
{
    if (m_browser) {
        delete m_browser;
        m_browser = nullptr;
    }
}

void GuideFrame::load_url(wxString &url)
{
    BOOST_LOG_TRIVIAL(trace) << __FUNCTION__<< " enter, url=" << url.ToStdString();
    WebView::LoadUrl(m_browser, url);
    m_browser->SetFocus();
    UpdateState();

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< " exit";
}

#ifdef __WXMSW__
void GuideFrame::update_printer_title_bar(bool show)
{
    if (show == (m_printer_title_bar != nullptr) || GetSizer() == nullptr)
        return;

    if (show) {
        const bool dark = wxGetApp().dark_mode();
        const auto move_window = [this](wxMouseEvent &) {
            const wxPoint screen = wxGetMousePosition();
            ::ReleaseCapture();
            ::SendMessageW(GetHWND(), WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(screen.x, screen.y));
        };

        auto *bar = new wxPanel(this);
        bar->SetBackgroundColour(GetBackgroundColour());
        bar->Bind(wxEVT_LEFT_DOWN, move_window);
        auto *row = new wxBoxSizer(wxHORIZONTAL);

        const std::string image_dir = resources_dir() + "/images/";
        const std::string icon_path = image_dir + Slic3r::CxBuildInfo::getIconName() + ".ico";
        const wxImage icon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO);
        if (icon.IsOk()) {
            const auto logo = wxBitmapBundle::FromBitmaps(wxBitmap(icon.Scale(16, 16, wxIMAGE_QUALITY_HIGH)),
                                                          wxBitmap(icon.Scale(32, 32, wxIMAGE_QUALITY_HIGH)));
            auto *logo_view = new wxStaticBitmap(bar, wxID_ANY, logo);
            logo_view->Bind(wxEVT_LEFT_DOWN, move_window);
            row->Add(logo_view, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
        }

        auto *title = new wxStaticText(bar, wxID_ANY, GetTitle(), wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
        wxFont title_font = wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
        title_font.SetPointSize(12);
        title->SetFont(title_font);
        title->SetForegroundColour(dark ? wxColour(0xF1, 0xF3, 0xF5) : wxColour(0x20, 0x24, 0x2F));
        title->Bind(wxEVT_LEFT_DOWN, move_window);
        row->Add(title, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(5));

        if (HasFlag(wxCLOSE_BOX)) {
            const wxBitmap close_icon = create_scaled_bitmap(dark ? "topbar_close" : "topbar_close_light", bar, 16);
            auto *close = new wxBitmapButton(bar, wxID_ANY, close_icon, wxDefaultPosition, FromDIP(wxSize(30, 26)), wxBORDER_NONE);
            close->SetBackgroundColour(bar->GetBackgroundColour());
            close->SetName(_L("Close"));
            close->SetToolTip(_L("Close"));
            close->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Close(); });
            row->Add(close, 0, wxALIGN_CENTER_VERTICAL);
        }

        bar->SetSizer(row);
        GetSizer()->Prepend(bar, 0, wxEXPAND);
        m_printer_title_bar = bar;
    } else {
        GetSizer()->Detach(m_printer_title_bar);
        m_printer_title_bar->Destroy();
        m_printer_title_bar = nullptr;
    }

    // WS_CAPTION is WS_BORDER | WS_DLGFRAME. Keep the border and resize styles.
    const HWND hwnd = GetHWND();
    const LONG_PTR style = ::GetWindowLongPtr(hwnd, GWL_STYLE);
    ::SetWindowLongPtr(hwnd, GWL_STYLE, show ? style & ~WS_DLGFRAME : style | WS_DLGFRAME);
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    Layout();
}
#endif

wxString GuideFrame::SetStartPage(GuidePage startpage, bool load)
{
    m_page = startpage;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(" enter, load=%1%, start_page=%2%")%load%int(startpage);
    //wxLogMessage("GUIDE: webpage_1  %s", (boost::filesystem::path(resources_dir()) / "web\\guide\\1\\index.html").make_preferred().string().c_str() );
    wxString TargetUrl = from_u8( (boost::filesystem::path(resources_dir()) / "web/guide/1/index.html").make_preferred().string() );
    //wxLogMessage("GUIDE: webpage_2  %s", TargetUrl.mb_str());

    if (startpage == BBL_WELCOME){
        SetTitle(_L("Setup Wizard"));
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/1/index.html").make_preferred().string());
    } else if (startpage == BBL_REGION) {
        SetTitle(_L("Setup Wizard"));
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/11/index.html").make_preferred().string());
    } else if (startpage == BBL_MODELS) {
        SetTitle(_L("Setup Wizard"));
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/21/index.html").make_preferred().string());
    } else if (startpage == BBL_FILAMENTS) {
        SetTitle(_L("Setup Wizard"));
       
        int nSize = m_ProfileJson["model"].size();

        if (nSize>0)
            TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/22/index.html").make_preferred().string());
        else
            TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/21/index.html").make_preferred().string());
    } else if (startpage == BBL_FILAMENT_ONLY) {
        SetTitle("");
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/23/index.html").make_preferred().string());
    } else if (startpage == BBL_MODELS_ONLY) {
        SetTitle(_L("Select Printer"));
        WebView::ApplyDialogTheme(*this, wxGetApp().dark_mode());
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/24/index.html").make_preferred().string());
    }
    else {
        SetTitle(_L("Setup Wizard"));
        TargetUrl = from_u8((boost::filesystem::path(resources_dir()) / "web/guide/21/index.html").make_preferred().string());
    }

#ifdef __WXMSW__
    update_printer_title_bar(startpage == BBL_MODELS_ONLY);
#endif

    wxString strlang = wxGetApp().current_frontend_language_code();
    int     customized = 0;
#ifdef CUSTOMIZED
    customized = 1;
#endif
    std::string customer_name = customized == 1 ? "Morandi" : "";
#ifdef CUSTOM_PRINTER_TYPE_NAME
    customer_name = std::string(CUSTOM_PRINTER_TYPE_NAME);
#endif // CUSTOM_PRINTER_TYPE_NAME

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(", strlang=%1%") % into_u8(strlang);
    if (strlang != "")
        TargetUrl = wxString::Format("%s?lang=%s", TargetUrl, strlang);
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__<< boost::format(", TargetUrl=%1%") % TargetUrl.ToStdString();
    TargetUrl.Replace("\\", "/");
    TargetUrl.Replace("#", "%23");
    wxURI uri(TargetUrl);
    wxString encodedUrl = uri.BuildURI();
    if (startpage == BBL_FILAMENT_ONLY || startpage == BBL_MODELS_ONLY) {
        wxGetApp().start_http_server();
        if (wxGetApp().get_server()->is_started()) {
            const int port = wxGetApp().get_server_port();
            if (startpage == BBL_FILAMENT_ONLY) {
                TargetUrl = wxString::Format(
                    "http://localhost:%d/homepage/index.html?lang=%s&isScale=false#/Guide/createFilament", port, strlang);
            } else {
                std::string region = wxGetApp().app_config->get_region();
                if (region.empty())
                    region = wxGetApp().current_language_code_safe() == "zh_CN" ? "China" : "North America";
                else if (region == "CHN")
                    region = "China";

                wxString engine_version;
                if (!wxGetEnv("CREALITY_PRINTER_LIST_ENGINE_VERSION", &engine_version) || engine_version.Trim().Trim(false).empty())
                    engine_version = from_u8(MachineListDownloader::official_engine_version);

// #define _DEBUG1
#ifdef _DEBUG1
                const wxString page_url = "http://localhost:9090/";
                const wxString debug_query = "&debug=true";
#else
                const wxString page_url = wxString::Format("http://localhost:%d/homepage/index.html", port);
                const wxString debug_query;
#endif
                TargetUrl = page_url + "?lang=" + from_u8(Http::url_encode(into_u8(strlang))) + "&isScale=false&nativeTitle=true";
                const auto append_query_parameter = [&TargetUrl](const wxString& name, const std::string& value) {
                    TargetUrl += "&" + name + "=" + from_u8(Http::url_encode(value));
                };
                append_query_parameter("customized", std::to_string(customized));
                append_query_parameter("customer_name", customer_name);
                append_query_parameter("type", PROJECT_VERSION_EXTRA);
                append_query_parameter("region", region);
                append_query_parameter("version", CREALITYPRINT_VERSION);
                append_query_parameter("engineVersion", into_u8(engine_version));
                TargetUrl += debug_query + "#/Guide/addPrinter";
            }
        } else {
            TargetUrl = "file://" + encodedUrl;
            BOOST_LOG_TRIVIAL(error) << "Failed to start the local guide server; using the bundled guide page";
        }
    } else {
        TargetUrl = "file://" + encodedUrl;
    }
    // TargetUrl = "file://" + encodedUrl;

    if (load)
        load_url(TargetUrl);

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< " exit";
    return TargetUrl;
}

/**
 * Method that retrieves the current state from the web control and updates
 * the GUI the reflect this current state.
 */
void GuideFrame::UpdateState()
{
    // SetTitle(m_browser->GetCurrentTitle());
}

void GuideFrame::OnIdle(wxIdleEvent &WXUNUSED(evt))
{
    if (m_browser->IsBusy()) {
        wxSetCursor(wxCURSOR_ARROWWAIT);
    } else {
        wxSetCursor(wxNullCursor);
    }
}

// void GuideFrame::OnClose(wxCloseEvent& evt)
//{
//    this->Hide();
//}

/**
 * Callback invoked when there is a request to load a new page (for instance
 * when the user clicks a link)
 */
void GuideFrame::OnNavigationRequest(wxWebViewEvent &evt)
{
    // wxLogMessage("%s", "Navigation request to '" + evt.GetURL() + "'
    // (target='" + evt.GetTarget() + "')");

    UpdateState();
}

/**
 * Callback invoked when a navigation request was accepted
 */
void GuideFrame::OnNavigationComplete(wxWebViewEvent &evt)
{
    //wxLogMessage("%s", "Navigation complete; url='" + evt.GetURL() + "'");
    m_browser->Show();
    Layout();
    
    wxString NewUrl = evt.GetURL();

    UpdateState();
}

/**
 * Callback invoked when a page is finished loading
 */
void GuideFrame::OnDocumentLoaded(wxWebViewEvent &evt)
{
    // Only notify if the document is the main frame, not a subframe
    wxString tmpUrl = evt.GetURL();
    wxString NowUrl = m_browser->GetCurrentURL();

    if (evt.GetURL() == m_browser->GetCurrentURL()) {
        // wxLogMessage("%s", "Document loaded; url='" + evt.GetURL() + "'");
    }
    UpdateState();

    // wxCommandEvent *event = new
    // wxCommandEvent(EVT_WEB_RESPONSE_MESSAGE,this->GetId()); wxQueueEvent(this,
    // event);
}

/**
 * On new window, we veto to stop extra windows appearing
 */
void GuideFrame::OnNewWindow(wxWebViewEvent &evt)
{
    wxString flag = " (other)";

    wxString NewUrl= evt.GetURL();
    wxLaunchDefaultBrowser(NewUrl);
    //if (evt.GetNavigationAction() == wxWEBVIEW_NAV_ACTION_USER) { flag = " (user)"; }
    // wxLogMessage("%s", "New window; url='" + evt.GetURL() + "'" + flag);

    // If we handle new window events then just load them in this window as we
    // are a single window browser
    // if (m_tools_handle_new_window->IsChecked())
    //    m_browser->LoadURL(evt.GetURL());

    UpdateState();
}

void GuideFrame::OnTitleChanged(wxWebViewEvent &evt)
{
    // SetTitle(evt.GetString());
    // wxLogMessage("%s", "Title changed; title='" + evt.GetString() + "'");
}

void GuideFrame::OnFullScreenChanged(wxWebViewEvent &evt)
{
    // wxLogMessage("Full screen changed; status = %d", evt.GetInt());
    ShowFullScreen(evt.GetInt() != 0);
}
static std::vector<std::string> Loc_GetMaterials(const std::string& materials)
{
    std::vector<std::string> results;
    int idx = 0;
    while (idx != std::string::npos && idx < materials.size())
    {
        int index = materials.find(';', idx);
        if (idx < index)
        {
            std::string nozzle = materials.substr(idx, index - idx);
            results.emplace_back(nozzle);
            idx = index + 1;
        }
        else if (index == std::string::npos)
        {
            std::string nozzle = materials.substr(idx);
            results.emplace_back(nozzle);
            idx = index;
        }
        else
        {
            idx = std::string::npos;
        }
    }
    return results;
}
void GuideFrame::OnScriptMessage(wxWebViewEvent &evt)
{
    try {
        wxString strInput = evt.GetString();
        BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnScriptMessage;OnRecv:" << strInput.c_str();
        json     j        = json::parse(strInput);

        wxString strCmd = j["command"];
        BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnScriptMessage;Command:" << strCmd;

        if (strCmd == "get_system_id") {
            if (m_page != BBL_MODELS_ONLY || !m_browser)
                return;

            const auto is_guide_page = [](const wxURI& uri) {
                if (uri.GetScheme() != "http" || uri.GetServer() != "localhost")
                    return false;
#ifdef _DEBUG1
                if (uri.GetPort() == "9090" && uri.GetPath() == "/")
                    return true;
#endif
                return uri.GetPort() == wxString::Format("%d", wxGetApp().get_server_port()) &&
                       uri.GetPath() == "/homepage/index.html";
            };
            const wxURI page_uri(m_browser->GetCurrentURL());
            if (!is_guide_page(page_uri) || page_uri.GetFragment() != "/Guide/addPrinter" ||
                (!evt.GetURL().empty() && !is_guide_page(wxURI(evt.GetURL()))))
                return;

            const json response = {{"command", "get_system_id"}, {"data", SystemId::get_system_id()}};
            m_browser->RunScriptAsync(wxString::Format(
                "if (window.location.origin === 'http://localhost:%s' && window.location.pathname === '%s' && "
                "window.location.hash === '#/Guide/addPrinter') window.handleStudioCmd(%s);",
                page_uri.GetPort(), page_uri.GetPath(), response.dump(-1, ' ', true)));
            return;
        }

#ifdef _DEBUG1
        if (strCmd == "get_printer_list_request_headers") {
            if (m_page != BBL_MODELS_ONLY || !m_browser)
                return;

            const auto is_dev_origin = [](const wxURI& uri) {
                return uri.GetScheme() == "http" && uri.GetServer() == "localhost" && uri.GetPort() == "9090";
            };
            const wxURI page_uri(m_browser->GetCurrentURL());
            if (!is_dev_origin(page_uri) || page_uri.GetFragment() != "/Guide/addPrinter" ||
                (!evt.GetURL().empty() && !is_dev_origin(wxURI(evt.GetURL()))))
                return;

            const auto& user = wxGetApp().get_user();
            const json response = {
                {"command", "get_printer_list_request_headers"},
                {"sequence_id", j.value("sequence_id", std::string())},
                {"data", {
                    {"__CXY_DUID_", SystemId::get_system_id()},
                    {"__CXY_PID_", std::to_string(get_current_pid())},
                    {"__CXY_UID_", user.bLogin ? user.userId : std::string()},
                    {"__CXY_TOKEN_", user.bLogin ? user.token : std::string()}
                }}
            };
            m_browser->RunScriptAsync(wxString::Format(
                "if (window.location.origin === 'http://localhost:9090' && window.location.hash === '#/Guide/addPrinter') "
                "window.handleStudioCmd(%s);", response.dump(-1, ' ', true)));
            return;
        }
#endif

        if (strCmd == "close_page") {
            this->EndModal(wxID_CANCEL);
        }
        if (strCmd == "user_clause") {
            wxString strAction = j["data"]["action"];

            if (strAction == "refuse") {
                // CloseTheApp
                this->EndModal(wxID_OK);

                m_MainPtr->mainframe->Close(); // Refuse Clause, App quit immediately
            }
        } else if (strCmd == "user_private_choice") {
            wxString strAction = j["data"]["action"];

            if (strAction == "agree") {
                PrivacyUse = true;
            } else {
                PrivacyUse = false;
            }
        }
        else if (strCmd == "request_userguide_profile") {

            //添加/移除耗材
            json m_Res = json::object();
            m_Res["command"] = "response_userguide_profile";
            m_Res["sequence_id"] = "10001";
            m_Res["response"]        = m_ProfileJson;
            set_guide_cover_urls(m_Res["response"]);
            //m_Res["MachineJson"]     = m_MachineJson;

            string strRoleType = GUI::wxGetApp().app_config->get("role_type");
            m_Res["role_type"] = strRoleType;

            string strColorMode = GUI::wxGetApp().app_config->get("dark_color_mode");
            m_Res["color_mode"] = strColorMode;

            PresetCollection* presetCollect = &wxGetApp().preset_bundle->printers;
            if (presetCollect)
            {
              Preset selectPreset = presetCollect->get_selected_preset();
              string strPrintName = selectPreset.name;
              string printer_model = selectPreset.config.option<ConfigOptionString>("printer_model", true)->value;
              m_Res["printName"] = strPrintName;
              m_Res["modelName"] = printer_model;

              ConfigOptionFloats* option = selectPreset.config.option<ConfigOptionFloats>("nozzle_diameter");
              if (option && (option->size() > 0))
              {
                  m_Res["nozzleSelect"] = option->get_at(0);
              }
            }

            //wxString strJS = wxString::Format("handleStudioCmd(%s)", m_Res.dump(-1, ' ', false, json::error_handler_t::ignore));
            wxString strJS = wxString::Format("handleStudioCmd(%s)", m_Res.dump(-1, ' ', true));

            BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnScriptMessage;request_userguide_profile:" << strJS.c_str();
            wxGetApp().CallAfter([this,strJS] { RunScript(strJS); });
        }
        else if (strCmd == "request_userguide_profile_printer") 
        {
            //添加/移除打印机
            json m_Res = json::object();
            m_Res["command"] = "response_userguide_profile";
            m_Res["sequence_id"] = "10001";
            m_Res["response"]        = m_ProfileJson;
            set_guide_cover_urls(m_Res["response"]);
			m_Res["MachineJson"]     = m_MachineJson;
            m_Res["user_preset"] = json::array(); 
            
            string strRoleType = GUI::wxGetApp().app_config->get("role_type");
            m_Res["role_type"] = strRoleType; 

            string strColorMode = GUI::wxGetApp().app_config->get("dark_color_mode");
            m_Res["color_mode"] = strColorMode; 

            //用户预设所需信息
            PresetCollection* presetColl = &wxGetApp().preset_bundle->printers;
            if (presetColl) 
            {
                const std::deque<Preset> presetsDeque = presetColl->get_presets();
                for (int i = 0; i < presetsDeque.size(); i++)
                {
                    Preset preset = presetsDeque[i];
                    if ((preset.is_visible) && (preset.is_user())) 
                    {
                        json presetInfo;

                        presetInfo["printer_name"] = preset.name;
                        ConfigOptionString *printer_model = preset.config.option<ConfigOptionString>("printer_model", true);
                        if(printer_model)
                        {
                            presetInfo["printer_model"] = printer_model->value;
                        }
                        else
                        {
                            presetInfo["printer_model"] = "";
                        }
                        ConfigOptionEnum<GCodeFlavor> *gcode_flavor = preset.config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor");
                        if(gcode_flavor)
                        {
                            presetInfo["gcode_flavor"] = gcode_flavor->serialize();
                        }
                        else
                        {
                            presetInfo["gcode_flavor"] = "Marlin";
                        }
                        ConfigOptionFloats* option = preset.config.option<ConfigOptionFloats>("nozzle_diameter");
                        if(option && option->size() > 0)
                        {
                            presetInfo["nozzle_diameter"] = option->get_at(0);
                        }
                        else
                        {
                            presetInfo["nozzle_diameter"] = 0.4;
                        }
                        
                        presetInfo["user_presets"] = preset.m_is_user_printer_hidden;

                        int  x = 0, y = 0;
                        ConfigOptionPoints *old_exclude_area_option = preset.config.option<ConfigOptionPoints>("printable_area", true);
                        if(old_exclude_area_option)
                        {
                            Pointfs old_exclude_area = old_exclude_area_option->values;
                            if (old_exclude_area.size() >= 4) 
                            {
                                x = static_cast<int>(old_exclude_area[2].x() - old_exclude_area[0].x());
                                y = static_cast<int>(old_exclude_area[2].y() - old_exclude_area[0].y());
                            }
                        }
                        ConfigOptionFloat *printable_height_option = preset.config.option<ConfigOptionFloat>("printable_height", true);
                        if(printable_height_option)
                        {
                            int z = static_cast<int>(printable_height_option->value);
                            presetInfo["dimensions"] = {{"x", x}, {"y", y}, {"z", z}};
                        }
                        else
                        {
                            presetInfo["dimensions"] = {{"x", x}, {"y", y}, {"z", 0}};
                        }
                        m_Res["user_preset"].push_back(presetInfo);
                    }
                }
            }

            wxString strJS = wxString::Format("handleStudioCmd(%s)", m_Res.dump(-1, ' ', true));
            BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnScriptMessage;request_userguide_profile:" << strJS.c_str();
            wxGetApp().CallAfter([this,strJS] { RunScript(strJS); });
        }
        else if (strCmd == "request_custom_filaments") {
            wxString strJS = update_custom_filaments();
            wxGetApp().CallAfter([this, strJS] { RunScript(strJS); });
        }
        else if (strCmd == "create_custom_filament") {
            this->EndModal(wxID_OK);
            wxQueueEvent(wxGetApp().plater(), new SimpleEvent(EVT_CREATE_FILAMENT));
        } else if (strCmd == "modify_custom_filament") {
            m_editing_filament_id = j["id"];
            this->EndModal(wxID_EDIT);
        }
        else if (strCmd == "save_userguide_models")
        {
            std::vector<NozzleSelected> nozzle_selected;
            std::set<std::string> selected_filaments;
            std::set<std::string> un_selected_filaments;
            json MSelected = j["data"];
            std::map<std::string, std::string> OldMSelectedMap;
            int nModel = m_ProfileJson["model"].size();
            for (int m = 0; m < nModel; m++) {
                json TmpModel = m_ProfileJson["model"][m];
                if(!TmpModel["nozzle_selected"].get<std::string>().empty())
                    OldMSelectedMap.emplace(TmpModel["model"].get<std::string>(),TmpModel["nozzle_selected"].get<std::string>());
                m_ProfileJson["model"][m]["nozzle_selected"] = "";

                for (auto it = MSelected.begin(); it != MSelected.end(); ++it) {
                    json OneSelect = it.value();

                    std::string s1 = TmpModel["model"].get<std::string>();
                    std::string s2 = OneSelect["model"].get<std::string>();
                    if (s1.compare(s2) == 0) {
                        m_ProfileJson["model"][m]["nozzle_selected"] = OneSelect["nozzle_diameter"];
                        NozzleSelected nozzle;
                        nozzle.model = TmpModel["model"].get<std::string>();
                        nozzle.index = m;
                        auto select_diameters = Loc_GetMaterials(OneSelect["nozzle_diameter"]);
                        nozzle.selected_size = Loc_GetMaterials(OneSelect["nozzle_diameter"]).size();
                        nozzle.diameters = Loc_GetMaterials(TmpModel["nozzle_diameter"]);
                        nozzle.selected.resize(nozzle.diameters.size());
                        for (int i = 0; i < nozzle.diameters.size(); ++i)
                        {
                            auto it =  std::find(select_diameters.begin(),select_diameters.end(),nozzle.diameters[i]);
                            if(it != select_diameters.end())
                                nozzle.selected[i] = 1;
                            else
                                nozzle.selected[i] = 0;
                        }
                        nozzle_selected.emplace_back(nozzle);
                        break;
                    }
                }
            }


            for (int i=0; i< nozzle_selected.size(); ++i)
            {
                const NozzleSelected& nozzle = nozzle_selected[i];

                if (m_ProfileJson["model"][nozzle.index]["materials"].is_string())
                {
                    std::vector<std::string> materials = Loc_GetMaterials(m_ProfileJson["model"][nozzle.index]["materials"]);
                    if (nozzle.selected_size > 0)
                    {
                        for (auto& material : materials)
                        {
                           bool bFindDefault = false;
                           if (m_ProfileJson["filament"].contains(material))
                           {
                                //判断耗材是否支持当前的喷嘴
                               for (int i = 0; i < nozzle.diameters.size(); ++i)
                                {
                                    if(nozzle.selected[i] > 0)
                                    {
                                        std::string new_models = nozzle.model + "++" + nozzle.diameters[i];
                                        if(m_ProfileJson["filament"][material]["models"].get<std::string>().find(new_models) != std::string::npos)
                                        {
                                            bFindDefault = true;
                                            selected_filaments.emplace(material);
                                        }
                                            
                                    }
                                }
                           }
                            if(!bFindDefault)
                            {
                                size_t pos = material.find("@");
                                if(pos == std::string::npos) {
                                    for (int i = 0; i < nozzle.diameters.size(); ++i)
                                    {
                                        if(nozzle.selected[i] > 0)
                                        {
                                            std::string new_material = material + " @" + nozzle.model;
                                            if (m_ProfileJson["filament"].contains(new_material)) {
                                                selected_filaments.emplace(new_material);
                                            } else {
                                                new_material += " " + nozzle.diameters[i] + " nozzle";
                                                if (m_ProfileJson["filament"].contains(new_material))
                                                    selected_filaments.emplace(new_material);
                                            }
                                        }
                                    }
                                }
                            };
                        }
                    }
                    else
                    {
                        for (auto& material : materials)
                        {
                            if (m_ProfileJson["filament"].contains(material))
                                un_selected_filaments.emplace(material);
                            else{
                                size_t pos = material.find("@");
                                if(pos == std::string::npos) {
                                    for (int i = 0; i < nozzle.diameters.size(); ++i)
                                    {
                                        if(nozzle.selected[i] > 0)
                                        {
                                            std::string new_material = material + " @" + nozzle.model;
                                            if (m_ProfileJson["filament"].contains(new_material)) {
                                                un_selected_filaments.emplace(new_material);
                                            } else {
                                                new_material += " " + nozzle.diameters[i] + " nozzle";
                                                if (m_ProfileJson["filament"].contains(new_material))
                                                    un_selected_filaments.emplace(new_material);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            std::vector<std::string> diff_material;
            std::set_difference(
                un_selected_filaments.begin(), un_selected_filaments.end(), 
                selected_filaments.begin(), selected_filaments.end(),
                std::inserter(diff_material, diff_material.begin()));

            // set default material
            for (auto& material : selected_filaments)
            {
                if (m_ProfileJson["filament"].contains(material))
                {
                    m_ProfileJson["filament"][material]["selected"] = 1;
                }
            }
            // remove un-used material
            for (auto& material : diff_material)
            {
                if (m_ProfileJson["filament"].contains(material))
                {
                    m_ProfileJson["filament"][material]["selected"] = 0;
                }
            }

             
            //处理打印机用户预设
            m_appconfig_new.set_userPresets("",true);
            PresetCollection* presetColl = &wxGetApp().preset_bundle->printers;
            if (presetColl)
            {
                for (int i = 0; i < presetColl->get_presets().size(); i++)
                {
                    Preset& preset = presetColl->preset(i,true);  //true 返回  false 当前的copy
                    if ((preset.is_visible) && (preset.is_user()))
                    {
                        preset.m_is_user_printer_hidden = true;
                        string strModelName = preset.name;

                        json useSelected = j["user_data"];
                        for (auto it = useSelected.begin(); it != useSelected.end(); ++it)
                        {
                            json useInfo = it.value();
                            std::string sFrontName = useInfo["name"].get<std::string>();
                            if(strModelName == sFrontName && (!strModelName.empty() && !sFrontName.empty()))
                            {
                                preset.m_is_user_printer_hidden = false;
                                m_appconfig_new.set_userPresets(strModelName);
                            }
                        }
                    }
                }

                const Preset& presetSelect = presetColl->get_selected_preset();
                if(false == presetSelect.m_is_user_printer_hidden)
                {
                    size_t idxCurrent = presetColl->get_selected_idx();
                    size_t idx_new = idxCurrent + 1;
                    if (idx_new < presetColl->size())
                    {
                        // for (; idx_new < presetColl->size() && !presetColl->preset(idx_new,true).is_visible; ++idx_new);
                        while ( idx_new < presetColl->size() &&
                              (!presetColl->preset(idx_new, true).is_visible || !presetColl->preset(idx_new, true).m_is_user_printer_hidden))
                        {
                            ++idx_new;
                        }
                    }
                    if (idx_new == presetColl->size())
                    {
                        // for (idx_new = idxCurrent - 1; idx_new > 0 && !presetColl->preset(idx_new,true).is_visible; --idx_new);
                        idx_new = idxCurrent - 1;
                        while (idx_new > 0 && 
                              (!presetColl->preset(idx_new, true).is_visible || !presetColl->preset(idx_new, true).m_is_user_printer_hidden))
                        {
                            --idx_new;
                        }
                    }
                    //presetColl->select_preset(idx_new);

                    Preset& selPreset = presetColl->preset(idx_new);
                    string strName = selPreset.name;
                    wxGetApp().get_tab(Preset::TYPE_PRINTER)->select_preset(strName);
                }
            }
        }
        else if (strCmd == "save_userguide_filaments") {
            //reset
            for (auto it = m_ProfileJson["filament"].begin(); it != m_ProfileJson["filament"].end(); ++it)
            {
                m_ProfileJson["filament"][it.key()]["selected"] = 0;
            }

            json fSelected = j["data"]["filament"];
            int nF = fSelected.size();
            for (int m = 0; m < nF; m++)
            {
                std::string fName = fSelected[m];

                m_ProfileJson["filament"][fName]["selected"] = 1;
            }
        }
        else if (strCmd == "user_guide_finish") {
            std::string m_curPrinterPresetName  = GUI::wxGetApp().app_config->get("presets", PRESET_PRINTER_NAME);
            std::string m_curFilamentPresetName = GUI::wxGetApp().app_config->get("presets", PRESET_FILAMENT_NAME);
            std::string m_curProcessPresetName  = GUI::wxGetApp().app_config->get("presets", PRESET_PRINT_NAME);

            SaveProfile();

           m_curPrinterPresetName  = GUI::wxGetApp().app_config->get("presets", PRESET_PRINTER_NAME);
           m_curFilamentPresetName = GUI::wxGetApp().app_config->get("presets", PRESET_FILAMENT_NAME);
           m_curProcessPresetName  = GUI::wxGetApp().app_config->get("presets", PRESET_PRINT_NAME);

            std::string oldregion = m_ProfileJson["region"];
            bool        bLogin    = false;
            if (m_Region != oldregion) {
                AppConfig* config = GUI::wxGetApp().app_config;
                std::string country_code = config->get_country_code();
                NetworkAgent* agent = wxGetApp().getAgent();
                if (agent) {
                    agent->set_country_code(country_code);
                    if (wxGetApp().is_user_login()) {
                        bLogin = true;
                        agent->user_logout();
                    }
                }
            }

            this->EndModal(wxID_OK);

            if (InstallNetplugin)
                GUI::wxGetApp().CallAfter([this] { GUI::wxGetApp().ShowDownNetPluginDlg(); });

            if (bLogin)
                GUI::wxGetApp().CallAfter([this] { login(); });
        }
        else if (strCmd == "user_guide_cancel") {
            this->EndModal(wxID_CANCEL);
            this->Close();
        } else if (strCmd == "save_region") {
            m_Region = j["region"];
        }
        else if (strCmd == "network_plugin_install") {
            std::string sAction = j["data"]["action"];

            if (sAction == "yes") {
                if (!network_plugin_ready)
                    InstallNetplugin = true;
                else //already ready
                    InstallNetplugin = false;
            }
            else
                InstallNetplugin = false;
        }
    } catch (std::exception &e) {
        // wxMessageBox(e.what(), "json Exception", MB_OK);
        BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnScriptMessage;Error:" << e.what();
    }
}

void GuideFrame::RunScript(const wxString &javascript)
{
    // Remember the script we run in any case, so the next time the user opens
    // the "Run Script" dialog box, it is shown there for convenient updating.
    //m_javascript = javascript;

    // wxLogMessage("Running JavaScript:\n%s\n", javascript);

    if (!m_browser) return;

    WebView::RunScript(m_browser, javascript);
}

#if wxUSE_WEBVIEW_IE
void GuideFrame::OnRunScriptObjectWithEmulationLevel(wxCommandEvent &WXUNUSED(evt))
{
    wxWebViewIE::MSWSetModernEmulationLevel();
    RunScript("function f(){var person = new Object();person.name = 'Foo'; \
    person.lastName = 'Bar';return person;}f();");
    wxWebViewIE::MSWSetModernEmulationLevel(false);
}

void GuideFrame::OnRunScriptDateWithEmulationLevel(wxCommandEvent &WXUNUSED(evt))
{
    wxWebViewIE::MSWSetModernEmulationLevel();
    RunScript("function f(){var d = new Date('10/08/2017 21:30:40'); \
    var tzoffset = d.getTimezoneOffset() * 60000; return \
    new Date(d.getTime() - tzoffset);}f();");
    wxWebViewIE::MSWSetModernEmulationLevel(false);
}

void GuideFrame::OnRunScriptArrayWithEmulationLevel(wxCommandEvent &WXUNUSED(evt))
{
    wxWebViewIE::MSWSetModernEmulationLevel();
    RunScript("function f(){ return [\"foo\", \"bar\"]; }f();");
    wxWebViewIE::MSWSetModernEmulationLevel(false);
}
#endif

/**
 * Callback invoked when a loading error occurs
 */
void GuideFrame::OnError(wxWebViewEvent &evt)
{
#define WX_ERROR_CASE(type) \
    case type: category = #type; break;

    wxString category;
    switch (evt.GetInt()) {
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_CONNECTION);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_CERTIFICATE);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_AUTH);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_SECURITY);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_NOT_FOUND);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_REQUEST);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_USER_CANCELLED);
        WX_ERROR_CASE(wxWEBVIEW_NAV_ERR_OTHER);
    }

    // wxLogMessage("%s", "Error; url='" + evt.GetURL() + "', error='" +
    // category + " (" + evt.GetString() + ")'");

    // Show the info bar with an error
    // m_info->ShowMessage(_L("An error occurred loading ") + evt.GetURL() +
    // "\n" + "'" + category + "'", wxICON_ERROR);
    BOOST_LOG_TRIVIAL(trace) << "GuideFrame::OnError: An error occurred loading " << evt.GetURL() << category;

    UpdateState();
}

void GuideFrame::OnScriptResponseMessage(wxCommandEvent &WXUNUSED(evt))
{
    // if (!m_response_js.empty())
    //{
    //    RunScript(m_response_js);
    //}

    // RunScript("This is a message to Web!");
    // RunScript("postMessage(\"AABBCCDD\");");
}

bool GuideFrame::IsFirstUse()
{
    wxString    strUse;
    std::string strVal = wxGetApp().app_config->get(std::string(m_SectionName.mb_str()), "finish");
    if (strVal == "1")
        return false;

    if (bbl_bundle_rsrc == true)
        return true;

    return true;
}

/*int GuideFrame::CopyDir(const boost::filesystem::path &from_dir, const boost::filesystem::path &to_dir)
{
    if (!boost::filesystem::is_directory(from_dir)) return -1;
    // i assume to_dir.parent surely exists
    if (!boost::filesystem::is_directory(to_dir)) boost::filesystem::create_directory(to_dir);
    for (auto &dir_entry : boost::filesystem::directory_iterator(from_dir)) {
        if (!boost::filesystem::is_directory(dir_entry.path())) {
            std::string    em;
            CopyFileResult cfr = copy_file(dir_entry.path().string(), (to_dir / dir_entry.path().filename()).string(), em, false);
            if (cfr != SUCCESS) { BOOST_LOG_TRIVIAL(error) << "Error when copying files from " << from_dir << " to " << to_dir << ": " << em; }
        } else {
            CopyDir(dir_entry.path(), to_dir / dir_entry.path().filename());
        }
    }

    return 0;
}*/

int GuideFrame::SaveProfile()
{
    // SoftFever: don't collect info
    //privacy
    // if (PrivacyUse == true) {
    //     m_MainPtr->app_config->set(std::string(m_SectionName.mb_str()), "privacyuse", "1");
    // } else
    //     m_MainPtr->app_config->set(std::string(m_SectionName.mb_str()), "privacyuse", "0");

    m_MainPtr->app_config->set("region", m_Region);

    //finish
    m_MainPtr->app_config->set(std::string(m_SectionName.mb_str()), "finish", "1");

    m_MainPtr->app_config->save();

    //Load BBS Conf
    /*wxString strConfPath = wxGetApp().app_config->config_path();
    json     jCfg;
    std::ifstream(w2s(strConfPath)) >> jCfg;

    //model
    jCfg["models"] = json::array();
    int nM         = m_ProfileJson["model"].size();
    int nModelChoose    = 0;
    for (int m = 0; m < nM; m++)
    {
        json amodel = m_ProfileJson["model"][m];

        amodel["nozzle_diameter"] = amodel["nozzle_selected"];
        amodel.erase("nozzle_selected");
        amodel.erase("preview");
        amodel.erase("sub_path");
        amodel.erase("cover");
        amodel.erase("materials");

        std::string ss = amodel["nozzle_diameter"];
        if (ss.compare("") != 0) {
            nModelChoose++;
            jCfg["models"].push_back(amodel);
        }
    }
    if (nModelChoose == 0)
        jCfg.erase("models");

    if (nModelChoose > 0) {
        // filament
        jCfg["filaments"] = json::array();
        for (auto it = m_ProfileJson["filament"].begin(); it != m_ProfileJson["filament"].end(); ++it) {
            if (it.value()["selected"] == 1) { jCfg["filaments"].push_back(it.key()); }
        }

        // Preset
        jCfg["presets"]["filaments"] = json::array();
        jCfg["presets"]["filaments"].push_back(jCfg["filaments"][0]);

        std::string PresetMachine  = m_ProfileJson["machine"][0]["name"];
        jCfg["presets"]["machine"] = PresetMachine;

        int nTotal = m_ProfileJson["process"].size();
        int nSet   = nTotal / 2;
        if (nSet > 0) nSet--;

        std::string sMode          = m_ProfileJson["process"][nSet]["name"];
        jCfg["presets"]["process"] = sMode;

    } else {
        jCfg["presets"]["filaments"] = json::array();
        jCfg["presets"]["filaments"].push_back("Default Filament");

        jCfg["presets"]["machine"] = "Default Printer";

        jCfg["presets"]["process"] = "Default Setting";
    }

    std::string sOut = jCfg.dump(4, ' ', false);

    std::ofstream output_file(w2s(strConfPath));
    output_file << sOut;
    output_file.close();

    //Copy Profiles
    if (bbl_bundle_rsrc)
    {
        CopyDir(rsrc_vendor_dir,vendor_dir);
    }*/

    //set filaments to app_config
    const std::string &section_name = AppConfig::SECTION_FILAMENTS;
    std::map<std::string, std::string> section_new;
    m_appconfig_new.clear_section(section_name);
    for (auto it = m_ProfileJson["filament"].begin(); it != m_ProfileJson["filament"].end(); ++it) {
        if (it.value()["selected"] == 1){
            section_new[it.key()] = "true";
        }
    }

    m_appconfig_new.set_section(section_name, section_new);
    
    m_MainPtr->save_user_default_filaments(&m_appconfig_new);
    if (m_page == BBL_FILAMENT_ONLY) {
        // LoadProfile already copied the installed printers. This page cannot edit them.
        m_appconfig_new.set_userPresets(*m_MainPtr->app_config);
        return 0;
    }
    //set vendors to app_config
    Slic3r::AppConfig::VendorMap empty_vendor_map;
    m_appconfig_new.set_vendors(empty_vendor_map);
    for (auto it = m_ProfileJson["model"].begin(); it != m_ProfileJson["model"].end(); ++it)
    {
        if (it.value().is_object()) {
            json temp_model = it.value();
            std::string model_name = temp_model["model"];
            std::string vendor_name = temp_model["vendor"];
            std::string selected = temp_model["nozzle_selected"];
            boost::trim(selected);
            std::string nozzle;
            while (selected.size() > 0) {
                auto pos = selected.find(';');
                if (pos != std::string::npos) {
                    nozzle   = selected.substr(0, pos);
                    m_appconfig_new.set_variant(vendor_name, model_name, nozzle, "true");
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("vendor_name %1%, model_name %2%, nozzle %3% selected")%vendor_name %model_name %nozzle;
                    selected = selected.substr(pos + 1);
                    boost::trim(selected);
                }
                else {
                    m_appconfig_new.set_variant(vendor_name, model_name, selected, "true");
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format("vendor_name %1%, model_name %2%, nozzle %3% selected")%vendor_name %model_name %selected;
                    break;
                }
            }
        }
    }

    //m_appconfig_new

    return 0;
}

static std::set<std::string> get_new_added_presets(const std::map<std::string, std::string>& old_data, const std::map<std::string, std::string>& new_data)
{
    auto get_aliases = [](const std::map<std::string, std::string>& data) {
        std::set<std::string> old_aliases;
        for (auto item : data) {
            const std::string& name = item.first;
            size_t pos = name.find("@");
            old_aliases.emplace(pos == std::string::npos ? name : name.substr(0, pos-1));
        }
        return old_aliases;
    };

    std::set<std::string> old_aliases = get_aliases(old_data);
    std::set<std::string> new_aliases = get_aliases(new_data);
    std::set<std::string> diff;
    std::set_difference(new_aliases.begin(), new_aliases.end(), old_aliases.begin(), old_aliases.end(), std::inserter(diff, diff.begin()));

    return diff;
}

static std::string get_first_added_preset(const std::map<std::string, std::string>& old_data, const std::map<std::string, std::string>& new_data)
{
    std::set<std::string> diff = get_new_added_presets(old_data, new_data);
    if (diff.empty())
        return std::string();
    return *diff.begin();
}

static bool removes_active_filament(const PresetBundle &bundle, const AppConfig &current, const AppConfig &selection)
{
    // Check every slot, including presets installed under an earlier name.
    const auto removed = [&](const std::string &name) {
        const Preset *preset = bundle.filaments.find_preset(name);
        if (!preset || !preset->is_system)
            return false;
        Preset probe = *preset;
        probe.set_visible_from_appconfig(current);
        if (!probe.is_visible)
            return false;
        probe.set_visible_from_appconfig(selection);
        return !probe.is_visible;
    };
    return removed(bundle.filaments.get_selected_preset_name()) ||
           std::any_of(bundle.filament_presets.begin(), bundle.filament_presets.end(), removed);
}

bool GuideFrame::apply_config(GuidePage page, const AppConfig &selection, AppConfig *app_config,
                              PresetBundle *preset_bundle, const PresetUpdater *updater, bool& apply_keeped_changes,
                              PresetRefresh* refresh)
{
    if (refresh)
        *refresh = PresetRefresh::Full;
    const auto enabled_vendors = selection.vendors();
    const auto old_enabled_vendors = app_config->vendors();

    const auto enabled_filaments = selection.has_section(AppConfig::SECTION_FILAMENTS) ? selection.get_section(AppConfig::SECTION_FILAMENTS) : std::map<std::string, std::string>();
    const auto old_enabled_filaments = app_config->has_section(AppConfig::SECTION_FILAMENTS) ? app_config->get_section(AppConfig::SECTION_FILAMENTS) : std::map<std::string, std::string>();

    // Changing the list of choices must not reload the project's edited presets.
    if (page == BBL_FILAMENT_ONLY && enabled_vendors == old_enabled_vendors && !enabled_filaments.empty()) {
        if (enabled_filaments == old_enabled_filaments) {
            if (refresh)
                *refresh = PresetRefresh::Unchanged;
            return true;
        }
        if (!removes_active_filament(*preset_bundle, *app_config, selection)) {
            app_config->set_section(AppConfig::SECTION_FILAMENTS, enabled_filaments);
            app_config->set_dirty();
            for (Preset &preset : preset_bundle->filaments)
                preset.set_visible_from_appconfig(*app_config);
            preset_bundle->filaments.get_edited_preset().set_visible_from_appconfig(*app_config);
            if (refresh)
                *refresh = PresetRefresh::FilamentList;
            return true;
        }
    }

    bool check_unsaved_preset_changes = false;
    std::vector<std::string> install_bundles;
    std::vector<std::string> remove_bundles;
    const auto vendor_dir = (boost::filesystem::path(Slic3r::data_dir()) / PRESET_SYSTEM_DIR).make_preferred();
    for (const auto &it : enabled_vendors) {
        if (it.second.size() > 0) {
            auto vendor_file = vendor_dir/(it.first + ".json");
            if (!fs::exists(vendor_file) || get_version_from_json(vendor_file.string()) == Semver()) {
                install_bundles.emplace_back(it.first);
            }
        }
    }

    //add the removed vendor bundles
    for (const auto &it : old_enabled_vendors) {
        if (it.second.size() > 0) {
            if (enabled_vendors.find(it.first) != enabled_vendors.end())
                continue;
            auto vendor_file = vendor_dir/(it.first + ".json");
            if (fs::exists(vendor_file)) {
                remove_bundles.emplace_back(it.first);
            }
        }
    }

    check_unsaved_preset_changes = (enabled_vendors != old_enabled_vendors) || (enabled_filaments != old_enabled_filaments);
    wxString header = _L("The configuration package is changed in previous Config Guide");
    wxString caption = _L("Configuration package changed");
    int act_btns = ActionButtons::KEEP|ActionButtons::SAVE;

    if (check_unsaved_preset_changes &&
        !wxGetApp().check_and_keep_current_preset_changes(caption, header, act_btns, &apply_keeped_changes))
        return false;

    if (install_bundles.size() > 0) {
        // Install bundles from resources.
        // Don't create snapshot - we've already done that above if applicable.
        if (! updater->install_bundles_rsrc(std::move(install_bundles), false))
            return false;
    } else {
        BOOST_LOG_TRIVIAL(info) << "No bundles need to be installed from resource directory";
    }

    // Not remove, because these bundles may be updated
    //if (remove_bundles.size() > 0) {
    //    //remove unused bundles
    //    for (const auto &it : remove_bundles) {
    //        auto vendor_file = vendor_dir/(it + ".json");
    //        auto sub_dir = vendor_dir/(it);
    //        if (fs::exists(vendor_file))
    //            fs::remove(vendor_file);
    //        if (fs::exists(sub_dir))
    //            fs::remove_all(sub_dir);
    //    }
    //} else {
    //    BOOST_LOG_TRIVIAL(info) << "No bundles need to be removed";
    //}

    std::string preferred_model;
    std::string preferred_variant;
    PrinterTechnology preferred_pt = ptFFF;
    auto get_preferred_printer_model = [preset_bundle, enabled_vendors, old_enabled_vendors, preferred_pt](const std::string& bundle_name, std::string& variant) {
        const auto config = enabled_vendors.find(bundle_name);
        if (config == enabled_vendors.end())
            return std::string();

        const std::map<std::string, std::set<std::string>>& model_maps = config->second;
        //for (const auto& vendor_profile : preset_bundle->vendors) {
        for (const auto model_it: model_maps) {
            if (model_it.second.size() > 0) {
                // Keep all enabled nozzle variants, but prefer the standard 0.4 mm nozzle
                // for the printer selected after completing the configuration guide.
                const auto default_variant = model_it.second.find("0.4");
                variant = default_variant != model_it.second.end() ? *default_variant : *model_it.second.begin();
                const auto config_old = old_enabled_vendors.find(bundle_name);
                if (config_old == old_enabled_vendors.end())
                    return model_it.first;
                const auto model_it_old = config_old->second.find(model_it.first);
                if (model_it_old == config_old->second.end())
                    return model_it.first;
                else if (model_it_old->second != model_it.second) {
                    for (const auto& var : model_it.second)
                        if (model_it_old->second.find(var) == model_it_old->second.end()) {
                            variant = var;
                            return model_it.first;
                        }
                }
            }
        }
        //}
        if (!variant.empty())
            variant.clear();
        return std::string();
    };
    // Prusa printers are considered first, then 3rd party.
    if (preferred_model = get_preferred_printer_model(PresetBundle::BBL_BUNDLE, preferred_variant);
        preferred_model.empty()) {
        for (const auto& bundle : enabled_vendors) {
            if (bundle.first == PresetBundle::BBL_BUNDLE) { continue; }
            if (preferred_model = get_preferred_printer_model(bundle.first, preferred_variant);
                !preferred_model.empty())
                    break;
        }
    }

    std::string first_added_filament;
    auto get_first_added_material_preset = [&selection, app_config](const std::string& section_name, std::string& first_added_preset) {
        if (selection.has_section(section_name)) {
            // get first of new added preset names
            const std::map<std::string, std::string>& old_presets = app_config->has_section(section_name) ? app_config->get_section(section_name) : std::map<std::string, std::string>();
            first_added_preset = get_first_added_preset(old_presets, selection.get_section(section_name));
        }
    };
    // Not switch filament
    //get_first_added_material_preset(AppConfig::SECTION_FILAMENTS, first_added_filament);

    //update the app_config
    app_config->set_section(AppConfig::SECTION_FILAMENTS, enabled_filaments);
    app_config->set_vendors(selection);
    app_config->set_userPresets(selection);

    if (check_unsaved_preset_changes)
        preset_bundle->load_presets(*app_config, ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem,
                                    {preferred_model, preferred_variant, first_added_filament, std::string()});

    // Update the selections from the compatibilty.
    preset_bundle->export_selections(*app_config);

    return true;
}

bool GuideFrame::run()
{
    //BOOST_LOG_TRIVIAL(info) << boost::format("Running ConfigWizard, reason: %1%, start_page: %2%") % reason % start_page;

    m_preset_refresh = PresetRefresh::Full;
    GUI_App &app = wxGetApp();

    //p->set_run_reason(reason);
    //p->set_start_page(start_page);
    app.preset_bundle->export_selections(*app.app_config);

    BOOST_LOG_TRIVIAL(info) << "GuideFrame before ShowModal";
    // display position
    int main_frame_display_index = wxDisplay::GetFromWindow(wxGetApp().mainframe);
    int guide_display_index = wxDisplay::GetFromWindow(this);
    
    if (main_frame_display_index != guide_display_index) {
        wxDisplay display    = wxDisplay(main_frame_display_index);
        wxRect    screenRect = display.GetGeometry();
        int       guide_x    = screenRect.x + (screenRect.width - this->GetSize().GetWidth()) / 2;
        int       guide_y    = screenRect.y + (screenRect.height - this->GetSize().GetHeight()) / 2;
        this->SetPosition(wxPoint(guide_x, guide_y));
    }

    // Legacy selection dialog implementation (wxWidgets) kept for reference
    //int result = 0;
    //if(m_page == GuidePage::BBL_MODELS_ONLY)
    //{
    //    SelectPrinterPresetDialog dlg(m_ProfileJson, wxGetApp().mainframe);
    //    result = dlg.ShowModal();
    //    if (result == wxID_OK)
    //    {
    //        SaveProfile();
    //    }
    //}
    //else
    //{
    //    result = this->ShowModal();
    //}

    //不要标题栏
    //this->SetWindowStyle(wxFRAME_NO_TASKBAR | wxFRAME_TOOL_WINDOW);

    int result = this->ShowModal();

    if (result == wxID_OK) {
        bool apply_keeped_changes = false;
        BOOST_LOG_TRIVIAL(info) << "GuideFrame returned ok";
        if (!apply_config(m_page, m_appconfig_new, app.app_config, app.preset_bundle, app.preset_updater, apply_keeped_changes, &m_preset_refresh))
            return false;

        if (apply_keeped_changes)
            app.apply_keeped_preset_modifications();

        app.app_config->set_legacy_datadir(false);
        if (requires_preset_reload()) {
            app.update_mode();
        } else if (m_preset_refresh == PresetRefresh::FilamentList) {
            // Card dropdowns rebuild on open. Only the editor keeps a live list.
            if (auto* tab = app.get_tab(Preset::TYPE_FILAMENT))
                tab->update_preset_choice();
        }
        // BBS
        //app.obj_manipul()->update_ui_from_settings();
        BOOST_LOG_TRIVIAL(info) << "GuideFrame applied";
        this->Close();
#if CUSTOM_CXCLOUD
        UpdateParams::getInstance().checkParamsNeedUpdate();
#endif
        return true;
    } else if (result == wxID_CANCEL) {
        BOOST_LOG_TRIVIAL(info) << "GuideFrame cancelled";
        if (app.preset_bundle->printers.only_default_printers()) {
            //we install the default here
            bool apply_keeped_changes = false;
            //clear filament section and use default materials
            app.app_config->set_variant(PresetBundle::BBL_BUNDLE,
                PresetBundle::BBL_DEFAULT_PRINTER_MODEL, PresetBundle::BBL_DEFAULT_PRINTER_VARIANT, "true");
            app.app_config->clear_section(AppConfig::SECTION_FILAMENTS);
            app.preset_bundle->load_selections(*app.app_config, {PresetBundle::BBL_DEFAULT_PRINTER_MODEL, PresetBundle::BBL_DEFAULT_PRINTER_VARIANT, PresetBundle::BBL_DEFAULT_FILAMENT, std::string()});

            app.app_config->set_legacy_datadir(false);
            app.update_mode();
            return true;
        }
        else
            return false;
    } else if (result == wxID_EDIT) {
        this->Close();
        FilamentInfomation *filament_info = new FilamentInfomation();
        filament_info->filament_id        = m_editing_filament_id;
        wxQueueEvent(wxGetApp().plater(), new SimpleEvent(EVT_MODIFY_FILAMENT, filament_info));
        return false;
    }
    else
        return false;
}

int GuideFrame::LoadProfile()
{
    try {
        ProfileFamilyLoader::get_instance()->wait_until_loaded();
        ProfileFamilyLoader::get_instance()->get_result(m_ProfileJson, m_MachineJson, bbl_bundle_rsrc);
        
        const auto enabled_filaments = wxGetApp().app_config->has_section(AppConfig::SECTION_FILAMENTS) ? wxGetApp().app_config->get_section(AppConfig::SECTION_FILAMENTS) : std::map<std::string, std::string>();
        m_appconfig_new.set_vendors(*wxGetApp().app_config);
        m_appconfig_new.set_section(AppConfig::SECTION_FILAMENTS, enabled_filaments);

        for (auto it = m_ProfileJson["model"].begin(); it != m_ProfileJson["model"].end(); ++it)
        {
            if (it.value().is_object()) {
                json& temp_model = it.value();
                std::string model_name = temp_model["model"];
                std::string vendor_name = temp_model["vendor"];
                // Recheck local covers when opening the guide: the loader result may predate a parameter update.
                std::string cover = find_printer_cover(data_dir(), resources_dir(), vendor_name, model_name);
                if (cover.empty())
                    cover = (boost::filesystem::path(resources_dir()) / "images" / "printer_default.png").string();
                boost::replace_all(cover, "\\", "/");
                boost::replace_all(cover, "#", "%23");
                temp_model["cover"] = cover;

                std::string nozzle_diameter = temp_model["nozzle_diameter"];
                std::string selected;
                boost::trim(nozzle_diameter);
                std::string nozzle;
                bool enabled = false, first=true;
                while (nozzle_diameter.size() > 0) {
                    auto pos = nozzle_diameter.find(';');
                    if (pos != std::string::npos) {
                        nozzle   = nozzle_diameter.substr(0, pos);
                        enabled = m_appconfig_new.get_variant(vendor_name, model_name, nozzle);
                        if (enabled) {
                            if (!first)
                                selected += ";";
                            selected += nozzle;
                            first = false;
                        }
                        nozzle_diameter = nozzle_diameter.substr(pos + 1);
                        boost::trim(nozzle_diameter);
                    }
                    else {
                        enabled = m_appconfig_new.get_variant(vendor_name, model_name, nozzle_diameter);
                        if (enabled) {
                            if (!first)
                                selected += ";";
                            selected += nozzle_diameter;
                        }
                        break;
                    }
                }
                temp_model["nozzle_selected"] = selected;
                //m_ProfileJson["model"][a]["nozzle_selected"]
            }
        }

        if (m_ProfileJson["model"].size() == 1) {
            std::string strNozzle = m_ProfileJson["model"][0]["nozzle_diameter"];
            m_ProfileJson["model"][0]["nozzle_selected"]=strNozzle;
        }


        for (auto it = m_ProfileJson["filament"].begin(); it != m_ProfileJson["filament"].end(); ++it) {
            //json temp_filament = it.value();
            std::string filament_name = it.key();
            if (it.value().is_object()) {
                std::string display_name = filament_name;
                if (it.value().contains("name") && it.value()["name"].is_string())
                    display_name = it.value()["name"].get<std::string>();
                m_ProfileJson["filament"][filament_name]["name"] = filament_display_name_with_material_alias(display_name);
            }
            if (enabled_filaments.find(filament_name) != enabled_filaments.end())
                m_ProfileJson["filament"][filament_name]["selected"] = 1;
        }

        //----region
        m_Region = wxGetApp().app_config->get("region");
        if(m_Region.empty())
        {
            wxString strlang = wxGetApp().current_language_code_safe();
            if(strlang == "zh_CN")
            {
                m_Region = "China";
            }
            else
            {
                m_Region = "North America";
            }
        }
        m_ProfileJson["region"] = m_Region;

        m_ProfileJson["network_plugin_install"] = wxGetApp().app_config->get("app","installed_networking");
        m_ProfileJson["network_plugin_compability"] = wxGetApp().is_compatibility_version() ? "1" : "0";
        network_plugin_ready = wxGetApp().is_compatibility_version();
        //write regin into app_config
        wxGetApp().app_config->set("region", m_Region);
        {
            // update the webview region
            std::vector<wxString> prefs;

            wxString strlang = wxGetApp().current_language_code_safe();
            std::string country_code = m_Region;
            std::string use_inches = wxGetApp().app_config->get("use_inches");
            std::string syncPresetEnabled = wxGetApp().app_config->get("sync_user_preset") == "true" ? "1" : "0";

            prefs.push_back(strlang);
            prefs.push_back(wxString(country_code));
            prefs.push_back(wxString(use_inches));
            prefs.push_back(wxString(syncPresetEnabled));

            if (Slic3r::GUI::wxGetApp().mainframe->m_webview)
            {
                Slic3r::GUI::wxGetApp().mainframe->m_webview->sync_preferences(prefs);
            }
        }
    }
    catch (std::exception &e) {
        //wxLogMessage("GUIDE: load_profile_error  %s ", e.what());
        // wxMessageBox(e.what(), "", MB_OK);
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ", error: "<< e.what() <<std::endl;
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", loaded " << m_ProfileJson["filament"].size() << " filaments";
    return 0;
}

void StringReplace(string &strBase, string strSrc, string strDes)
{
    string::size_type pos    = 0;
    string::size_type srcLen = strSrc.size();
    string::size_type desLen = strDes.size();
    pos                      = strBase.find(strSrc, pos);
    while ((pos != string::npos)) {
        strBase.replace(pos, srcLen, strDes);
        pos = strBase.find(strSrc, (pos + desLen));
    }
}


struct AreaInfo
{
    std::string  strModelName;
    std::string  strAreaInfo;
    std::string  strHeightInfo;
};

void GetPrinterArea(json& pm, std::map<string,AreaInfo>& mapInfo)
{
    AreaInfo areaInfo;
    areaInfo.strModelName = "";
    areaInfo.strAreaInfo = "";
    areaInfo.strHeightInfo = "";


    string strInherits = "";
    string strName = "";

    if (pm.contains("name"))
    {
        strName = pm["name"];
    }
    
    if (pm.contains("printer_model"))
    {
        areaInfo.strModelName = pm["printer_model"];
    }

    if (pm.contains("inherits"))
    {
        strInherits = pm["inherits"];
    }

    if(pm.contains("printable_height"))
    {
        areaInfo.strHeightInfo = pm["printable_height"];
    }
    else
    {
        auto it = mapInfo.find(strInherits);
        if(it != mapInfo.end())
        {
            areaInfo.strHeightInfo = it->second.strHeightInfo;
        }
    }

    if (pm.contains("printable_area")) 
    {
        string pt0= "";
        string pt2= "";
        if (pm["printable_area"].is_array()) 
        {
            if (pm["printable_area"].size() < 5) 
            {
                pt0 = pm["printable_area"][0];
                pt2 = pm["printable_area"][2];
            }
            else
            {
                std::vector<Vec2d> vecPt;
                int size = pm["printable_area"].size();
                for (int i = 0; i < size; i++) 
                {
                    std::string point_str = pm["printable_area"][i].get<std::string>();
                    size_t pos = point_str.find('x');
                    double x = std::stod(point_str.substr(0, pos));
                    double y = std::stod(point_str.substr(pos + 1));
                    vecPt.push_back(Vec2d(x, y));
                }

                Geometry::Circled circle = Geometry::circle_ransac(vecPt);
                double dRad = scaled<double>(circle.radius);
                int dDim = (int)((2. * unscaled<double>(dRad))+0.1);
                areaInfo.strAreaInfo = std::to_string(dDim)+"*"+std::to_string(dDim);
            }
        } 
        else if (pm["printable_area"].is_string()) 
        {
            string              printable_area_str = pm["printable_area"];
            std::vector<string> points;
            size_t              start = 0;
            size_t              end   = printable_area_str.find(',');
            while (end != std::string::npos) 
            {
                points.push_back(printable_area_str.substr(start, end - start));
                start = end + 1;
                end   = printable_area_str.find(',', start);
            }
            points.push_back(printable_area_str.substr(start));

            if (points.size() < 5) 
            {
                pt0 = points[0];
                pt2 = points[2];
            }
        }

        if (!pt0.empty() && !pt2.empty()) 
        {
            size_t pos0   = pt0.find('x');
            size_t pos2   = pt2.find('x');
            int    pt0_x  = std::stoi(pt0.substr(0, pos0));
            int    pt0_y  = std::stoi(pt0.substr(pos0 + 1));
            int    pt2_x  = std::stoi(pt2.substr(0, pos2));
            int    pt2_y  = std::stoi(pt2.substr(pos2 + 1));
            int    length = pt2_x - pt0_x;
            int    width  = pt2_y - pt0_y;

            if((length > 0) && (width > 0))
            {
                areaInfo.strAreaInfo = std::to_string(length) + "*" + std::to_string(width);
            }
        }
    }
    else
    {
        auto it = mapInfo.find(strInherits);
        if(it != mapInfo.end())
        {
            areaInfo.strAreaInfo = it->second.strAreaInfo;
        }
    }

    mapInfo[strName] = areaInfo;
}

void GuideFrame::StrReplace(std::string &strBase, std::string strSrc, std::string strDes)
{
    int pos    = 0;
    int srcLen = strSrc.size();
    int desLen = strDes.size();
    pos = strBase.find(strSrc, pos);
    while ((pos != std::string::npos)) {
        strBase.replace(pos, srcLen, strDes);
        pos = strBase.find(strSrc, (pos + desLen));
    }
}

std::string GuideFrame::w2s(wxString sSrc)
{
    return std::string(sSrc.mb_str());
}

void GuideFrame::GetStardardFilePath(std::string &FilePath) {
    StrReplace(FilePath, "\\", w2s(wxString::Format("%c", boost::filesystem::path::preferred_separator)));
    StrReplace(FilePath, "\/", w2s(wxString::Format("%c", boost::filesystem::path::preferred_separator)));
}

int GuideFrame::DownloadPlugin()
{
    return wxGetApp().download_plugin(
        "plugins", "network_plugin.zip",
        [this](int status, int percent, bool& cancel) {
            return ShowPluginStatus(status, percent, cancel);
        }
    , nullptr);
}

int GuideFrame::InstallPlugin()
{
    return wxGetApp().install_plugin("plugins", "network_plugin.zip",
        [this](int status, int percent, bool &cancel) {
            return ShowPluginStatus(status, percent, cancel);
        }
    );
}

int GuideFrame::ShowPluginStatus(int status, int percent, bool& cancel)
{
    //TODO
    return 0;
}



}} // namespace Slic3r::GUI
