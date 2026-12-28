#include "FilamentMgrView.hpp"

#include "../AppMgr.hpp"
#include "../AppUtils.hpp"
#include "../Utils.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r_version.h"
#include "buildinfo.h"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/filesys.h>
#include <wx/filename.h>
#include <wx/sizer.h>
#include <wx/uri.h>
#include <wx/utils.h>
#include <wx/webview.h>

namespace Slic3r { namespace GUI {
namespace {
wxString document_url(wxString url)
{
    return url.BeforeFirst('#').BeforeFirst('?');
}

wxString query_value(const std::string& value)
{
    return wxString::FromUTF8(RemotePrint::Utils::url_encode(value));
}
} // namespace

FilamentMgrView::FilamentMgrView(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
{
    // The shared AI Agent dock is inserted to the left of the existing WebView.
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    SetSizer(sizer);

    // Uncomment to use localhost by default; comment out for bundled resources.
    // #define _DEBUG1
    wxString development_url;
#ifdef _DEBUG1
    development_url = "http://localhost:5176/";
#endif
    // An explicit environment variable overrides the default in either mode.
    wxString environment_url;
    if (wxGetEnv("CREALITY_FILAMENT_MANAGER_DEV_URL", &environment_url) && !environment_url.empty())
        development_url = environment_url;
    if (!development_url.empty()) {
        const wxURI uri(development_url);
        const wxString host = uri.GetServer().Lower();
        if (uri.GetScheme() == "http" && (host == "localhost" || host == "127.0.0.1") &&
            uri.GetUserInfo().empty() && uri.GetQuery().empty() && uri.GetFragment().empty()) {
            m_development = true;
            m_start_url = development_url;
            if (uri.GetPath().empty())
                m_start_url += "/";
        } else {
            BOOST_LOG_TRIVIAL(warning) << "[FilamentMgrView] Ignoring invalid development URL; use http://localhost:5176/";
        }
    }
    if (!m_development) {
        const wxFileName entry(wxString::FromUTF8(resources_dir()) + "/web/filamentManager/index.html");
        m_start_url = wxFileSystem::FileNameToURL(entry);
        if (!entry.FileExists())
            BOOST_LOG_TRIVIAL(error) << "[FilamentMgrView] Bundled web/filamentManager/index.html is missing; run sync_web";
    }

    m_browser = WebView::CreateWebView(this, "");
    if (m_browser == nullptr) {
        BOOST_LOG_TRIVIAL(error) << "[FilamentMgrView] Could not create WebView";
        return;
    }
    sizer->Add(m_browser, 1, wxEXPAND);
    m_browser->Bind(wxEVT_WEBVIEW_LOADED, &FilamentMgrView::on_loaded, this);
    m_browser->Bind(wxEVT_WEBVIEW_ERROR, &FilamentMgrView::on_error, this);
    m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &FilamentMgrView::on_navigating, this);
    m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, [](wxWebViewEvent& event) { event.Veto(); });
    Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &FilamentMgrView::on_script_message, this, m_browser->GetId());
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        if (event.IsShown())
            sync_host_environment();
        event.Skip();
    });
    DM::AppMgr::Ins().Register(m_browser, "FilamentMgrView");
    m_registered = true;
    // Allow F12 in both the local dev server and bundled resource modes.
    m_browser->EnableAccessToDevTools();
    WebView::LoadUrl(m_browser, start_url());
}

FilamentMgrView::~FilamentMgrView()
{
    if (m_registered)
        DM::AppMgr::Ins().UnRegister(m_browser);
    if (m_browser) {
        m_browser->Unbind(wxEVT_WEBVIEW_LOADED, &FilamentMgrView::on_loaded, this);
        m_browser->Unbind(wxEVT_WEBVIEW_ERROR, &FilamentMgrView::on_error, this);
        m_browser->Unbind(wxEVT_WEBVIEW_NAVIGATING, &FilamentMgrView::on_navigating, this);
        Unbind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &FilamentMgrView::on_script_message, this, m_browser->GetId());
    }
}

wxString FilamentMgrView::start_url() const
{
    wxString url = m_start_url;
    url += "?version=" + query_value(CREALITYPRINT_VERSION);
    url += "&port=" + wxString::Format("%d", wxGetApp().get_server_port());
    url += "&os=" + query_value(wxGetOsDescription().ToStdString(wxConvUTF8));
    url += "&type=" + query_value(PROJECT_VERSION_EXTRA);
    url += "&language=" + query_value(wxGetApp().current_frontend_language_code().ToStdString(wxConvUTF8));
#ifdef CUSTOMIZED
    url += "&customized=1";
#else
    url += "&customized=0";
#endif
    return url;
}

void FilamentMgrView::reload()
{
    if (!m_browser)
        return;
    m_loaded = false;
    WebView::LoadUrl(m_browser, start_url());
}

void FilamentMgrView::sync_host_environment()
{
    if (!m_browser || !m_loaded)
        return;
    // Reuse Device's host contracts and the shared account/theme broadcasts.
    for (const char* command : {"get_lang", "is_dark_theme", "get_user", "get_system_id"})
        DM::AppMgr::Ins().Invoke(m_browser, nlohmann::json({{"command", command}}).dump());
}

void FilamentMgrView::notify_tab_activated()
{
    // An unloaded page performs its initial inventory read after session setup.
    // Only a real notebook tab transition triggers this notification.
    if (!m_browser || !m_loaded)
        return;
    nlohmann::json notification = {{"command", "filament_library_activated"}};
    DM::AppUtils::PostMsg(m_browser, notification);
}

void FilamentMgrView::on_script_message(wxWebViewEvent& event)
{
    if (!m_browser || document_url(m_browser->GetCurrentURL()) != document_url(m_start_url))
        return;
    const std::string input = event.GetString().ToStdString(wxConvUTF8);
    if (!DM::AppMgr::Ins().Invoke(m_browser, input))
        BOOST_LOG_TRIVIAL(debug) << "[FilamentMgrView] Unhandled host command";
}

void FilamentMgrView::on_loaded(wxWebViewEvent& event)
{
    if (document_url(event.GetURL()) == document_url(m_start_url)) {
        m_loaded = true;
        sync_host_environment();
    }
    event.Skip();
}

void FilamentMgrView::on_error(wxWebViewEvent& event)
{
    BOOST_LOG_TRIVIAL(error) << "[FilamentMgrView] WebView load error: " << event.GetInt()
                             << ", " << event.GetString().ToStdString(wxConvUTF8);
    event.Skip();
}

void FilamentMgrView::on_navigating(wxWebViewEvent& event)
{
    if (document_url(event.GetURL()) != document_url(m_start_url)) {
        event.Veto();
        return;
    }
    m_loaded = false;
    event.Skip();
}

}} // namespace Slic3r::GUI
