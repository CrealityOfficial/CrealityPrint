// [FORMATTED BY CLANG-FORMAT 2025-10-24 10:54:21]
#include "WebModelLibraryView.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "BitmapCache.hpp"
#include "print_manage/AppMgr.hpp"
#include "print_manage/AppUtils.hpp"
#include "Widgets/WebView.hpp"
#include "CloudFileDownload.hpp"
#include "MsgDialog.hpp"
#include <wx/weakref.h>

#include <wx/webview.h>
#include <wx/webviewfshandler.h>
#include <wx/webviewarchivehandler.h>
#include <wx/fs_arc.h>
#include <wx/fs_mem.h>
#include <wx/stdpaths.h>
#include <wx/dir.h>
#include <wx/uri.h>
#include <wx/artprov.h>
#include <boost/log/trivial.hpp>

#ifdef __WIN32__
#include <WebView2.h>
#include <wrl.h>
#include <memory>
#endif

namespace Slic3r { namespace GUI {

namespace
{
#ifdef __WIN32__
std::filesystem::path browser_download_directory()
{
    const auto configured = wxGetApp().app_config->get("download_path");
    const auto folder = configured.empty()
        ? std::filesystem::path(wxStandardPaths::Get().GetUserDir(wxStandardPaths::Dir_Downloads).ToStdWstring())
        : std::filesystem::u8path(configured);
    return std::filesystem::absolute(folder).lexically_normal();
}

class ModelLibraryBrowserDownloads {
public:
    ~ModelLibraryBrowserDownloads() { detach(); }
    void detach()
    {
        if (m_registered && m_native) m_native->remove_DownloadStarting(m_token);
        m_registered = false;
        m_native.Reset();
    }
    void attach(wxWebView* browser, WebModelLibraryView* owner)
    {
        if (m_registered || !browser->GetNativeBackend()) return;
        auto* native = static_cast<ICoreWebView2*>(browser->GetNativeBackend());
        if (FAILED(native->QueryInterface(IID_PPV_ARGS(m_native.GetAddressOf())))) {
            BOOST_LOG_TRIVIAL(error) << "Model library browser downloads: DownloadStarting is unavailable";
            return;
        }
        wxWeakRef<WebModelLibraryView> view(owner);
        auto paths = m_paths;
        const HRESULT hr = m_native->add_DownloadStarting(
            Microsoft::WRL::Callback<ICoreWebView2DownloadStartingEventHandler>(
                [view, paths](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
                    // AI Creation shares this view class, but has its own download policy.
                    if (!view || view->IsBeingDeleted() || view->GetId() != MainFrame::tpOnlineModel) return S_OK;
                    std::filesystem::path destination;
                    try {
                        LPWSTR suggested = nullptr;
                        const HRESULT path_hr = args->get_ResultFilePath(&suggested);
                        const std::filesystem::path proposed(suggested ? suggested : L"download");
                        CoTaskMemFree(suggested);
                        if (FAILED(path_hr)) throw std::runtime_error("Cannot read the suggested download filename");
                        // Read preferences for each download, so setting changes apply immediately.
                        const auto folder = browser_download_directory();
                        destination = paths->reserve(folder, proposed);
                        view->UpdateDownloadDirectory();
                        if (FAILED(args->put_ResultFilePath(destination.c_str())))
                            throw std::runtime_error("Cannot set the browser download destination");
                        // Keep WebView2's non-modal download UI available for progress/cancel.
                        // This event only chooses a destination; it never imports or opens a modal dialog.
                        Microsoft::WRL::ComPtr<ICoreWebView2DownloadOperation> operation;
                        if (SUCCEEDED(args->get_DownloadOperation(operation.GetAddressOf())) && operation) {
                            struct Reservation {
                                std::shared_ptr<CloudFileDownload::BrowserDownloadPaths> paths;
                                std::filesystem::path path;
                                EventRegistrationToken token {};
                            };
                            auto reservation = std::make_shared<Reservation>();
                            reservation->paths = paths;
                            reservation->path = destination;
                            operation->add_StateChanged(Microsoft::WRL::Callback<ICoreWebView2StateChangedEventHandler>(
                                [reservation](ICoreWebView2DownloadOperation* download, IUnknown*) -> HRESULT {
                                    COREWEBVIEW2_DOWNLOAD_STATE state;
                                    if (FAILED(download->get_State(&state))) return S_OK;
                                    BOOL can_resume = TRUE;
                                    if (state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED)
                                        download->get_CanResume(&can_resume);
                                    if (state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED ||
                                        (state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED && !can_resume)) {
                                        reservation->paths->release(reservation->path);
                                        download->remove_StateChanged(reservation->token);
                                    }
                                    return S_OK;
                                }).Get(), &reservation->token);
                        }
                        BOOST_LOG_TRIVIAL(info) << "Model library browser download destination configured";
                    } catch (const std::exception& e) {
                        if (!destination.empty()) paths->release(destination);
                        args->put_Cancel(TRUE);
                        BOOST_LOG_TRIVIAL(error) << "Model library browser download destination failed: " << e.what();
                        const wxString detail = wxString::FromUTF8(e.what());
                        wxGetApp().CallAfter([view, detail] {
                            if (!view || view->IsBeingDeleted()) return;
                            MessageDialog dialog(view.get(), _L("Download failed") + "\n" + detail, _L("Warning"), wxOK | wxICON_WARNING);
                            dialog.ShowModal();
                        });
                    }
                    return S_OK;
                }).Get(), &m_token);
        m_registered = SUCCEEDED(hr);
        if (!m_registered) {
            m_native.Reset();
            BOOST_LOG_TRIVIAL(error) << "Model library browser downloads: cannot register DownloadStarting, HRESULT=" << hr;
        }
    }
private:
    Microsoft::WRL::ComPtr<ICoreWebView2_4> m_native;
    EventRegistrationToken m_token {};
    bool m_registered {false};
    std::shared_ptr<CloudFileDownload::BrowserDownloadPaths> m_paths = std::make_shared<CloudFileDownload::BrowserDownloadPaths>();
};
#endif

wxString url_encode_query(const wxString& value)
{
    wxScopedCharBuffer utf8 = value.utf8_str();
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(utf8.data());
    if (!bytes)
        return wxEmptyString;

    wxString encoded;
    for (size_t i = 0; bytes[i] != 0; ++i) {
        const unsigned char ch = bytes[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~') {
            encoded.Append(static_cast<char>(ch));
        } else {
            encoded.Append(wxString::Format("%%%02X", ch));
        }
    }
    return encoded;
}
} // namespace

wxBEGIN_EVENT_TABLE(WebModelLibraryView, wxPanel) EVT_WEBVIEW_NAVIGATING(wxID_ANY, WebModelLibraryView::OnNavigating)
    EVT_WEBVIEW_NAVIGATED(wxID_ANY, WebModelLibraryView::OnNavigated) EVT_WEBVIEW_LOADED(wxID_ANY, WebModelLibraryView::OnLoaded)
        EVT_WEBVIEW_ERROR(wxID_ANY, WebModelLibraryView::OnError) EVT_WEBVIEW_NEWWINDOW(wxID_ANY, WebModelLibraryView::OnNewWindow)
            EVT_WEBVIEW_TITLE_CHANGED(wxID_ANY, WebModelLibraryView::OnTitleChanged)
                EVT_BUTTON(wxID_BACKWARD, WebModelLibraryView::OnBackButton) EVT_BUTTON(wxID_FORWARD, WebModelLibraryView::OnForwardButton)
                    EVT_BUTTON(wxID_REFRESH, WebModelLibraryView::OnRefreshButton) EVT_BUTTON(wxID_HOME, WebModelLibraryView::OnHomeButton)
                        wxEND_EVENT_TABLE()

                            WebModelLibraryView::WebModelLibraryView(wxWindow* parent, const wxString& url)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
    , m_browser(nullptr)
    , m_toolbar_panel(nullptr)
    , m_back_btn(nullptr)
    , m_forward_btn(nullptr)
    , m_refresh_btn(nullptr)
    , m_home_btn(nullptr)
    , m_start_url(url)
    , m_current_url(url)
    , m_main_sizer(nullptr)
    , m_toolbar_sizer(nullptr)
{
    SetBackgroundColour(wxColour(54, 54, 56)); // Match the dark theme background

    CreateControls();
    CreateWebView();
    BindEvents();

    // Register with AppMgr for Routes system integration
    if (m_browser) {
        DM::AppMgr::Ins().Register(m_browser);
    }

    if (!m_start_url.IsEmpty()) {
        load_url(m_start_url);
    }
}

WebModelLibraryView::~WebModelLibraryView()
{
    // Unregister from AppMgr
    if (m_browser) {
        DM::AppMgr::Ins().UnRegister(m_browser);
        m_browser->Destroy();
        m_browser = nullptr;
    }
}

void WebModelLibraryView::CreateControls()
{
    // Leave room for the shared AI Agent dock beside the web page.
    m_main_sizer = new wxBoxSizer(wxHORIZONTAL);

    // Create toolbar panel (but don't add it to layout to hide it)
    m_toolbar_panel = new wxPanel(this, wxID_ANY);
    m_toolbar_panel->SetBackgroundColour(wxColour(238, 238, 238));

    m_toolbar_sizer = new wxBoxSizer(wxHORIZONTAL);

    // Create navigation buttons
    m_back_btn    = new wxButton(m_toolbar_panel, wxID_BACKWARD, _(L("Back")), wxDefaultPosition, wxSize(60, 30));
    m_forward_btn = new wxButton(m_toolbar_panel, wxID_FORWARD, _(L("Forward")), wxDefaultPosition, wxSize(60, 30));
    m_refresh_btn = new wxButton(m_toolbar_panel, wxID_REFRESH, _(L("Refresh")), wxDefaultPosition, wxSize(60, 30));
    m_home_btn    = new wxButton(m_toolbar_panel, wxID_HOME, _(L("Home")), wxDefaultPosition, wxSize(60, 30));

    // Add buttons to toolbar
    m_toolbar_sizer->Add(m_back_btn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 2);
    m_toolbar_sizer->Add(m_forward_btn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 2);
    m_toolbar_sizer->Add(m_refresh_btn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 2);
    m_toolbar_sizer->Add(m_home_btn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 2);
    m_toolbar_sizer->AddStretchSpacer();

    m_toolbar_panel->SetSizer(m_toolbar_sizer);

    // Hide the toolbar panel
    m_toolbar_panel->Hide();

    // Don't add toolbar to main sizer to completely hide it
    // m_main_sizer->Add(m_toolbar_panel, 0, wxEXPAND | wxALL, 0);

    SetSizer(m_main_sizer);
}

void WebModelLibraryView::CreateWebView()
{
    // Create webview using WebView::CreateWebView for proper user-agent handling
    m_browser = WebView::CreateWebView(this, wxEmptyString);

    if (m_browser) {
#ifdef __WIN32__
        // WebView2 initializes asynchronously. Own the subscription through the
        // browser's event bindings and remove the native callback before teardown.
        auto downloads = std::make_shared<ModelLibraryBrowserDownloads>();
        m_browser->Bind(wxEVT_WEBVIEW_CREATED, [this, downloads](wxWebViewEvent& event) {
            downloads->attach(m_browser, this);
            UpdateDownloadDirectory();
            event.Skip();
        });
        m_browser->Bind(wxEVT_DESTROY, [downloads, browser = m_browser](wxWindowDestroyEvent& event) {
            if (event.GetEventObject() == browser) downloads->detach();
            event.Skip();
        });
        downloads->attach(m_browser, this);
#endif

        // Add webview to main sizer
        m_main_sizer->Add(m_browser, 1, wxEXPAND, 0); // Fill entire space with no border

        // Set user agent (will be applied correctly due to WebView::CreateWebView usage)
        UpdateUserAgent();
        // Bind script message event
        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &WebModelLibraryView::OnScriptMessage, this, m_browser->GetId());

        m_browser->RemoveScriptMessageHandler("wx");
        CallAfter([this]() {
            if (!m_browser->AddScriptMessageHandler("CXSWGroupInterface")) {
                BOOST_LOG_TRIVIAL(error) << "Failed to add script message handler 'CXSWGroupInterface' for WebModelLibraryView";
            } else {
                BOOST_LOG_TRIVIAL(info) << "Successfully added script message handler 'CXSWGroupInterface' for WebModelLibraryView";
            }
        });

        // Enable developer tools in debug mode
#ifdef _DEBUG
        m_browser->EnableContextMenu(true);
        m_browser->EnableAccessToDevTools(); // Enable F12 developer tools
#else
        m_browser->EnableContextMenu(false);
        m_browser->EnableAccessToDevTools(); // Enable F12 developer tools for debugging
#endif
    }

    Layout();
}

void WebModelLibraryView::BindEvents()
{
    // Events are bound through the event table
}

void WebModelLibraryView::UpdateDownloadDirectory()
{
#ifdef __WIN32__
    if (GetId() != MainFrame::tpOnlineModel || !m_browser || m_browser->IsBeingDeleted() || !wxGetApp().app_config) return;
    auto* backend = static_cast<ICoreWebView2*>(m_browser->GetNativeBackend());
    if (!backend) return; // The WebView-created event retries after asynchronous initialization.
    try {
        Microsoft::WRL::ComPtr<ICoreWebView2_13> native;
        Microsoft::WRL::ComPtr<ICoreWebView2Profile> profile;
        HRESULT hr = backend->QueryInterface(IID_PPV_ARGS(native.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = native->get_Profile(profile.GetAddressOf());
        if (FAILED(hr) || !profile) {
            BOOST_LOG_TRIVIAL(error) << "Model library browser downloads: profile is unavailable, HRESULT=" << hr;
            return;
        }
        const auto folder = browser_download_directory();
        std::filesystem::create_directories(folder);
        // ResultFilePath controls one download. The panel's folder shortcut uses
        // the profile default, which must follow the same live preference.
        hr = profile->put_DefaultDownloadFolderPath(folder.c_str());
        if (FAILED(hr))
            BOOST_LOG_TRIVIAL(error) << "Model library browser downloads: cannot set default folder, HRESULT=" << hr;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "Model library browser downloads: default folder update failed: " << e.what();
    }
#endif
}

void WebModelLibraryView::load_url(const wxString& url)
{
    if (m_browser && !url.IsEmpty()) {
        // Set cookies before navigation so the request carries expected state
        SetCookiesForUrl(url);
        // 不在此处更新 UA；UA 仅在初始化时设置，其余场景只刷新 Cookie
        m_current_url = url;
        m_browser->LoadURL(url);
        BOOST_LOG_TRIVIAL(info) << "load_url: Loading URL: " << url.ToStdString();
    }
}

void WebModelLibraryView::open_default_page()
{
    load_url(m_start_url.IsEmpty() ? wxString(get_cloud_webaddress() + "model-category/3d-print-all") : m_start_url);
}

void WebModelLibraryView::search(const wxString& query)
{
    wxString trimmed = query;
    trimmed.Trim(true).Trim(false);
    if (trimmed.IsEmpty()) {
        open_default_page();
        return;
    }

    load_url(get_cloud_webaddress() + "search/models?q=" + url_encode_query(trimmed));
}

void WebModelLibraryView::SetStartPage(const wxString& url)
{
    // Configuring the home page must not mark the view as already loaded.
    m_start_url = url;
}

void WebModelLibraryView::RunScript(const wxString& javascript)
{
    if (m_browser) {
        m_browser->RunScript(javascript);
    }
}

void WebModelLibraryView::Reload()
{
    if (m_browser) {
        m_browser->Reload();
    }
}

void WebModelLibraryView::GoBack()
{
    if (m_browser && m_browser->CanGoBack()) {
        m_browser->GoBack();
    }
}

void WebModelLibraryView::GoForward()
{
    if (m_browser && m_browser->CanGoForward()) {
        m_browser->GoForward();
    }
}

bool WebModelLibraryView::CanGoBack() { return m_browser ? m_browser->CanGoBack() : false; }

bool WebModelLibraryView::CanGoForward() { return m_browser ? m_browser->CanGoForward() : false; }

bool WebModelLibraryView::Show(bool show)
{
    const bool changed = wxPanel::Show(show);
    if (show && m_browser && !m_browser->IsBeingDeleted()) {
        UpdateDownloadDirectory();
        // A hidden WebView may finish loading before its notebook page is shown.
        // Synchronize the native browser bounds even when wx sees no size change,
        // and place this page above the previously active OpenGL view.
        Layout();
        Raise();
        m_browser->Show();
        m_browser->Raise();
        m_browser->SendSizeEvent();
        m_browser->Refresh();
        Refresh();
        BOOST_LOG_TRIVIAL(warning) << "ModelLibrary visibility restored: view=" << (void*) this
                                   << ", page_id=" << GetId()
                                   << ", client=" << GetClientSize().x << 'x' << GetClientSize().y
                                   << ", browser=" << m_browser->GetSize().x << 'x' << m_browser->GetSize().y;
    }
    return changed;
}

void WebModelLibraryView::Hide() { wxPanel::Hide(); }

bool WebModelLibraryView::IsShown() const { return wxPanel::IsShown(); }

bool WebModelLibraryView::IsInitialized() const
{
    // 当 m_current_url 已设置（且不是默认空值）视为已完成首次加载
    return !m_current_url.IsEmpty() && m_current_url != wxWebViewDefaultURLStr;
}

// Event handlers
void WebModelLibraryView::OnNavigating(wxWebViewEvent& evt)
{
    // Allow navigation
    evt.Skip();
}

void WebModelLibraryView::OnNavigated(wxWebViewEvent& evt)
{
    m_current_url = evt.GetURL();

    // Update button states
    if (m_back_btn) {
        m_back_btn->Enable(CanGoBack());
    }
    if (m_forward_btn) {
        m_forward_btn->Enable(CanGoForward());
    }

    evt.Skip();
}

void WebModelLibraryView::OnLoaded(wxWebViewEvent& evt)
{
    BOOST_LOG_TRIVIAL(info) << "ModelLibrary page loaded: " << evt.GetURL().ToStdString();

    // Linux/Mac: inject cookies via JS to sync login state
#if defined(__linux__) || defined(__WXMAC__)
    if (m_browser) {
        wxString current_url = m_browser->GetCurrentURL();
        if (!current_url.IsEmpty() && current_url != wxWebViewDefaultURLStr) {
            wxURI    uri(current_url);
            wxString host = uri.GetServer();
            wxString domain;
            wxString lowerHost = host.Lower();
            if (lowerHost.Contains("crealitycloud.cn"))
                domain = ".crealitycloud.cn";
            else if (lowerHost.Contains("crealitycloud.com"))
                domain = ".crealitycloud.com";
            else if (lowerHost.Contains("creality.cn"))
                domain = ".creality.cn";
            else
                domain = host;

            std::string domain_std = domain.ToStdString();
            if (m_cookie_injected_domains.find(domain_std) == m_cookie_injected_domains.end()) {
                m_cookie_injected_domains.insert(domain_std);

                std::map<std::string, std::string> header_map = wxGetApp().get_modellibrary_header();
                wxString                           js;
                js += wxString::Format("try{document.cookie='_DARK_MODE=%s;domain=%s;path=/;SameSite=Lax;Secure';}catch(e){};",
                                       Slic3r::GUI::wxGetApp().dark_mode() ? "1" : "0", domain);
                for (const auto& kv : header_map) {
                    wxString name  = wxString::FromUTF8(kv.first.c_str());
                    wxString value = wxString::FromUTF8(kv.second.c_str());
                    js += wxString::Format("try{document.cookie='%s=%s;domain=%s;path=/;SameSite=Lax;Secure';}catch(e){};", name, value,
                                           domain);
                }
                BOOST_LOG_TRIVIAL(info) << "Linux/Mac cookie injection for domain: " << domain_std;
                m_browser->RunScript(js);
                m_browser->Reload();
                // Only propagate the authenticated load to the upload dialog.
                return;
            }
        }
    }
#endif
    // Send account info to ModelLibrary page to sync login status
    evt.Skip();
}

void WebModelLibraryView::OnError(wxWebViewEvent& evt)
{
    // Handle navigation error
    wxLogError("WebView navigation error: %s", evt.GetString());
    evt.Skip();
}

void WebModelLibraryView::OnNewWindow(wxWebViewEvent& evt)
{
    // Handle new window request - load in current window
    load_url(evt.GetURL());
    evt.Veto();
}

void WebModelLibraryView::OnTitleChanged(wxWebViewEvent& evt)
{
    // Handle title change
    evt.Skip();
}

bool WebModelLibraryView::needLogin(std::string cmd)
{
    try {
        // 解析JSON字符串
        json j = json::parse(cmd);

        // 检查action字段是否为"toNative"
        if (j.contains("action") && j["action"].is_string()) {
            std::string action = j["action"].get<std::string>();
            if (action != "toNative") {
                return false;
            }
        } else {
            return false;
        }

        // 检查message字段是否存在且为对象
        if (j.contains("message") && j["message"].is_object()) {
            json message = j["message"];

            // 检查linkType字段
            if (message.contains("linkType") && message["linkType"].is_number()) {
                int linkType = message["linkType"].get<int>();

                // linkType=1表示需要登录
                if (linkType == 1) {
                    // 发送触发登录检查的命令到JavaScript端
                    std::string message = "{\"command\":\"trigger_login_check\"}";
                     // 通过现有的消息机制发送给JavaScript
                    std::string result = wxGetApp().handle_web_request(message);

                    // 返回true表示需要登录
                    return true;
                }
                // linkType=403 不在这里处理，返回false表示不需要登录
            }
        }

        // 默认不需要登录
        return false;

    } catch (const std::exception& e) {
        // JSON解析失败，记录错误日志
        BOOST_LOG_TRIVIAL(error) << "Failed to parse needLogin command: " << e.what();
        return false;
    }
}

bool WebModelLibraryView::handleLinkType403(std::string cmd)
{
    try {
        // 解析JSON字符串
        json j = json::parse(cmd);

        // 检查action字段是否为"toNative"
        if (j.contains("action") && j["action"].is_string()) {
            std::string action = j["action"].get<std::string>();
            if (action != "toNative") {
                return false;
            }
        } else {
            return false;
        }

        // 检查message字段是否存在且为对象
        if (j.contains("message") && j["message"].is_object()) {
            json message = j["message"];

            // 检查linkType字段
            if (message.contains("linkType") && message["linkType"].is_number()) {
                int linkType = message["linkType"].get<int>();

                // 处理linkType=403的情况
                if (linkType == 403) {
                    if (message.contains("linkUrl") && message["linkUrl"].is_object()) {
                        json linkJson = message["linkUrl"];
                        if (linkJson.contains("url") && linkJson["url"].is_string()) {
                            std::string url = linkJson["url"].get<std::string>();
                            wxLaunchDefaultBrowser(wxString::FromUTF8(url));
                            return true; // 表示已处理
                        }
                    }
                }
            }
        }

        return false; // 不是linkType=403或处理失败

    } catch (const std::exception& e) {
        // JSON解析失败，记录错误日志
        BOOST_LOG_TRIVIAL(error) << "Failed to parse handleLinkType403 command: " << e.what();
        return false;
    }
}
bool WebModelLibraryView::handleLinkType404(std::string cmd)
{
    try {
        json j = json::parse(cmd);
        if (!j.contains("action") || !j["action"].is_string() || j["action"].get<std::string>() != "toNative")
            return false;
        if (!j.contains("message") || !j["message"].is_object())
            return false;

        json message = j["message"];
        if (!message.contains("linkType") || !message["linkType"].is_number())
            return false;

        int linkType = message["linkType"].get<int>();
        if (linkType != 404)
            return false;

        // 将 404 转发到社区 WebView，触发社区端 token 失效弹窗
        wxGetApp().mainframe->select_tab(MainFrame::tpHome);
        wxGetApp().swith_community_sub_page("token_expired");
        BOOST_LOG_TRIVIAL(info) << "WebModelLibraryView: forward linkType=404 to community (token_expired).";
        return true;
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "Failed to parse handleLinkType404 command: " << e.what();
        return false;
    }
}
void WebModelLibraryView::OnScriptMessage(wxWebViewEvent& evt)
{
    std::string request = evt.GetString().ToUTF8().data();
    BOOST_LOG_TRIVIAL(info) << "OnScriptMessage: " << request;

    if (needLogin(request)) {
        return;
    }

    // Handle linkType=403 case (open URL in browser)
    if (handleLinkType403(request)) {
        return;
    }
    if (handleLinkType404(request)) {
        return;
    }
    // Try to use AppMgr's Routes system first, fallback to original method
    if (DM::AppMgr::Ins().Invoke(m_browser, request)) {
        return; // Routes system handled the message
    }

    // Fallback to original method if Routes system didn't handle it
    std::string response = wxGetApp().handle_web_request(request);
    BOOST_LOG_TRIVIAL(info) << "OnScriptMessage response: " << response;

    if (!response.empty()) {
        wxString strJS = wxString::Format("window.handleStudioCmd(%s)", response);
        m_browser->RunScript(strJS);
    }
    evt.Skip();
}

// Button event handlers
void WebModelLibraryView::OnBackButton(wxCommandEvent& evt) { GoBack(); }

void WebModelLibraryView::OnForwardButton(wxCommandEvent& evt) { GoForward(); }

void WebModelLibraryView::OnRefreshButton(wxCommandEvent& evt) { Reload(); }

void WebModelLibraryView::OnHomeButton(wxCommandEvent& evt)
{
    if (!m_start_url.IsEmpty()) {
        load_url(m_start_url);
    }
}

bool WebModelLibraryView::UpdateUserAgent()
{
    if (m_browser) {
        wxString current_url = m_browser->GetCurrentURL();
        BOOST_LOG_TRIVIAL(error) << "UpdateUserAgent: current_url=" << current_url.ToStdString() 
                                << ", m_current_url=" << m_current_url.ToStdString();
#ifdef __linux__
        // UA 仅在首次初始化设置；后续调用不再改变 UA
        if (!m_ua_initialized) {
            wxString user_agent = wxString::Format(
                "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                "creality_print_slice/%s WebView/%s",
                CREALITYPRINT_VERSION, "141.0.0.0");
            m_browser->SetUserAgent(user_agent);
            m_ua_initialized   = true;
            BOOST_LOG_TRIVIAL(info) << "UpdateUserAgent: UA initialized (Linux): " << user_agent.ToStdString();
        } else {
            BOOST_LOG_TRIVIAL(info) << "UpdateUserAgent: UA already initialized, skipping UA change (Linux)";
        }
#else
        if (!m_ua_initialized) {
            wxString user_agent = wxString::Format(
                "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                "creality_print_slice/%s webview/%s;",
                CREALITYPRINT_VERSION, "141.0.0.0");
            m_browser->SetUserAgent(user_agent);
            m_ua_initialized   = true;
            BOOST_LOG_TRIVIAL(info) << "UpdateUserAgent: UA initialized (Windows): " << user_agent.ToStdString();
        } else {
            BOOST_LOG_TRIVIAL(info) << "UpdateUserAgent: UA already initialized, skipping UA change (Windows)";
        }
#endif

        // 使用浏览器当前 URL 设置 Cookie，确保 Cookie 设置到正确的域名
        // 修复：登录后 Cookie 未更新问题，使用 current_url 而非 m_current_url
        if (!current_url.IsEmpty() && current_url != wxWebViewDefaultURLStr)
            SetCookiesForUrl(current_url);
#if defined(__linux__) || defined(__WXMAC__)
        if (!current_url.IsEmpty() && current_url != wxWebViewDefaultURLStr) {
            wxURI    uri(current_url);
            wxString host = uri.GetServer();
            wxString domain;
            wxString lowerHost = host.Lower();
            if (lowerHost.Contains("crealitycloud.cn"))
                domain = ".crealitycloud.cn";
            else if (lowerHost.Contains("crealitycloud.com"))
                domain = ".crealitycloud.com";
            else if (lowerHost.Contains("creality.cn"))
                domain = ".creality.cn";
            else
                domain = host;

            std::map<std::string, std::string> header_map = wxGetApp().get_modellibrary_header();
            wxString                           js;
            js += wxString::Format("try{document.cookie='_DARK_MODE=%s;domain=%s;path=/;SameSite=Lax;Secure';}catch(e){};",
                                   Slic3r::GUI::wxGetApp().dark_mode() ? "1" : "0", domain);
            for (const auto& kv : header_map) {
                wxString name  = wxString::FromUTF8(kv.first.c_str());
                wxString value = wxString::FromUTF8(kv.second.c_str());
                js += wxString::Format("try{document.cookie='%s=%s;domain=%s;path=/;SameSite=Lax;Secure';}catch(e){};", name, value, domain);
            }
            BOOST_LOG_TRIVIAL(info) << "Linux/Mac cookie refresh in UpdateUserAgent for domain: " << domain.ToStdString();
            m_browser->RunScript(js);
        }
#endif
        // Force reload to apply new user agent and refreshed cookies
        if (!current_url.IsEmpty() && current_url != wxWebViewDefaultURLStr) {
            m_browser->Reload();
            BOOST_LOG_TRIVIAL(info) << "UpdateUserAgent: Reloading once to apply initialized UA";
        }
    }
    return true;
}


bool WebModelLibraryView::SetCookiesForUrl(const wxString& url)
{
    if (!m_browser || url.IsEmpty()) {
        BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: browser or url is empty";
        return false;
    }

#ifdef __WIN32__
    BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: Setting cookies for URL: " << url.ToStdString();

    // Extract domain for cookie binding
    std::string domain = DM::AppUtils::extractDomain(url.ToStdString());
    if (domain.empty()) {
        BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: failed to extract domain from URL";
        return false;
    }
    BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: extracted domain: " << domain;

    // Promote to base domain for subdomain sharing on Creality sites
    wxString dwx = wxString::FromUTF8(domain);
    wxString lower = dwx.Lower();
    if (lower.Contains("crealitycloud.cn"))
        domain = ".crealitycloud.cn";
    else if (lower.Contains("crealitycloud.com"))
        domain = ".crealitycloud.com";
    else if (lower.Contains("creality.cn"))
        domain = ".creality.cn";

    ICoreWebView2* webView2 = (ICoreWebView2*) m_browser->GetNativeBackend();
    if (!webView2)
        return false;

    ICoreWebView2_2* webView2_2 = nullptr;
    HRESULT          hr         = webView2->QueryInterface(&webView2_2);
    if (hr != S_OK || !webView2_2)
        return false;

    ICoreWebView2CookieManager* cookieManager = nullptr;
    hr                                        = webView2_2->get_CookieManager(&cookieManager);
    if (hr != S_OK || !cookieManager) {
        webView2_2->Release();
        return false;
    }

    auto addCookie = [&](const wxString& name, const wxString& value) {
        ICoreWebView2Cookie* cookie = nullptr;
        HRESULT hr2 = cookieManager->CreateCookie(name.wc_str(), value.wc_str(), wxString::FromUTF8(domain).wc_str(), L"/", &cookie);
        if (hr2 == S_OK && cookie) {
            // LAX same-site keeps requests working while preventing cross-site issues
            cookie->put_SameSite(COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX);
            // Not HttpOnly so page scripts can read if needed
            cookie->put_IsHttpOnly(FALSE);
            cookie->put_IsSecure(FALSE);
            HRESULT hrAdd = cookieManager->AddOrUpdateCookie(cookie);
            if (hrAdd != S_OK) {
                BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: failed to add cookie " << name.ToStdString() << ", hr=" << hrAdd;
            }
            cookie->Release();
        } else {
            BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: failed to create cookie " << name.ToStdString() << ", hr=" << hr2;
        }
    };

    // Dark mode cookie expected by front-end: 0 light, 1 dark
    addCookie("_DARK_MODE", Slic3r::GUI::wxGetApp().dark_mode() ? "1" : "0");

    // Also mirror header values (token, uid, lang) into cookies if present
    std::map<std::string, std::string> header_map = wxGetApp().get_modellibrary_header();
    BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: setting " << header_map.size() + 1 << " cookies";
    for (const auto& kv : header_map) {
        addCookie(wxString::FromUTF8(kv.first), wxString::FromUTF8(kv.second));
    }

    cookieManager->Release();
    webView2_2->Release();
    BOOST_LOG_TRIVIAL(error) << "SetCookiesForUrl: cookies set successfully for domain: " << domain;
    return true;
#else
    (void) url;
    return false;
#endif
}

}} // namespace Slic3r::GUI
