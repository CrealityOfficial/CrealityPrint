#include "SendToPrinter.hpp"
#include "../Device/LanPrinterProxy.hpp"

#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/LinuxDisplayBackend.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "libslic3r_version.h"
#include "slic3r/Utils/TestHelper.hpp"

#include <regex>
#include <string>
#include <set>
#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/toolbar.h>
#include <wx/textdlg.h>
#include <locale>
#include <codecvt>

#include <slic3r/GUI/Widgets/WebView.hpp>
#include <wx/webview.h>
#include "slic3r/GUI/print_manage/RemotePrinterManager.hpp"
#include <boost/beast/core/detail/base64.hpp>

#include <wx/stdpaths.h>
#include "slic3r/GUI/print_manage/utils/cxmdns.h"
#include "slic3r/GUI/print_manage/Utils.hpp"
#include "wx/event.h"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/AnalyticsDataUploadManager.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/GCode/PostProcessor.hpp"
#include <wx/variant.h>
#include <wx/datstrm.h>
#include "../data/DataCenter.hpp"
#include "../AppMgr.hpp"
#include "../AppUtils.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "cereal/external/base64.hpp"
#include "libslic3r/Time.hpp"

#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <nlohmann/json.hpp>
#include <memory>
#include <utility>
#if defined(__linux__) || defined(__LINUX__)
#include "video/WebRTCDecoder.h"
#endif
#include "buildinfo.h"
#if ENABLE_FFMPEG
#include "video/RTSPDecoder.h"
#endif
#include "libslic3r/common_header/common_header.h"

namespace Slic3r {
namespace GUI {
namespace pt = boost::property_tree;

struct SendToPrinterUiGate {
    CxSentToPrinterDialog* dialog = nullptr;
    bool accepting_callbacks = true;
    std::uint64_t generation = 0;
    nlohmann::json active_frontend_data = nlohmann::json::object();
};

namespace {

void append_bed_type(nlohmann::json& plate_json, BedType bed_type)
{
    const auto* def = print_config_def.get("curr_bed_type");
    if (!def || !def->enum_keys_map)
        return;

    // Match the slicer's label by enum value, independent of the vendor-filtered dropdown order.
    for (size_t i = 0; i < def->enum_values.size() && i < def->enum_labels.size(); ++i) {
        const auto& key = def->enum_values[i];
        const auto it = def->enum_keys_map->find(key);
        if (it != def->enum_keys_map->end() && it->second == bed_type) {
            plate_json["bed_type"] = key;
            plate_json["bed_type_name"] = _u8L(def->enum_labels[i]);
            return;
        }
    }
}

void append_generated_filament_mapping(nlohmann::json& plate_json, const GCodeProcessorResult* result)
{
    const bool mapping_present = result != nullptr && result->generated_filament_map_present;

    plate_json["filament_map"] = mapping_present ? nlohmann::json(result->generated_filament_map) :
                                                   nlohmann::json::array();
    plate_json["filament_map_mode"] = result != nullptr ? result->generated_filament_map_mode : std::string();
    plate_json["filament_map_present"] = mapping_present;
}

template <typename Action>
void post_to_send_dialog(const std::weak_ptr<SendToPrinterUiGate>& weak_gate,
                         Action&& action,
                         std::uint64_t expected_generation = 0)
{
    wxGetApp().CallAfter([weak_gate,
                          action = std::forward<Action>(action),
                          expected_generation]() mutable {
        const auto gate = weak_gate.lock();
        if (!gate || !gate->accepting_callbacks || gate->dialog == nullptr ||
            (expected_generation != 0 && gate->generation != expected_generation) ||
            gate->dialog->IsBeingDeleted()) {
            return;
        }

        action(*gate->dialog);
    });
}

nlohmann::json gcode_file_size_bytes(const std::string& file_path)
{
    if (file_path.empty())
        return nullptr;

    boost::system::error_code ec;
    const boost::filesystem::path path(file_path);
    if (!boost::filesystem::is_regular_file(path, ec) || ec)
        return nullptr;

    const auto file_size = boost::filesystem::file_size(path, ec);
    if (ec)
        return nullptr;

    return static_cast<std::uint64_t>(file_size);
}

} // namespace


CxSentToPrinterDialog::CxSentToPrinterDialog(Plater *plater,
                                             SendType sendtype,std::string mapString)
    : DPIWebDialog(wxGetApp().mainframe,
                wxID_ANY,
                _L("Send to Lan Printer"),
                wxDefaultPosition,
                wxDefaultSize,
                // Linux 下不需要最大/最小化按钮：移除可调尺寸边框
                // 其他平台保持原行为（可调整大小）
                #if defined(__linux__) || defined(__LINUX__) || defined(__WXGTK__)
                wxCAPTION | wxCLOSE_BOX
                #else
                wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER
                #endif
                ), m_sendtype(sendtype),m_mapString(mapString)
    , m_plater(plater)
{
    m_ui_gate = std::make_shared<SendToPrinterUiGate>();
    m_ui_gate->dialog = this;

    // 双保险：即使窗口管理器默认添加，也在 Linux 下移除最小/最大化按钮
    #if defined(__linux__) || defined(__LINUX__) || defined(__WXGTK__)
    SetWindowStyleFlag(GetWindowStyleFlag() & ~(wxMINIMIZE_BOX | wxMAXIMIZE_BOX));
    #endif
    #ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__

    wxGetApp().UpdateDlgDarkUI(this);
    WebView::ApplyDialogTheme(*this, wxGetApp().dark_mode());

    // Size the WebView client area; native title bars and borders are added by wxWidgets.
    const wxSize minClientSize = FromDIP(wxSize(812, 600));
    const wxSize initialClientSize = FromDIP(wxSize(812, m_sendtype == Multi ? 784 : 640));

    SetMinClientSize(minClientSize);
    SetClientSize(initialClientSize);
    // Correct the window position without changing the requested client size.
    Bind(wxEVT_SHOW, [this](wxShowEvent& event) {
        if (event.IsShown()) {
#if defined(__WXGTK__)
            // Wayland top-level positions do not include reliable decoration offsets.
            // Skip the position correction on Wayland.
            if (is_running_on_wayland()) {
                event.Skip();
                return;
            }
#endif

            wxPoint position = GetPosition();
            if (position.y < 0 && abs(position.y)<20)
            {
                SetPosition(wxPoint(position.x, GetParent()->GetPosition().y));
            }
                
        }
        event.Skip();
    });

    //SetBackgroundColour(m_colour_def_color);

    // icon
    std::string icon_path = (boost::format("%1%/images/%2%.ico") % resources_dir() % Slic3r::CxBuildInfo::getIconName()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));

    wxBoxSizer* topsizer = new wxBoxSizer(wxVERTICAL);
    topsizer->SetMinSize(minClientSize);

    // Create the webview
    m_browser = WebView::CreateWebView(this, "");
    if (m_browser == nullptr) {
        wxLogError("Could not init m_browser");
        return;
    }
#if defined(__linux__)
    WebView::ConfigureHardwareAccelerationForMjpeg(m_browser);
    // UOS can reserve Ctrl+Alt+D for dictation. F12 also enables the page's context menu.
    m_browser->AddUserScript(R"JS(
        window.addEventListener('keydown', function (event) {
            if (event.key === 'F12') {
                event.preventDefault();
                window.oncontextmenu = null;
            }
        });
    )JS");
#endif

    bind_events();

    SetSizer(topsizer);

    topsizer->Add(m_browser, 1, wxEXPAND | wxALL, 0);
    std::string version = std::string(CREALITYPRINT_VERSION);
    std::string os      = wxGetOsDescription().ToStdString();
    std::string type    = std::string(PROJECT_VERSION_EXTRA);
    int port = wxGetApp().get_server_port();
//#define _DEBUG1
#ifdef _DEBUG1
    wxString url = wxString::Format("http://localhost:5174/?version=%s&port=%d&sendtype=%d&map=%s&os=%s&type=%s", version, port,
                                    (int) m_sendtype, m_mapString, os, type);
    this->load_url(url, wxString());
    m_browser->EnableAccessToDevTools();
#else

    // wxString url = wxString::Format("file://%s/web/sendToPrinterPage/index.html", from_u8(resources_dir()));
    // this->load_url(wxString(url), wxString());
    wxString url = wxString::Format("%s/web/sendToPrinterPage/index.html?version=%s&port=%d&sendtype=%d&os=%s&type=%s",
                                    from_u8(resources_dir()), version, port, (int) m_sendtype, os, type);
    url.Replace(wxT("\\"), wxT("/"));
    url.Replace(wxT("#"), wxT("%23"));
    wxURI uri(url);
    wxString encodedUrl = uri.BuildURI();
    encodedUrl = wxT("file://")+encodedUrl;
    //encodedUrl = "http://localhost:5173/";
    this->load_url(encodedUrl, wxString());
    m_browser->EnableAccessToDevTools();
#endif

    if (m_plater)
    {
        update_send_page_content();
    }

    wxGetApp().mainframe->get_printer_mgr_view()->RequestDeviceListFromDB();

    if (wxGetApp().mainframe && wxGetApp().mainframe->get_printer_mgr_view()) {
        const std::weak_ptr<SendToPrinterUiGate> weak_ui_gate = m_ui_gate;
        wxGetApp().mainframe->get_printer_mgr_view()->RegisterHandler("receive_color_match_info",
            [weak_ui_gate](const nlohmann::json& json_data) {
                post_to_send_dialog(weak_ui_gate,
                    [json_data](CxSentToPrinterDialog& dialog) {
                        dialog.handle_receive_color_match_info(json_data);
                    });
            });
    }
    CenterOnParent();
    DM::AppMgr::Ins().Register(m_browser, "SentToPrinter");
}

CxSentToPrinterDialog::~CxSentToPrinterDialog() 
{
    invalidate_ui_gate();
    clear_cloud_device_refresh_target();
    if (wxGetApp().mainframe && wxGetApp().mainframe->get_printer_mgr_view()) {
        wxGetApp().mainframe->get_printer_mgr_view()->UnregisterHandler("receive_color_match_info");
    }
    DM::AppMgr::Ins().UnRegister(m_browser);
    restore_extruder_colors();
    UnregisterHandler("register_complete");
    UnregisterHandler("request_onlygcode_plate_data_on_show");
    UnregisterHandler("send_gcode");
    UnregisterHandler("send_3mf");
    UnregisterHandler("cancel_send");
    UnregisterHandler("request_color_match_info");
    UnregisterHandler("send_start_print_cmd");
    UnregisterHandler("request_update_plate_thumbnail");
    UnregisterHandler("forward_device_detail");
    UnregisterHandler("get_lang");
    UnregisterHandler("get_devices");
    UnregisterHandler("refresh_all_device");
    UnregisterHandler("set_send_page_cloud_device");
    UnregisterHandler("get_user");
    UnregisterHandler("is_dark_theme");
    UnregisterHandler("get_threeMF");
    UnregisterHandler("get_machine_list");
    UnregisterHandler("get_webrtc_local_param");
    UnregisterHandler("get_region");
    UnregisterHandler("save_user_operation_state");
    UnregisterHandler("request_user_operation_state");

}
void CxSentToPrinterDialog::OnCloseWindow(wxCloseEvent& event)
{
    if (m_close_allowed || m_uploadingIp.IsEmpty()) {
        // need to reopen the detail-page Video when close the send page
        wxGetApp().mainframe->get_printer_mgr_view()->request_reopen_detail_video();
        m_close_allowed = true;
        event.Skip();
        return;
    }

    if (!event.CanVeto()) {
        m_close_allowed = true;
        clear_cloud_device_refresh_target();
        const std::string task_id = m_upload_task_id;
        const wxString uploading_ip = m_uploadingIp;
        auto& upload_manager = RemotePrint::RemotePrinterManager::getInstance();
        if (!task_id.empty())
            upload_manager.cancelUploadTask(task_id);
        else
            upload_manager.cancelUpload(uploading_ip.ToStdString());
        event.Skip();
        return;
    }

    event.Veto();
    if (m_close_pending)
        return;

    m_close_pending = true;
    m_send_was_canceled = true;
    if (m_ui_gate && !m_ui_gate->active_frontend_data.empty()) {
        fire_print_send_event(m_ui_gate->active_frontend_data, "Cancel");
    }

    auto& upload_manager = RemotePrint::RemotePrinterManager::getInstance();
    if (!m_upload_task_id.empty())
        upload_manager.cancelUploadTask(m_upload_task_id);
    else
        upload_manager.cancelUpload(m_uploadingIp.ToStdString());
}

void CxSentToPrinterDialog::close_after_upload_stopped(bool invalidate_cancelled_generation)
{
    m_uploadingIp.clear();
    m_upload_task_id.clear();
    if (invalidate_cancelled_generation && m_ui_gate)
        ++m_ui_gate->generation;
    if (!m_close_pending || IsBeingDeleted())
        return;

    // The upload future has completed, so protocol objects and their source-file
    // handles have been released. A second close event may now leave the modal dialog.
    m_close_allowed = true;
    Close(false);
}
void CxSentToPrinterDialog::bind_events()
{
    Bind(wxEVT_CLOSE_WINDOW, &CxSentToPrinterDialog::OnCloseWindow, this);
    if(m_browser)
    {
        m_browser->Bind(wxEVT_WEBVIEW_ERROR, &CxSentToPrinterDialog::OnError, this);
        m_browser->Bind(wxEVT_WEBVIEW_LOADED, &CxSentToPrinterDialog::OnLoaded, this);
        Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &CxSentToPrinterDialog::OnScriptMessage, this, m_browser->GetId());
    }

    RegisterHandler("register_complete", [this](const nlohmann::json& json_data) {
        this->handle_register_complete(json_data);
    });

    RegisterHandler("request_onlygcode_plate_data_on_show", [this](const nlohmann::json& json_data) {
        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", from_u8(get_onlygcode_plate_data_on_show()));
        run_script(strJS.ToStdString());
    });

    RegisterHandler("send_gcode", [this](const nlohmann::json& json_data) {
        this->handle_send_gcode(json_data);
    });

    RegisterHandler("send_3mf", [this](const nlohmann::json& json_data) {
        this->handle_send_3mf(json_data);
    });

    RegisterHandler("cancel_send", [this](const nlohmann::json& json_data) { 
        this->handle_cancel_send(json_data); 
    });

    RegisterHandler("request_color_match_info", [this](const nlohmann::json& json_data) {
        this->handle_request_color_match_info(json_data);
    });

    RegisterHandler("send_start_print_cmd", [this](const nlohmann::json& json_data) {
        this->handle_send_start_print_cmd(json_data);
    });

    RegisterHandler("cxy_print_log", [this](const nlohmann::json& json_data) {
        BOOST_LOG_TRIVIAL(warning) << "cxy_print_log - " << json_data.dump();
    });

    /*
    // Handle new device_detail_print command (same as DeviceMgrRoutes)
    RegisterHandler("send_page_print", [this](const nlohmann::json& json_data) {
        // Send ANALYTICS_PRINT_BEGIN event directly (no forwarding)
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": RAW json_data - " << json_data.dump();
        boost::log::core::get()->flush();

        fire_print_begin_event(json_data);
    });

    // Handle new send_page_send_file command for ANALYTICS_PRINT_SEND event
    RegisterHandler("send_page_send_file", [this](const nlohmann::json& json_data) {
        // Extract error_code from data field
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": RAW json_data - " << json_data.dump();
        boost::log::core::get()->flush();
        std::string error_code;
        if (json_data.contains("data")) {
            nlohmann::json data_field;
            if (json_data["data"].is_string()) {
                try {
                    data_field = nlohmann::json::parse(json_data["data"].get<std::string>());
                } catch (...) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to parse data string";
                }
            } else {
                data_field = json_data["data"];
            }
            error_code = data_field.value("error_code", "");
        }
        
        // Send ANALYTICS_PRINT_SEND event directly
        fire_print_send_event(json_data, error_code);
    });
    */
    RegisterHandler("start_heartbeat_cmd", [this](const nlohmann::json& json_data) {
        this->handle_start_heartbeat_cmd(json_data);
    });
    RegisterHandler("stop_heartbeat_cmd", [this](const nlohmann::json& json_data) {
        this->handle_stop_heartbeat_cmd(json_data);
    });
    RegisterHandler("set_video_elapse_cmd", [this](const nlohmann::json& json_data) {
        this->handle_set_video_elapse_cmd(json_data);
    });

    RegisterHandler("set_error_cmd", [this](const nlohmann::json& json_data) { this->handle_set_error_cmd(json_data); });

    RegisterHandler("save_user_operation_state", [this](const nlohmann::json& json_data) {
        this->handle_save_user_operation_state(json_data);
    });

    RegisterHandler("request_user_operation_state", [this](const nlohmann::json& json_data) {
        this->handle_request_user_operation_state(json_data);
    });

    RegisterHandler("request_update_plate_thumbnail", [this](const nlohmann::json& json_data) {
        this->handle_request_update_plate_thumbnail(json_data);
    });

    RegisterHandler("get_lang", [this](const nlohmann::json& json_data) {
        wxString       lan = wxGetApp().current_frontend_language_code();
        nlohmann::json commandJson;
        commandJson["command"] = "get_lang";
        commandJson["data"] = lan.ToStdString();

        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump()));
        run_script(strJS.ToStdString());
    });

    RegisterHandler("refresh_all_device", [](const nlohmann::json&) {
        if (wxGetApp().mainframe) {
            wxGetApp().mainframe->refresh_device_page();
        }
    });

    RegisterHandler("set_send_page_cloud_device", [this](const nlohmann::json& json_data) {
        const auto data = json_data.find("data");
        if (data == json_data.end() || !data->is_object())
            return;
        const auto address_value = data->find("address");
        if (address_value == data->end() || !address_value->is_string())
            return;
        const std::string address = address_value->get<std::string>();
        // Late WebView messages must not restart polling after the dialog is hidden or closing.
        if (!address.empty() && (!IsShown() || m_close_pending || m_close_allowed))
            return;
        if (wxGetApp().mainframe && wxGetApp().mainframe->get_printer_mgr_view())
            wxGetApp().mainframe->get_printer_mgr_view()->set_send_page_cloud_device(address);
    });

    RegisterHandler("get_devices", [this](const nlohmann::json& json_data) {
        nlohmann::json commandJson;
        commandJson["command"] = "get_devices";
        commandJson["data"] = DM::DataCenter::Ins().GetData();

        std::string commandStr = commandJson.dump(-1,' ',true);
        // wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandStr));
        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", commandStr);
        run_script(strJS.ToUTF8().data());
    });

    RegisterHandler("get_user", [this](const nlohmann::json& json_data) {
        auto user = wxGetApp().get_user();
        std::string country_code = wxGetApp().app_config->get("region");
        nlohmann::json top_level_json = {
            {"bLogin", user.bLogin ? 1 : 0},
            {"token", user.token},
            {"userId", user.userId},
            {"region", country_code},
        };

        nlohmann::json commandJson = {
            {"command", "get_user"},
            {"data", top_level_json.dump()}
        };

wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump()));

run_script(strJS.ToStdString());


        });

    RegisterHandler("is_dark_theme", [this](const nlohmann::json& json_data) {
        const bool is_dark = wxGetApp().dark_mode();
        WebView::ApplyDialogTheme(*this, is_dark);
        nlohmann::json commandJson;
        commandJson["command"] = "is_dark_theme";
        commandJson["data"] = is_dark;

        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump()));
        run_script(strJS.ToStdString());
    });

    RegisterHandler("get_threeMF", [this](const nlohmann::json& json_data) {
        wxString project_name = Slic3r::GUI::wxGetApp().plater()->get_project_name();

        boost::property_tree::wptree req;
        req.put(L"command", L"get_threeMF");

        boost::property_tree::wptree item;
        item.put(L"project_name", project_name);

        req.put_child(L"data", item);

        std::wostringstream oss;
        pt::write_json(oss, req, false);
        WebView::RunScript(m_browser, wxString::Format("window.handleStudioCmd(%s)", oss.str()));
        });

    RegisterHandler("get_machine_list", [this](const nlohmann::json& json_data) {
        load_machine_preset_data();
    });

    RegisterHandler("get_webrtc_local_param", [this](const nlohmann::json& json_data) {
        this->handle_get_webrtc_local_param(json_data);
    });

    RegisterHandler("buy_filament_cmd", [this](const nlohmann::json& json_data) 
    {
        string color = json_data["filamentColor"].get<std::string>();
        string type  = json_data["filamentType"].get<std::string>();
        string name  = json_data["filamentName"].get<std::string>();
        wxGetApp().OpenEshopRecommendedGoods(color, type, name);
        try
        {
            json js;
            js["type_code"] = "slice822";
            js["event_type"]      = "click_event";
            js["function_module"] = "buy_filament";
            js["module_id"]       = 1;
            js["app_version"]     = GUI_App::format_display_version().c_str();
            js["operating_system"] = wxGetOsDescription().ToStdString().c_str();
            js["timestamp"]       = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
             wxGetApp().track_event("click_event", js.dump());
        }
        catch (...){}
    });
}

void CxSentToPrinterDialog::RegisterHandler(const std::string& command, std::function<void(const nlohmann::json&)> handler)
{
    m_commandHandlers[command] = handler;
}
void CxSentToPrinterDialog::UnregisterHandler(const std::string& command)
{
    m_commandHandlers.erase(command);
}

void CxSentToPrinterDialog::OnScriptMessage(wxWebViewEvent& evt)
{
    json j;
    std::string command;
    try {
        wxString strInput = evt.GetString();
        BOOST_LOG_TRIVIAL(trace) << "DeviceDialog::OnScriptMessage;OnRecv:" << strInput.c_str();
        // wxString iterators expose UTF-16 surrogate code units as wxUniChar on
        // Windows. Parsing them directly corrupts non-BMP characters (e.g. emoji
        // in uploadName), so use the same explicit UTF-8 input as the app router.
        const auto utf8_input = strInput.ToUTF8();
        j = json::parse(utf8_input.data(), utf8_input.data() + utf8_input.length());
        command = j.at("command").get<std::string>();
        wxString strCmd = j["command"];
        BOOST_LOG_TRIVIAL(trace) << "DeviceDialog::OnScriptMessage;Command:" << strCmd;
        if(strCmd == "forward_device_detail"){
            wxPostEvent(this, wxCloseEvent(wxEVT_CLOSE_WINDOW));
        }else if(strCmd == "switch_webrtc_source")
        {
            bool isOrderPrinter = j["isOrderPrinter"].get<bool>();
            if(isOrderPrinter)
            {
                // For order printer, we use the webrtc local url
                #if ENABLE_FFMPEG
                RTSPDecoder::GetInstance()->stopPlay(); 
                #endif
            }
            else
            {
                #if defined(__linux__) || defined(__LINUX__)
                    WebRTCDecoder::GetInstance()->stopPlay();
                #endif
            }

        } else if (strCmd == "common_openurl") {
            wxLaunchDefaultBrowser(j["url"]);
            wxPostEvent(this, wxCloseEvent(wxEVT_CLOSE_WINDOW));
        }else if (strCmd == "common_open_wiki_url") {
            wxLaunchDefaultBrowser(j["url"]);
        } else if (strCmd == "test_exec_js_respone") {
            Test::EVENT_SPREAD("test_exec_js_respone", strInput.ToStdString());
        }
        
        if (DM::AppMgr::Ins().Invoke(m_browser, std::string(utf8_input.data(), utf8_input.length())))
        {
            return;
        }

        

        

        if (m_commandHandlers.find(strCmd.ToStdString()) != m_commandHandlers.end()) {
            m_commandHandlers[strCmd.ToStdString()](j);
        } else {
            BOOST_LOG_TRIVIAL(trace) << "CxSentToPrinterDialog::OnScriptMessage;Unknown Command:" << strCmd;
        }

    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "CxSentToPrinterDialog::OnScriptMessage;Command:"
                                 << command << ";Error:" << e.what();
        if (command == "send_gcode" || command == "send_3mf") {
            // The page opens its progress dialog before dispatching the command.
            // Report preparation errors through the existing upload failure flow.
            json status = {{"status_code", 1000}};
            if (j.contains("ipAddress") && j["ipAddress"].is_string())
                status["printer_ip"] = j["ipAddress"];
            if (j.contains("uploadTaskId") && j["uploadTaskId"].is_string())
                status["uploadTaskId"] = j["uploadTaskId"];
            json response = {{"command", "notify_upload_status"},
                             {"data", RemotePrint::Utils::url_encode(status.dump())}};
            const wxString script = wxString::Format("window.handleStudioCmd('%s');",
                RemotePrint::Utils::url_encode(response.dump(-1, ' ', true)));
            run_script_if_ready(script);
            if (m_upload_task_id.empty())
                close_after_upload_stopped();
        }
    }
    

}

/**
 *  Handle the "request_color_match_info" command from the sendPage browser, 
 *  and then send the request to the printerMgrView
 */
void CxSentToPrinterDialog::handle_request_color_match_info(const nlohmann::json& json_data)
{
    m_request_color_match_plateIndex = json_data["plateIndex"];
    wxString ipAddress  = json_data["ipAddress"];

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(build_match_color_cmd_info(m_request_color_match_plateIndex, ipAddress.ToStdString()));

}

/**
 *  Handle the "send_start_print_cmd" command from the sendPage browser, 
 *  and then send the request to the printerMgrView
 */
void CxSentToPrinterDialog::handle_send_start_print_cmd(const nlohmann::json& json_data)
{
    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "send_print_cmd";
    commandJson["data"]    = json_data["data"].dump(-1, ' ', true);

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));

    // Send print_begin analytics event (only success path reaches here — synchronous, no cancel/failure)
    fire_print_begin_event(json_data);
}
void CxSentToPrinterDialog::handle_set_error_cmd(const nlohmann::json& json_data)
{
    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "set_error_cmd";
    commandJson["data"]    = json_data["data"].dump();

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(RemotePrint::Utils::url_encode(commandJson.dump()));
}



void CxSentToPrinterDialog::post_notify_event(const std::vector<int>& plate_extruders, const std::vector<std::string>& extruder_match_colors, bool bUpdateSelf)
{
    wxVariantList str_variantList;
    for (const auto& str : extruder_match_colors) {
        str_variantList.Append(new wxVariant(str));
    }
    wxVariant str_variant(str_variantList);

    wxVariantList int_variantList;
    for (const auto& i : plate_extruders) {
        int_variantList.Append(new wxVariant(i));
    }
    wxVariant int_variant(int_variantList);

    wxVariantList variantList;
    variantList.Append(&str_variant);
    variantList.Append(&int_variant);

    wxCommandEvent notifyEvent(EVT_NOTIFY_PLATE_THUMBNAIL_UPDATE);
    notifyEvent.SetClientData(new wxVariant(variantList));

    //wxPostEvent(wxGetApp().plater(), notifyEvent);
    wxGetApp().plater()->update_plate_thumbnail(notifyEvent);//Optimize this code in the future

    if(bUpdateSelf)
        update_plate_preview_img_on_send_page();
}

// void CxSentToPrinterDialog::handle_request_update_plate_thumbnail(const nlohmann::json& json_data)
// {
//     std::vector<int> plate_extruders;
//     std::vector<std::string> extruder_match_colors;

//     m_request_color_match_plateIndex = json_data["plateIndex"];
//     int extruderId = json_data["extruderId"];

//     plate_extruders.emplace_back(extruderId);
//     wxString matchColor = json_data["matchColor"];
//     extruder_match_colors.emplace_back(matchColor.ToStdString());
    
    
//     post_notify_event(plate_extruders, extruder_match_colors);
// }

void CxSentToPrinterDialog::handle_request_update_plate_thumbnail(const nlohmann::json& json_data)
{
    std::vector<int> plate_extruders;
    std::vector<std::string> extruder_match_colors;

    if (m_plater->model().objects.size() == 0)
        return;

    m_request_color_match_plateIndex = json_data["plateIndex"];

    // 遍历 matchInfo 数组，解析 extruderId 和 matchColor
    for (const auto& matchInfo : json_data["matchInfo"])
    {
        int extruderId = matchInfo["extruderId"];
        std::string matchColor = matchInfo["matchColor"];

        plate_extruders.emplace_back(extruderId);
        extruder_match_colors.emplace_back(matchColor);
    }


    post_notify_event(plate_extruders, extruder_match_colors);
}

void CxSentToPrinterDialog::handle_get_webrtc_local_param(const nlohmann::json& json_data){
    std::string url = json_data["url"].get<std::string>();
    std::string  sdp = json_data["sdp"].get<std::string>();
    bool videoEncryption = false;
    auto videoEncryptionIt = json_data.find("videoEncryption");
    if (videoEncryptionIt != json_data.end() && videoEncryptionIt->is_boolean()) {
        videoEncryption = videoEncryptionIt->get<bool>();
    }

    std::string videoToken;
    auto tokenIt = json_data.find("token");
    if (tokenIt != json_data.end() && tokenIt->is_string()) {
        videoToken = tokenIt->get<std::string>();
    }

    std::string localip = "";
    try {
        // 提取域名部分
        std::string domain = DM::AppUtils::extractDomain(url);
        // 创建一个 Boost.Asio 的 io_context 对象
        boost::asio::io_context io_context;
        // 创建一个 UDP 套接字
        boost::asio::ip::udp::socket socket(io_context);
        // 连接到一个公共的 UDP 地址和端口（Google 的公共 DNS 服务器）
        socket.connect(boost::asio::ip::udp::endpoint(boost::asio::ip::address::from_string(domain), 80));
        // 获取本地端点信息
        boost::asio::ip::udp::endpoint local_endpoint = socket.local_endpoint();
        // 关闭套接字
        socket.close();
        // 返回本地 IP 地址的字符串表示
        localip = local_endpoint.address().to_string();
    }
    catch (const std::exception& e) {
        // 若出现异常，输出错误信息并返回空字符串
        std::cerr << "Error: " << e.what() << std::endl;
    }
    if (!localip.empty())
    {
        std::string mdns_addr = "";
        std::vector<std::string> tokens;
        boost::split(tokens, sdp, boost::is_any_of("\n"));
        for (const auto& token : tokens) {
            if (token.find("a=candidate") != std::string::npos) {
                std::vector<std::string> sub_tokens;
                boost::split(sub_tokens, token, boost::is_any_of(" "));
                mdns_addr = sub_tokens[4];
                break;
                //sdp = sdp.replace("a=candidate", "a=candidate" + " " + "raddr=" + localip);
            }
        }
        if (!mdns_addr.empty())
        {
            boost::algorithm::replace_first(sdp, mdns_addr, localip);
        }

        //sdp = sdp.replace("
    }

    nlohmann::json j;
    j["type"] = "offer";
    j["sdp"] = sdp;
    if (!videoToken.empty()) {
        j["token"] = videoToken;
    }

    std::string d = j.dump();
    std::string e = cereal::base64::encode((unsigned char const*)d.c_str(), d.length());

    if (!videoEncryption && url.rfind("https://", 0) == 0) {
        videoEncryption = true;
    }

    std::string responseBody;
    std::string responseError;
    unsigned responseStatus = 0;

    try {
        Http http = Http::post(url);
        RemotePrint::LanPrinterProxy::apply(http);
        http.timeout_connect(5)
            .timeout_max(15)
            .header("Content-Type", "plain/text")
            .set_post_body(e);
        if (videoEncryption) {
            http.ca_file(Slic3r::resources_dir() + "/cert/ca.crt")
                .ssl_verify_peer(true)
                .ssl_verify_host(false).ssl_ignore_certificate_time(true);
        }
        http.on_complete([&](std::string body, unsigned http_status) {
                responseBody = body;
                responseStatus = http_status;
            })
            .on_error([&](std::string body, std::string error, unsigned http_status) {
                responseBody = body;
                responseError = error;
                responseStatus = http_status;
            })
            .perform_sync();
    } catch (const std::exception& ex) {
        responseError = ex.what();
    }

    nlohmann::json out_data;
    if (!responseBody.empty()) {
        out_data["sdp"] = responseBody;
    } else {
        out_data["status"] = responseStatus;
        out_data["error"] = responseError;
    }
    out_data["url"] = url;
    out_data["videoEncryption"] = videoEncryption;
    out_data["status"] = responseStatus;

    nlohmann::json commandJson;
    commandJson["command"] = "get_webrtc_local_param";
    commandJson["data"] = out_data;

    auto encoded = RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true));
    wxString strJS = wxString::Format("window.handleStudioCmd('%s');", encoded);
    run_script(strJS.ToStdString());

}

std::string CxSentToPrinterDialog::build_match_color_cmd_info(int plateIndex, const std::string& ipAddress)
{
    PartPlate*     plate = wxGetApp().plater()->get_partplate_list().get_plate(plateIndex);
    if(!plate)
        return "";

    if(m_backup_extruder_colors.size() <= 0) {
        return "";
    }

    // get filament types
    std::vector<std::string> filament_presets = wxGetApp().preset_bundle->filament_presets;
    std::vector<std::string> filament_types;

    if(m_plater->only_gcode_mode()) {
        GCodeProcessorResult* current_result = m_plater->get_partplate_list().get_current_slice_result();
        if(current_result) {
            for (auto f_type : current_result->creality_extruder_types) {
                filament_types.emplace_back(f_type);
            }
        }

    }
    else {
        for (const auto& preset_name : filament_presets) {
            std::string     filament_type;
            Slic3r::Preset* preset = wxGetApp().preset_bundle->filaments.find_preset(preset_name);
            if (preset) {
                preset->get_filament_type(filament_type);
                filament_types.emplace_back(filament_type);
            }
        }
        // Append types for mixed (virtual) filaments to stay in sync with
        // m_backup_extruder_colors which already includes mixed display colors.
        const auto& mixed = wxGetApp().preset_bundle->mixed_filaments.mixed_filaments();
        size_t      num_physical = filament_types.size();
        for (const auto& mf : mixed) {
            if (!mf.enabled || mf.deleted)
                continue;
            if (mf.component_a >= 1 && mf.component_a <= num_physical)
                filament_types.emplace_back(filament_types[mf.component_a - 1]);
            else
                filament_types.emplace_back("PLA");
        }
    }

    nlohmann::json           plate_extruder_colors_json     = nlohmann::json::array();
    std::vector<int> plate_extruders = plate->get_used_extruders();
    if(m_plater->only_gcode_mode()) {
        plate_extruders = m_plater->get_gcode_extruders_in_only_gcode_mode();
    }
    if (plate_extruders.size() > 0) {
        for (const auto& extruder : plate_extruders) {
            if(m_backup_extruder_colors.size() > (extruder-1) &&
               filament_types.size()          > (extruder-1)) {
                nlohmann::json extruder_info = {
                    {"extruder_id", extruder}, 
                    {"extruder_color", m_backup_extruder_colors[extruder - 1]},
                    {"filament_type", filament_types[extruder - 1]}
                };
                plate_extruder_colors_json.push_back(extruder_info);
            }
        }
    }

    // Create top-level JSON object
    nlohmann::json top_level_json = {
        {"printer_ip", ipAddress},
        {"plate_extruder_colors", plate_extruder_colors_json}
    };

    // Create command JSON object
    nlohmann::json commandJson = {
        {"command", "req_match_color_info"},
        {"data", top_level_json.dump()}
    };

    // Encode the command string
    return RemotePrint::Utils::url_encode(commandJson.dump());
}

void CxSentToPrinterDialog::notify_update_plate_thumbnail_data(const nlohmann::json& json_data)
{
    if (m_plater->model().objects.size() == 0)
        return;
    const auto& dataInfo = json_data["data"];
    std::vector<int> plate_extruders;
    std::vector<std::string> extruder_match_colors;

    for (const auto& matchInfo : dataInfo) {
        plate_extruders.emplace_back(matchInfo["extruderId"]);
        extruder_match_colors.emplace_back(matchInfo["matchColor"]);
    }

    post_notify_event(plate_extruders, extruder_match_colors);

}

void CxSentToPrinterDialog::update_plate_preview_img_on_send_page()
{
    std::string str_val = get_updated_plate_preview_img(m_request_color_match_plateIndex);
    if(str_val.empty())
        return;

    wxString strJS = wxString::Format("window.handleStudioCmd('%s');", str_val);

    run_script(strJS.ToStdString());
}

/**
 * Processes the received color match information from the printerMgrView
 * and prepares it to be sent to the send page.
 */
void CxSentToPrinterDialog::handle_receive_color_match_info(const nlohmann::json& json_data)
{
    notify_update_plate_thumbnail_data(json_data);

    boost::property_tree::wptree req;
    req.put(L"command", L"update_color_match_info");
    req.put(L"data", from_u8(json_data["data"].dump()));

    std::wostringstream oss;
    pt::write_json(oss, req, false);
    BOOST_LOG_TRIVIAL(warning) << oss.str();

    WebView::RunScript(m_browser, wxString::Format("window.handleStudioCmd(%s)", oss.str()));

}

void CxSentToPrinterDialog::handle_send_3mf(const nlohmann::json& json_data)
{
    if (m_close_pending)
        return;

    // Fire click_send_single analytics event when user clicks "Send Only" button (3MF path)
    AnalyticsEventPayload payload;
    payload.type = AnalyticsDataEventType::ANALYTICS_CLICK_SEND_SINGLE;
    AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);

    if(!m_plater)
        return;

    int      plateIndex = json_data["printPlateIndex"];  // which plate to print
    wxString ipAddress  = json_data["ipAddress"];
    std::string upload3mfName = json_data["upload3mfName"];
    bool secureConnection = json_data.value("secureConnection", false);

    RemotePrint::RemotePrinterManager::getInstance().setSecureConnectionMap(ipAddress.ToStdString(), secureConnection);

    std::string tmp_3mf_path = "";
    if (m_plater->only_gcode_mode())
    {
        tmp_3mf_path = m_plater->get_last_loaded_3mf().string();
    } 
    else 
    {
        boost::filesystem::path temp_path(m_plater->model().get_backup_path("Metadata"));
        temp_path /= (boost::format(".%1%.%2%_upload.3mf") % get_current_pid() % plateIndex).str();

        tmp_3mf_path = temp_path.string();

        // 不传 plate_idx（用默认值 -1 = PLATE_CURRENT_IDX），让 store_to_3mf_structure
        // 把所有盘的 gcode 都打进 3mf 包（与"导出所有切片文件"行为一致）。
        // export_3mf 内部会为每个盘共享同一时间戳生成 task_id 并写入对应 gcode。
        int result = m_plater->export_3mf(tmp_3mf_path, SaveStrategy::UploadToPrinter);
        if (result < 0) {
            BOOST_LOG_TRIVIAL(warning) << "handle_send_3mf: export_3mf failed";
            return;
        }
    }

    if (tmp_3mf_path.empty())
        return;

    m_last_send_format = "3MF";
    m_print_send_fired = false;
    if (!m_ui_gate)
        return;
    m_ui_gate->active_frontend_data = json_data;
    const std::uint64_t upload_generation = ++m_ui_gate->generation;
    const std::weak_ptr<SendToPrinterUiGate> weak_ui_gate = m_ui_gate;

    {
        // upload analytics data here
        auto device = DM::DataCenter::Ins().get_printer_data(ipAddress.ToStdString());
        if (device.valid && !device.mac.empty()) {
            check_upload_analytics_data(device.mac);
        } else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": Invalid device data for IP=" << ipAddress.ToStdString();
        }
    }
    

    m_uploadingIp = ipAddress;
    m_upload_task_id = RemotePrint::RemotePrinterManager::getInstance().pushUploadTasks(
        ipAddress.ToStdString(), upload3mfName, tmp_3mf_path,
        [weak_ui_gate, upload_generation, json_data](std::string ip, float progress,double speed) {
            nlohmann::json top_level_json;
            top_level_json["printer_ip"] = ip;
            top_level_json["progress"]   = progress;
            top_level_json["speed"]   = speed;
            std::string json_str = top_level_json.dump();

            // create command to send to the webview
            nlohmann::json commandJson;
            commandJson["command"] = "display_upload_progress";
            commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);

            wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));

            post_to_send_dialog(weak_ui_gate,
                [strJS](CxSentToPrinterDialog& dialog) {
                    dialog.run_script_if_ready(strJS);
                },
                upload_generation);
        },
        [weak_ui_gate, upload_generation, json_data](std::string ip, int statusCode) {
            nlohmann::json top_level_json;
            top_level_json["printer_ip"]  = ip;
            top_level_json["status_code"] = statusCode;

            // Fire print_send event for non-success cases (cancel/close or network failure)
            // Success case (statusCode==0) is handled in completion callback with richer error info
            std::string json_str = top_level_json.dump();

            // create command to send to the webview
            nlohmann::json commandJson;
            commandJson["command"] = "notify_upload_status";
            commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);

            wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
            
            post_to_send_dialog(weak_ui_gate,
                [strJS, statusCode, json_data](CxSentToPrinterDialog& dialog) {
                    if (statusCode != 0) {
                        dialog.fire_print_send_event(json_data, std::to_string(statusCode));
                    }
                    dialog.run_script_if_ready(strJS);
                    dialog.close_after_upload_stopped(statusCode == 601);
                },
                upload_generation);
        }, [weak_ui_gate, upload_generation, tmp_3mf_path, json_data](std::string ip, std::string body) {

            int statusCode = 1;
            std::string status_msg = "";
            json jBody = json::parse(body);
            if (jBody.contains("code") && jBody["code"].is_number_integer()) {
                statusCode = jBody["code"];
            }
            if(jBody.contains("message") && jBody["message"].is_string()) {
                status_msg = jBody["message"];
            }

            // Send print_send analytics event
            std::string err = (statusCode == 0) ? "0" : (status_msg.empty() ? std::to_string(statusCode) : status_msg);

            nlohmann::json commandJson;
            commandJson["command"] = "notify_send_complete";
            wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));

            post_to_send_dialog(weak_ui_gate, [strJS,tmp_3mf_path, statusCode, status_msg, json_data, err](CxSentToPrinterDialog& dialog) {
                dialog.fire_print_send_event(json_data, err);
                try
                    {
                        if (dialog.m_browser != nullptr && !dialog.m_browser->IsBeingDeleted() && !dialog.m_browser->IsBusy()) {
                            dialog.run_script(strJS.ToStdString());
                        }

                        if(wxGetApp().is_privacy_checked()) {
                            json js;
                            js["type_code"] = "slice813";
                            js["client_id"] = wxGetApp().get_client_id();
                            js["file_format"] = "3mf";

                            std::uintmax_t size_bytes = 0;
                            size_bytes = boost::filesystem::file_size(tmp_3mf_path);
                            double size_mb = size_bytes / (1024.0 * 1024.0);  // MB
                            std::ostringstream oss;
                            oss << std::fixed << std::setprecision(2) << size_mb;
                            js["file_size"] = oss.str();

                            js["status_code"] = statusCode;
                            js["message"] = status_msg;
                            js["operation_date"] = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
                            js["app_version"] = GUI_App::format_display_version().c_str();

                            wxGetApp().track_event("send_file_complete", js.dump());
                        }
                    }
                    catch (...)
                    {
                    }
                },
                upload_generation);
        });
}
void CxSentToPrinterDialog::handle_cancel_send(const nlohmann::json& json_data) {
    int      plateIndex = json_data["plateIndex"];
    wxString ipAddress  = json_data["ipAddress"];
    m_send_was_canceled = true;
    auto& upload_manager = RemotePrint::RemotePrinterManager::getInstance();
    if (!m_upload_task_id.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "[UploadCancel] cancel task " << m_upload_task_id;
        upload_manager.cancelUploadTask(m_upload_task_id);
    } else {
        BOOST_LOG_TRIVIAL(warning) << "[UploadCancel] cancel arrived before task creation, address="
                                   << ipAddress.ToStdString();
        upload_manager.cancelUpload(ipAddress.ToStdString());
    }

    // Send print_send analytics event for cancel case
    fire_print_send_event(json_data, "Cancel");
}
void CxSentToPrinterDialog::handle_start_heartbeat_cmd(const nlohmann::json& json_data) {
    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "start_heartbeat_cmd";
    commandJson["data"]    = json_data["data"].dump(-1, ' ', true);

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
}
void CxSentToPrinterDialog::handle_stop_heartbeat_cmd(const nlohmann::json& json_data) {
     // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "stop_heartbeat_cmd";
    commandJson["data"]    = json_data["data"].dump(-1, ' ', true);

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
}

void CxSentToPrinterDialog::handle_set_video_elapse_cmd(const nlohmann::json& json_data) {
    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "set_video_elapse_cmd";
    commandJson["data"]    = json_data["data"].dump(-1, ' ', true);

    wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
}

void CxSentToPrinterDialog::handle_register_complete(const nlohmann::json& json_data)
{
    if (m_plater) {
        update_send_page_content();
    }
}


void CxSentToPrinterDialog::handle_send_gcode(const nlohmann::json& json_data) 
{
    if (m_close_pending)
        return;

    // Fire click_send_single analytics event when user clicks "Send Only" button
    AnalyticsEventPayload payload;
    payload.type = AnalyticsDataEventType::ANALYTICS_CLICK_SEND_SINGLE;
    AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);

    int      plateIndex = json_data["plateIndex"];
    wxString ipAddress  = json_data["ipAddress"];
    std::string uploadName = json_data["uploadName"];  // convert from wxString to std::string would cause exception
    bool oldPrinter = json_data["oldPrinter"];
    int  moonrakerPort = json_data["moonrakerPort"];
    bool secureConnection = json_data.value("secureConnection", false);
    RemotePrint::RemotePrinterManager::getInstance().setSecureConnectionMap(ipAddress.ToStdString(), secureConnection);
    std::string uploadTaskId;
    if (json_data.contains("uploadTaskId") && json_data["uploadTaskId"].is_string())
        uploadTaskId = json_data["uploadTaskId"].get<std::string>();
    const int device_type = json_data.value("deviceType", -1);
    const bool is_wan_old_printer = oldPrinter && device_type == 1;
    const bool is_wan_upload = is_wan_old_printer ||
                               (!oldPrinter && ipAddress.ToStdString().find('.') == std::string::npos);

    if (oldPrinter && !is_wan_old_printer)
    {
        std::string strIpAddr = ipAddress.ToStdString();
        RemotePrint::RemotePrinterManager::getInstance().setOldPrinterMap(strIpAddr);
    }

    if (moonrakerPort > 0)
    {
        std::string strIpAddr = ipAddress.ToStdString();
        if (strIpAddr.find('(') != std::string::npos)
        {
           RemotePrint::RemotePrinterManager::getInstance().setKlipperPrinterMap(strIpAddr, moonrakerPort);
        }
    }

    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(plateIndex);
    if (plate && !plate->has_tower_overlap()) {

        m_last_send_format = "GCode";
        m_print_send_fired = false;
        if (!m_ui_gate)
            return;
        m_ui_gate->active_frontend_data = json_data;
        const std::uint64_t upload_generation = ++m_ui_gate->generation;
        const std::weak_ptr<SendToPrinterUiGate> weak_ui_gate = m_ui_gate;

        {
            // upload analytics data here
            auto device = DM::DataCenter::Ins().get_printer_data(ipAddress.ToStdString());
            if (!device.valid || device.mac.empty()) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": Invalid device data for IP=" << ipAddress.ToStdString();
                return;
            }
            AnalyticsDataUploadManager::getInstance().triggerUploadTasks(AnalyticsUploadTiming::ON_CLICK_START_PRINT_CMD,
                                                                            {AnalyticsDataEventType::ANALYTICS_GLOBAL_PRINT_PARAMS,
                                                                             AnalyticsDataEventType::ANALYTICS_OBJECT_PRINT_PARAMS}, plateIndex,device.mac);
            AnalyticsEventPayload payload1;
            payload1.type = AnalyticsDataEventType::ANALYTICS_GLOBAL_PRINT_PARAMS;
            AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload1, plateIndex, device.mac);
            AnalyticsEventPayload payload2;
            payload2.type = AnalyticsDataEventType::ANALYTICS_OBJECT_PRINT_PARAMS;
            AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload2, plateIndex, device.mac);
        }

        std::string gcodeFilePath;
        if (m_plater->only_gcode_mode()) {

            GCodeProcessorResult* plate_gcode_result = plate->get_slice_result();
            if (plate_gcode_result)
            {
                gcodeFilePath = plate_gcode_result->filename;
            }

            if (gcodeFilePath.empty())
                return;

        }
        else{
            gcodeFilePath = _L(plate->get_tmp_gcode_path()).ToUTF8();
        }

		// Run post-processing scripts before sending to printer
        if (!m_plater->only_gcode_mode()) {
            try {
                Slic3r::Print* print = nullptr;
                plate->get_print((Slic3r::PrintBase**)&print, nullptr, nullptr);
                if (print) {
                    std::string output_name = gcodeFilePath;
                    run_post_process_scripts(gcodeFilePath, false, "File", output_name, print->full_print_config());
                }
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << "Post-processing script failed when sending to printer: " << e.what();
            }
        }
        
        // Release GCodeViewer file mapping lock before replacing task_id placeholder
        {
            // Release GCodeViewer's mapped_file_source (same as export_3mf flow)
            m_plater->get_preview_canvas3D()->get_gcode_viewer().release_gcode_file_mapping();
            
            // 每次发送直接生成新的 task_id（用当前时间戳），写入 GCode 并缓存
            auto& tracker = AnalyticsDataUploadManager::ProjectModificationTracker::getInstance();
            int display_plate_id = plateIndex + 1;
            std::string task_id = tracker.generate_task_id(display_plate_id);
            tracker.replace_task_id_placeholder_in_gcode(gcodeFilePath, task_id);
            tracker.set_plate_task_id(plateIndex, task_id);
            tracker.set_current_task_id(task_id);
        }
        
        m_uploadingIp = ipAddress;
        m_upload_task_id = RemotePrint::RemotePrinterManager::getInstance().pushUploadTasks(
            ipAddress.ToStdString(), uploadName, gcodeFilePath,
            [weak_ui_gate, upload_generation, uploadTaskId, is_wan_upload, json_data](std::string ip, float progress,double speed) {

                nlohmann::json top_level_json;
                top_level_json["printer_ip"] = ip;
                top_level_json["progress"]  = progress;
                top_level_json["speed"]  = round(speed);
                if (is_wan_upload && !uploadTaskId.empty())
                    top_level_json["uploadTaskId"] = uploadTaskId;

                std::string json_str = top_level_json.dump();

                // create command to send to the webview
                nlohmann::json commandJson;
                commandJson["command"] = "display_upload_progress";
                commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);

                wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));

                post_to_send_dialog(weak_ui_gate,
                    [strJS](CxSentToPrinterDialog& dialog) {
                        dialog.run_script_if_ready(strJS);
                    },
                    upload_generation);
            },
            [weak_ui_gate, upload_generation, uploadTaskId, is_wan_upload, json_data](std::string ip, int statusCode) {
                // Fire print_send event for non-success cases (cancel/close or network failure)
                // Success case (statusCode==0) is handled in completion callback with richer error info
                nlohmann::json top_level_json;
                top_level_json["status_code"]  = statusCode;
                if (is_wan_upload && !uploadTaskId.empty())
                    top_level_json["uploadTaskId"] = uploadTaskId;
                std::string json_str = top_level_json.dump();
                
                nlohmann::json commandJson;
                commandJson["command"] = "notify_upload_status";
                commandJson["data"] = RemotePrint::Utils::url_encode(json_str);
                wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
                
                post_to_send_dialog(weak_ui_gate,
                    [strJS, statusCode, json_data](CxSentToPrinterDialog& dialog) {
                        if (statusCode != 0) {
                            dialog.fire_print_send_event(json_data, std::to_string(statusCode));
                        }
                        dialog.run_script_if_ready(strJS);
                        dialog.close_after_upload_stopped(statusCode == 601);
                    },
                    upload_generation);
            },
            [weak_ui_gate, upload_generation, gcodeFilePath, uploadTaskId, json_data](std::string ip, std::string body){
                int deviceType = 0;//local device
                int statusCode = 1;
                std::string status_msg = "";
                json jBody = json::parse(body);
                if (jBody.contains("code") && jBody["code"].is_number_integer()) {
                    statusCode = jBody["code"];
                }
                if(jBody.contains("message") && jBody["message"].is_string()) {
                    status_msg = jBody["message"];
                }

                // Send print_send analytics event
                std::string err = (statusCode == 0) ? "0" : (status_msg.empty() ? std::to_string(statusCode) : status_msg);

                nlohmann::json top_level_json;
                top_level_json["status_code"] = statusCode;
                top_level_json["id"] = "";
                top_level_json["name"] = "";
                top_level_json["type"] = "";
                top_level_json["filekey"] = "";
                if(jBody.contains("result") && jBody["result"].contains("list") &&jBody["result"]["list"].size()>=0){
                    deviceType = 1;//CX device
                    if(jBody["result"]["list"][0].contains("id"))top_level_json["id"]=jBody["result"]["list"][0]["id"];
                    if(jBody["result"]["list"][0].contains("name"))top_level_json["name"]=jBody["result"]["list"][0]["name"];
                    if(jBody["result"]["list"][0].contains("type"))top_level_json["type"]=jBody["result"]["list"][0]["type"];
                    if(jBody["result"]["list"][0].contains("filekey"))top_level_json["filekey"]=jBody["result"]["list"][0]["filekey"];
                    if (!uploadTaskId.empty())
                        top_level_json["uploadTaskId"] = uploadTaskId;
                }
                

                std::string json_str;
                if(1 == deviceType)
                { json_str = top_level_json.dump(-1, ' ', true);}

                nlohmann::json commandJson;
                commandJson["command"] = "notify_send_complete";
                commandJson["data"] = RemotePrint::Utils::url_encode(json_str);

                wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));

                post_to_send_dialog(weak_ui_gate, [strJS, statusCode, status_msg, gcodeFilePath, json_data, err](CxSentToPrinterDialog& dialog) {
                    dialog.fire_print_send_event(json_data, err);
                    try
                    {
                        if (dialog.m_browser != nullptr && !dialog.m_browser->IsBeingDeleted() && !dialog.m_browser->IsBusy()) {
                            dialog.run_script(strJS.ToStdString());
                        }

                        if(wxGetApp().is_privacy_checked()) {
                            json js;
                            js["type_code"] = "slice813";
                            js["client_id"] = wxGetApp().get_client_id();
                            js["file_format"] = "gcode";

                            std::uintmax_t size_bytes = 0;
                            size_bytes = boost::filesystem::file_size(gcodeFilePath);
                            double size_mb = size_bytes / (1024.0 * 1024.0);  // MB
                            std::ostringstream oss;
                            oss << std::fixed << std::setprecision(2) << size_mb;
                            js["file_size"] = oss.str();

                            js["status_code"] = statusCode;
                            js["message"] = status_msg;
                            js["operation_date"] = Slic3r::Utils::utc_timestamp(Slic3r::Utils::get_current_time_utc());
                            js["app_version"] = GUI_App::format_display_version().c_str();

                            wxGetApp().track_event("send_file_complete", js.dump());
                        }
                    }
                    catch (...)
                    {
                    }
                },
                upload_generation);
            });
    }
}

void CxSentToPrinterDialog::load_url(const wxString& url, const wxString& apikey)
{
    if (m_browser == nullptr)
        return;
    m_apikey = apikey;
    m_apikey_sent = false;
    m_browser->LoadURL(url);
    //m_browser->SetFocus();
    UpdateState();
}

void CxSentToPrinterDialog::restore_extruder_colors()
{
    if (m_plater->model().objects.size() == 0)
        return;
    if(m_backup_extruder_colors.size() == 0)
        return;
    
    std::vector<int> plate_extruders;
    for(int i = 0; i < m_backup_extruder_colors.size(); i++)
    {
        plate_extruders.emplace_back(i+1);
    }
    
    post_notify_event(plate_extruders, m_backup_extruder_colors, false);
}

void CxSentToPrinterDialog::clear_cloud_device_refresh_target()
{
    if (wxGetApp().mainframe && wxGetApp().mainframe->get_printer_mgr_view())
        wxGetApp().mainframe->get_printer_mgr_view()->set_send_page_cloud_device("");
}

bool CxSentToPrinterDialog::Show(bool show)
{
    if (!show)
        clear_cloud_device_refresh_target();
    return wxDialog::Show(show);
}

std::string CxSentToPrinterDialog::get_updated_plate_preview_img(int plateIndex)
{
    if (wxGetApp().plater()->only_gcode_mode())
        return "";

    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(plateIndex);
    if (!plate)
        return "";

    if (plate && plate->thumbnail_data.is_valid()) 
    {
        wxImage image(plate->thumbnail_data.width, plate->thumbnail_data.height);
        image.InitAlpha();
        for (unsigned int r = 0; r < plate->thumbnail_data.height; ++r) {
            unsigned int rr = (plate->thumbnail_data.height - 1 - r) * plate->thumbnail_data.width;
            for (unsigned int c = 0; c < plate->thumbnail_data.width; ++c) {
                unsigned char* px = (unsigned char*) plate->thumbnail_data.pixels.data() + 4 * (rr + c);
                image.SetRGB((int) c, (int) r, px[0], px[1], px[2]);
                image.SetAlpha((int) c, (int) r, px[3]);
            }
        }

        wxImage resized_image = image.Rescale(256, 256, wxIMAGE_QUALITY_HIGH);

        wxMemoryOutputStream mem_stream;
        if (!resized_image.SaveFile(mem_stream, wxBITMAP_TYPE_PNG)) {
            wxLogError("Failed to save image to memory stream.");
        }

        auto size = mem_stream.GetSize();
        auto imgdata = new unsigned char[size];
        mem_stream.CopyTo(imgdata, size);

        std::size_t encoded_size = boost::beast::detail::base64::encoded_size(size);
        std::string img_base64_data(encoded_size, '\0');
        boost::beast::detail::base64::encode(&img_base64_data[0], imgdata, size);

        nlohmann::json top_level_json;
        top_level_json["image"]       = "data:image/png;base64," + std::move(img_base64_data);
        top_level_json["plate_index"] = plateIndex;

        std::string json_str = top_level_json.dump();

        // create command to send to the webview
        nlohmann::json commandJson;
        commandJson["command"] = "update_plate_preview_img";
        commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);

        std::string commandStr = commandJson.dump();

        return RemotePrint::Utils::url_encode(commandStr);
    }

    return "";
}
std::string CxSentToPrinterDialog::get_onlygcode_plate_data_on_show()
{

    nlohmann::json           colors_json     = nlohmann::json::array();
    nlohmann::json filament_types_json = nlohmann::json::array();
    nlohmann::json json_array = nlohmann::json::array();

    std::string printer_model = "";
    std::string printer_name = "";
    float       nozzle_diameter = 0.0f;

    m_backup_extruder_colors.clear();
    std::string project_name = wxGetApp().plater()->get_preview_only_filename();
    std::regex  pattern(R"(.*\.(gcode))", std::regex::icase);
    m_is_only_gcode_mode = std::regex_match(project_name, pattern);

    for (int i = 0; i < wxGetApp().plater()->get_partplate_list().get_plate_count(); i++) 
    {
        PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(i);
        if (!plate) 
        {
            continue;
        }

        GCodeProcessorResult* current_result = plate->get_slice_result();
        if (!current_result || current_result->filename.empty())
            continue;

        nlohmann::json json_data;
        append_bed_type(json_data, current_result->bed_type);
        if (!current_result->image_data.empty())
        {
            printer_model = current_result->printer_model;
            printer_name = current_result->printer_settings_id;
            nozzle_diameter = current_result->nozzle_diameter;
            int color_index = 0;
            for (auto color : current_result->creality_default_extruder_colors) {
                if(colors_json.size()<=color_index)
                {
                    colors_json.push_back(color);
                    m_backup_extruder_colors.push_back(color);
                }
                else
                {
                    if(color!="")
                    {
                        colors_json[color_index] = color;
                        m_backup_extruder_colors[color_index] = color;
                    }
                        
                }
                    
                color_index++;
            }
            // filament_types_json
            if(filament_types_json.size() ==0)
            {
                for (auto filament_type : current_result->creality_extruder_types) {
                    filament_types_json.push_back(filament_type);
                }
            }
            int            size    = 0;
            unsigned char* imgdata = nullptr;
            ThumbnailData  data;
            int            maxIndex = current_result->image_data.size() - 1;
            if (maxIndex >= 0) {
                data.width  = current_result->image_data[maxIndex].first[0];
                data.height = current_result->image_data[maxIndex].first[1];
                data.pixels = current_result->image_data[maxIndex].second;
            }

            size    = data.pixels.size();
            imgdata = new unsigned char[size];
            memcpy(imgdata, data.pixels.data(), size);
            std::size_t encoded_size = boost::beast::detail::base64::encoded_size(size);
            std::string img_base64_data(encoded_size, '\0');
            boost::beast::detail::base64::encode(&img_base64_data[0], imgdata, size);

            json_data["image"]       = "data:image/png;base64," + std::move(img_base64_data);
            json_data["plate_index"] = plate->get_index();

            boost::filesystem::path gcode_path(current_result->filename);
            json_data["upload_gcode__name"] = gcode_path.filename().string();
            json_data["gcode_size"] = gcode_file_size_bytes(current_result->filename);

            nlohmann::json extruders_json = nlohmann::json::array();
            int            extruder_index = 1;
            for (const auto& extruder : current_result->creality_default_extruder_colors) {
                if (!extruder.empty()) {
                    extruders_json.push_back(extruder_index);
                }
                extruder_index++;
            }
            json_data["plate_extruders"] = extruders_json;

            wxString total_weight_str;
            wxString print_time_str;
            get_gcode_display_info(total_weight_str, print_time_str, m_plater->get_partplate_list().get_curr_plate());
            json_data["total_weight"] = total_weight_str.ToStdString();
            json_data["print_time"]   = print_time_str.ToStdString();

            nlohmann::json   filamentJsonArray = nlohmann::json::array();
            std::vector<int> extruders_vec = extruders_json.get<std::vector<int>>();
            get_filament_length_info(extruders_vec, plate, filamentJsonArray);
            json_data["filament_length"] = filamentJsonArray;

            get_gcode_temperature_info(plate,json_data);

            get_nozzle_info(extruders_vec, plate, json_data);

            append_generated_filament_mapping(json_data, current_result);

            json_array.push_back(json_data);

        } else {
            boost::filesystem::path gcode_path(current_result->filename);
            json_data["upload_gcode__name"] = gcode_path.filename().string();
            json_data["gcode_size"] = gcode_file_size_bytes(current_result->filename);

            if (plate && plate->thumbnail_data.is_valid()) {
                wxImage image(plate->thumbnail_data.width, plate->thumbnail_data.height);
                image.InitAlpha();
                for (unsigned int r = 0; r < plate->thumbnail_data.height; ++r) {
                    unsigned int rr = (plate->thumbnail_data.height - 1 - r) * plate->thumbnail_data.width;
                    for (unsigned int c = 0; c < plate->thumbnail_data.width; ++c) {
                        unsigned char* px = (unsigned char*) plate->thumbnail_data.pixels.data() + 4 * (rr + c);
                        image.SetRGB((int) c, (int) r, px[0], px[1], px[2]);
                        image.SetAlpha((int) c, (int) r, px[3]);
                    }
                }
                wxImage resized_image = image.Rescale(256, 256, wxIMAGE_QUALITY_HIGH);

                wxMemoryOutputStream mem_stream;
                if (!resized_image.SaveFile(mem_stream, wxBITMAP_TYPE_PNG)) {
                    wxLogError("Failed to save image to memory stream.");
                }

                auto size = mem_stream.GetSize();
                auto imgdata = new unsigned char[size];
                mem_stream.CopyTo(imgdata, size);

                std::size_t encoded_size = boost::beast::detail::base64::encoded_size(size);
                std::string img_base64_data(encoded_size, '\0');
                boost::beast::detail::base64::encode(&img_base64_data[0], imgdata, size);

                json_data["image"]       = "data:image/png;base64," + std::move(img_base64_data);
            }
           
            json_data["plate_index"] = plate->get_index();
            json_data["plate_extruders"] = nlohmann::json::array();
            json_data["total_weight"] = "";
            json_data["print_time"]   = "";
            append_generated_filament_mapping(json_data, current_result);
            json_array.push_back(json_data);
        }
    }

    nlohmann::json top_level_json;
    top_level_json["extruder_colors"] = std::move(colors_json);
    top_level_json["filament_types"]    = std::move(filament_types_json);
    top_level_json["plates"]          = std::move(json_array);
    top_level_json["is_only_gcode_mode"] = m_is_only_gcode_mode;

    int cur_plate_index                   = m_plater->get_partplate_list().get_curr_plate_index();
    top_level_json["current_plate_index"] = cur_plate_index;
    if(printer_name.empty())
    {
        if (printer_model.empty())
        {
            printer_name = _L("Unknown model").ToUTF8().data();
        }
        else
        {
            printer_name = (boost::format("%s %.1f nozzle") % printer_model % nozzle_diameter).str();
        }
    }
    
    //std::string presetname = wxGetApp().preset_bundle->prints.get_selected_preset_name();
    top_level_json["printer_model"] = printer_model;
    top_level_json["preset_name"] = printer_name;

    std::string json_str         = top_level_json.dump(-1, ' ', true);

    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "update_plate_data";
    commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);

    std::string commandStr = commandJson.dump(-1, ' ', true);

    return RemotePrint::Utils::url_encode(commandStr);
}

void CxSentToPrinterDialog::replaceIllegalChars(std::string& str)
{
    const std::unordered_set<char> illegalChars = { '/', '\\', ':', '*', '?', '"', '<', '>', '|' };
    for (char& ch : str)
    {
        if (illegalChars.find(ch) != illegalChars.end())
        {
            ch = '_';
        }
    }
}

void CxSentToPrinterDialog::check_upload_analytics_data(const std::string& device_ip)
{
    for (int i = 0; i < wxGetApp().plater()->get_partplate_list().get_plate_count(); i++) {
        PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(i);
        if (!plate) {
            continue;
        }

        if ((plate->is_slice_result_ready_for_print() || m_plater->only_gcode_mode()) && plate->thumbnail_data.is_valid())
        {
            // upload analytics data here
            AnalyticsDataUploadManager::getInstance().triggerUploadTasks(AnalyticsUploadTiming::ON_CLICK_START_PRINT_CMD,
                                                                        {AnalyticsDataEventType::ANALYTICS_GLOBAL_PRINT_PARAMS,
                                                                         AnalyticsDataEventType::ANALYTICS_OBJECT_PRINT_PARAMS}, plate->get_index(), device_ip);
            AnalyticsEventPayload payload1;
            payload1.type = AnalyticsDataEventType::ANALYTICS_GLOBAL_PRINT_PARAMS;
            AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload1, plate->get_index(), device_ip);
            AnalyticsEventPayload payload2;
            payload2.type = AnalyticsDataEventType::ANALYTICS_OBJECT_PRINT_PARAMS;
            AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload2, plate->get_index(), device_ip);
        }
    }
}

void CxSentToPrinterDialog::fire_print_send_event(const nlohmann::json& frontend_data, const std::string& error_code)
{
    // Log input parameters for debugging
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": frontend_data - " << frontend_data.dump();
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": error_code - " << error_code << "  m_print_send_fired " << m_print_send_fired;
    boost::log::core::get()->flush();
    
    if (m_print_send_fired) {
        return;
    }
    m_print_send_fired = true;

    AnalyticsEventPayload payload;
    payload.type = AnalyticsDataEventType::ANALYTICS_PRINT_SEND;
    
    // Build event data from frontend JSON (empty string if field not provided)
    nlohmann::json data;
    data["printer"] = frontend_data.value("printer", "");      // Printer model from frontend
    data["format"] = frontend_data.value("format", "");        // "GCode" or "3MF" from frontend
    data["network"] = frontend_data.value("network", "");      // "Local" or "Global" from frontend
    data["entry"] = frontend_data.value("entry", "");          // "SendSingle" or "SendMulti" from frontend
    
    // Priority: C++ error_code (real upload result) > frontend error_code (fallback)
    if (!error_code.empty()) {
        data["error_code"] = error_code;  // Use C++ error_code
    } else {
        data["error_code"] = frontend_data.value("error_code", "");  // Fallback to frontend
    }
    
    // Convert "0" to "OK" for better readability (unified conversion)
    if (data["error_code"] == "0") {
        data["error_code"] = "OK";
    }
    
    payload.data = data;

    // 原逻辑：发送到谷歌事件平台
    AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
    
    // Send to Creality Cloud (Sensors Analytics) — only on upload success
    if (data["error_code"] == "OK") {
        // Frontend sends "plateIndex" for send_gcode, "printPlateIndex" for send_3mf
        int plate_idx = frontend_data.value("plateIndex", frontend_data.value("printPlateIndex", 0));
        AnalyticsDataUploadManager::getInstance().send_print_send_event(plate_idx);
    }
}

void CxSentToPrinterDialog::fire_print_begin_event(const nlohmann::json& json_data)
{
    AnalyticsEventPayload payload;
    payload.type = AnalyticsDataEventType::ANALYTICS_PRINT_BEGIN;

    // Extract parameters from json_data["data"]
    nlohmann::json data;

    // Get the "data" field first (where actual parameters are located)
    nlohmann::json data_field;
    if (json_data.contains("data") && !json_data["data"].is_null()) {
        if (json_data["data"].is_string()) {
            // If data is a string, parse it
            try {
                data_field = nlohmann::json::parse(json_data["data"].get<std::string>());
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": Failed to parse data string";
            }
        } else {
            // If data is already an object
            data_field = json_data["data"];
        }
    }

    // Extract plate_index from frontend data
    int plate_idx = data_field.value("plate_index", 0);

    // Build event data from frontend JSON (empty string if field not provided)
    data["printer"] = data_field.value("printer", "");           // Printer model from frontend
    data["calibration"] = data_field.value("calibration", "");   // "0" or "1" from frontend
    data["time_lapse"] = data_field.value("time_lapse", "");     // "0" or "1" from frontend
    data["format"] = data_field.value("format", "");             // "GCode" or "3MF" from frontend
    data["network"] = data_field.value("network", "");           // "Local" or "Global" from frontend
    data["filament_device"] = data_field.value("filament_device", ""); // From frontend
    data["entry"] = data_field.value("entry", "");               // Entry point from frontend
    data["error_code"] = data_field.value("error_code", "");     // Error code from frontend

    payload.data = data;

    // 原逻辑：发送到谷歌事件平台
    AnalyticsDataUploadManager::getInstance().triggerUploadTasksWithPayload(payload);
    
}

std::string CxSentToPrinterDialog::get_plate_data_on_show()
{
    m_backup_extruder_colors.clear();

    // Mixed-filament changes may invalidate the cached plate thumbnail after
    // slicing. Rebuild missing thumbnails before filtering plates below;
    // otherwise a printable plate is omitted and the frontend receives
    // "plates": [].
    if (!m_plater->only_gcode_mode())
        m_plater->update_all_plate_thumbnails(false);

    nlohmann::json json_array = nlohmann::json::array();

    std::vector<std::string> filament_presets = wxGetApp().preset_bundle->filament_presets;
    const size_t physical_filament_count = filament_presets.size();

    m_backup_extruder_colors = Slic3r::GUI::wxGetApp().plater()->get_extruder_colors_from_plater_config();
    nlohmann::json colors_json = nlohmann::json::array();
    for (size_t i = 0; i < m_backup_extruder_colors.size() && i < physical_filament_count; ++i) {
        colors_json.push_back(m_backup_extruder_colors[i]);
    }

    std::vector<std::string> filament_types;
    nlohmann::json filament_types_json = nlohmann::json::array();
    nlohmann::json filament_maps_json = nlohmann::json::array();
    std::vector<std::string> filament_maps;
    boost::split(filament_maps, m_mapString, boost::is_any_of(";"));
    for (size_t i = 0; i < filament_maps.size() && i < physical_filament_count; ++i) {
        filament_maps_json.emplace_back(filament_maps[i]);
    }

    for (const auto& preset_name : filament_presets) {
        std::string     filament_type;
        Slic3r::Preset* preset = wxGetApp().preset_bundle->filaments.find_preset(preset_name);
        if (preset) {
            preset->get_filament_type(filament_type);
            filament_types_json.push_back(filament_type);
            filament_types.emplace_back(filament_type);
        }
    }

    for (int i = 0; i < wxGetApp().plater()->get_partplate_list().get_plate_count(); i++) {
        PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(i);
        if(!plate) {
            continue;
        }

        if ( ( plate->is_slice_result_ready_for_print() || m_plater->only_gcode_mode() ) &&  plate->thumbnail_data.is_valid() ) 
        {
            int size;
            unsigned char* imgdata;
            if (!m_plater->only_gcode_mode()) {
                ThumbnailData& thumbnail = plate->thumbnail_data;
                wxImage image(thumbnail.width, thumbnail.height);
                image.InitAlpha();
                for (unsigned int r = 0; r < thumbnail.height; ++r) {
                    unsigned int rr = (thumbnail.height - 1 - r) * thumbnail.width;
                    for (unsigned int c = 0; c < thumbnail.width; ++c) {
                        unsigned char* px = (unsigned char*) thumbnail.pixels.data() + 4 * (rr + c);
                        image.SetRGB((int) c, (int) r, px[0], px[1], px[2]);
                        image.SetAlpha((int) c, (int) r, px[3]);
                    }
                }
                wxImage resized_image = image.Rescale(256, 256, wxIMAGE_QUALITY_HIGH);

                wxMemoryOutputStream mem_stream;
                if (!resized_image.SaveFile(mem_stream, wxBITMAP_TYPE_PNG)) {
                    wxLogError("Failed to save image to memory stream.");
                }
                size = mem_stream.GetSize();
                // wxMemoryBuffer buffer(size);
                imgdata = new unsigned char[size];
                mem_stream.CopyTo(imgdata, size);
            }
            else
            {   // picture from gcode
                ThumbnailData data = m_plater->get_gcode_thumbnail();
                size               = data.pixels.size();
                imgdata            = new unsigned char[size];
                memcpy(imgdata, data.pixels.data(), size);
            }

            std::size_t encoded_size = boost::beast::detail::base64::encoded_size(size);
            std::string img_base64_data(encoded_size, '\0');
            boost::beast::detail::base64::encode(&img_base64_data[0], imgdata, size);

            std::string default_gcode_name = "";

            std::vector<int> plate_extruders = plate->get_used_extruders();

            if (m_plater->only_gcode_mode()) {
                wxString   last_loaded_gcode = m_plater->get_last_loaded_gcode();
                wxFileName fileName(last_loaded_gcode);
                default_gcode_name = std::string(fileName.GetName().ToUTF8().data());
                plate_extruders = m_plater->get_gcode_extruders_in_only_gcode_mode();
            }
            else {
                // {m_pathname=L"Cone_PLA_10m45s.gcode" }
                ModelObjectPtrs plate_objects = plate->get_objects_on_this_plate();
                std::string     obj0_name     = ""; // the first object's name
                if (plate_objects.size() > 0 && nullptr != plate_objects[0]) {
                    obj0_name = plate_objects[0]->name;
                }

                auto                                  plate_print_statistics = plate->get_slice_result()->print_statistics;
                const PrintEstimatedStatistics::Mode& plate_time_mode =
                    plate_print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];

                if (wxGetApp().plater()->has_illegal_filename_characters(obj0_name))
                {
                    replaceIllegalChars(obj0_name);
                }
                
                if (plate_extruders.size() > 0) {
                    const int extruder_index = plate_extruders[0] - 1;
                    const std::string filament_type =
                        extruder_index >= 0 && extruder_index < static_cast<int>(filament_types.size()) ?
                            filament_types[extruder_index] : "PLA";
                    default_gcode_name = obj0_name + "_" + filament_type + "_" +
                                         get_bbl_time_dhms(plate_time_mode.model_time_s());
                } else {
                    default_gcode_name = "plate" + std::to_string(i + 1);
                }
            }

            nlohmann::json json_data;
            json_data["image"]              = "data:image/png;base64," + std::move(img_base64_data);
            json_data["plate_index"]        = plate->get_index();
            json_data["upload_gcode__name"] = default_gcode_name;
            json_data["gcode_size"]         = gcode_file_size_bytes(plate->get_tmp_gcode_path());

            nlohmann::json extruders_json = nlohmann::json::array();
            for (const auto& extruder : plate_extruders) {
                extruders_json.push_back(extruder);
            }
            json_data["plate_extruders"] = extruders_json;

            wxString total_weight_str;
            wxString print_time_str;
            get_gcode_display_info(total_weight_str, print_time_str, plate);
            json_data["total_weight"] = total_weight_str.ToStdString();
            json_data["print_time"] = print_time_str.ToStdString();
            m_is_only_gcode_mode = false;

            nlohmann::json filamentJsonArray = nlohmann::json::array();
            get_filament_length_info(plate_extruders,plate,filamentJsonArray);
            json_data["filament_length"] = filamentJsonArray;

			get_temperature_info(plate_extruders,plate,json_data);     

            get_nozzle_info(plate_extruders, plate, json_data);

            append_generated_filament_mapping(json_data, plate->get_slice_result());

            json_array.push_back(json_data);
        }
    }

    nlohmann::json top_level_json;
    top_level_json["extruder_colors"] = std::move(colors_json);
    top_level_json["filament_types"]    = std::move(filament_types_json);
    top_level_json["filament_maps"]    = std::move(filament_maps_json);
    top_level_json["plates"]          = std::move(json_array);
    top_level_json["is_only_gcode_mode"] = m_is_only_gcode_mode;


    bool is_all_plates = wxGetApp().plater()->get_preview_canvas3D()->is_all_plates_selected();
    int cur_plate_index = m_plater->get_partplate_list().get_curr_plate_index();
    top_level_json["current_plate_index"] = cur_plate_index;
    
    std::string printer_name = Slic3r::GUI::wxGetApp().preset_bundle->printers.get_selected_preset_name();
    Preset&  presetSelect = Slic3r::GUI::wxGetApp().preset_bundle->printers.get_selected_preset();
    ConfigOptionString* printer_model = presetSelect.config.option<ConfigOptionString>("printer_model");
    if (printer_model) {
        top_level_json["printer_model"] = printer_model->value;
    }else{
        top_level_json["printer_model"] = printer_name;
    }

    top_level_json["preset_name"] = printer_name;
    top_level_json["slice_type"]  = m_plater->isSliceAll() ? 2 : 1; // 1 - 切单盘 2 - 切所有盘

    std::string json_str         = top_level_json.dump(-1, ' ', true);

    // create command to send to the webview
    nlohmann::json commandJson;
    commandJson["command"] = "update_plate_data";
    commandJson["data"]    = RemotePrint::Utils::url_encode(json_str);


    std::string commandStr = commandJson.dump(-1, ' ', true);

    return RemotePrint::Utils::url_encode(commandStr);

}

void CxSentToPrinterDialog::update_send_page_content()
{
    if(m_plater->only_gcode_mode())
    {
        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", from_u8(get_onlygcode_plate_data_on_show()));
        run_script(strJS.ToStdString());
    }else{
        wxString strJS = wxString::Format("window.handleStudioCmd('%s');", from_u8(get_plate_data_on_show()));
        run_script(strJS.ToStdString());
    }
}

void CxSentToPrinterDialog::run_script(std::string content)
{
    if (m_browser == nullptr || m_browser->IsBeingDeleted())
        return;

    WebView::RunScript(m_browser, from_u8(content));
}

void CxSentToPrinterDialog::run_script_if_ready(const wxString& script)
{
    if (m_browser == nullptr || m_browser->IsBeingDeleted() || m_browser->IsBusy())
        return;

    run_script(script.ToStdString());
}

void CxSentToPrinterDialog::invalidate_ui_gate()
{
    if (!m_ui_gate)
        return;

    m_ui_gate->accepting_callbacks = false;
    m_ui_gate->dialog = nullptr;
    m_ui_gate.reset();
}
void CxSentToPrinterDialog::reload()
{
    m_browser->Reload();
}
/**
 * Method that retrieves the current state from the web control and updates the
 * GUI the reflect this current state.
 */
void CxSentToPrinterDialog::UpdateState() {
  // SetTitle(m_browser->GetCurrentTitle());

}

void CxSentToPrinterDialog::OnClose(wxCloseEvent& evt)
{
    this->Hide();
}

void CxSentToPrinterDialog::SendAPIKey()
{
    if (m_apikey_sent || m_apikey.IsEmpty())
        return;
    m_apikey_sent   = true;
    wxString script = wxString::Format(R"(
    // Check if window.fetch exists before overriding
    if (window.fetch) {
        const originalFetch = window.fetch;
        window.fetch = function(input, init = {}) {
            init.headers = init.headers || {};
            init.headers['X-API-Key'] = '%s';
            return originalFetch(input, init);
        };
    }
)",
                                       m_apikey);
    m_browser->RemoveAllUserScripts();

    m_browser->AddUserScript(script);
    m_browser->Reload();
}

void CxSentToPrinterDialog::OnError(wxWebViewEvent &evt)
{
    auto e = "unknown error";
    switch (evt.GetInt()) {
      case wxWEBVIEW_NAV_ERR_CONNECTION:
        e = "wxWEBVIEW_NAV_ERR_CONNECTION";
        break;
      case wxWEBVIEW_NAV_ERR_CERTIFICATE:
        e = "wxWEBVIEW_NAV_ERR_CERTIFICATE";
        break;
      case wxWEBVIEW_NAV_ERR_AUTH:
        e = "wxWEBVIEW_NAV_ERR_AUTH";
        break;
      case wxWEBVIEW_NAV_ERR_SECURITY:
        e = "wxWEBVIEW_NAV_ERR_SECURITY";
        break;
      case wxWEBVIEW_NAV_ERR_NOT_FOUND:
        e = "wxWEBVIEW_NAV_ERR_NOT_FOUND";
        break;
      case wxWEBVIEW_NAV_ERR_REQUEST:
        e = "wxWEBVIEW_NAV_ERR_REQUEST";
        break;
      case wxWEBVIEW_NAV_ERR_USER_CANCELLED:
        e = "wxWEBVIEW_NAV_ERR_USER_CANCELLED";
        break;
      case wxWEBVIEW_NAV_ERR_OTHER:
        e = "wxWEBVIEW_NAV_ERR_OTHER";
        break;
      }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": error loading page %1% %2% %3% %4%") %evt.GetURL() %evt.GetTarget() %e %evt.GetString();
}

void CxSentToPrinterDialog::OnLoaded(wxWebViewEvent &evt)
{
    if (evt.GetURL().IsEmpty())
        return;
    SendAPIKey();

    Test::EVENT_SPREAD("sendToPrint_loaded");
}

void CxSentToPrinterDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    
}

double CxSentToPrinterDialog::get_gcode_total_weight()
{
    double total_weight = 0.0;
    GCodeProcessorResult* current_result = m_plater->get_partplate_list().get_current_slice_result();
    if (current_result) {
        auto&  ps         = current_result->print_statistics;
        for (auto volume : ps.total_volumes_per_extruder) {
            size_t extruder_id = volume.first;
            double density = 1.24;
            if(extruder_id<current_result->filament_densities.size())
                density     = current_result->filament_densities.at(extruder_id);
            double weight      = volume.second * density * 0.001;
            total_weight += weight;
        }
    }

    return total_weight;
}

void CxSentToPrinterDialog::get_gcode_display_info(wxString& total_weight_str, wxString& print_time, Slic3r::GUI::PartPlate* plate)
{
    if(!m_plater || !plate) return;

	Slic3r::Print* print = nullptr;
	plate->get_print((Slic3r::PrintBase **)&print, nullptr, nullptr);
    if(!print) return;

    // basic info
    auto       aprint_stats = print->print_statistics();

    if(m_plater->only_gcode_mode())
    {
        GCodeProcessorResult* gcode_process_result = m_plater->get_partplate_list().get_current_slice_result();
        if (gcode_process_result) {
            const auto& mode = gcode_process_result->print_statistics.modes[0];
            print_time = wxString::Format("%s", short_time(get_time_dhms(mode.model_time_s())));
        }
    }
    else {
        if (plate->get_slice_result()) { 
            const auto& mode = plate->get_slice_result()->print_statistics.modes[0];
            print_time = wxString::Format("%s", short_time(get_time_dhms(mode.model_time_s()))); 
        }
    }

    double total_weight = aprint_stats.total_weight;
    if(m_plater->only_gcode_mode())
    {
        total_weight = get_gcode_total_weight();
    }

    char weight[64];
    if (wxGetApp().app_config->get("use_inches") == "1") {
        ::sprintf(weight, "  %.2f oz", total_weight*0.035274);
    }else{
        ::sprintf(weight, "  %.2f g", total_weight);
    }

    total_weight_str = wxString(weight);

}

void CxSentToPrinterDialog::get_filament_length_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate, nlohmann::json& jsonArray)
{
    if(!plate) 
        return;
	Slic3r::Print* print = nullptr;
	plate->get_print((Slic3r::PrintBase **)&print, nullptr, nullptr);
    if(!print) return;

    GCodeProcessorResult* gcode_process_result = plate->get_slice_result();
    if (!gcode_process_result) 
    {
        return ;
    } 
    PrintEstimatedStatistics ps = gcode_process_result->print_statistics;

    for (size_t i = 0; i < plate_extruders.size(); i++) 
    {
        int idx = plate_extruders[i] - 1;
        if (idx < 0) 
            continue;

        std::vector<float> filaments  = gcode_process_result->filament_diameters;
        std::map<size_t, double> total_volumes = ps.total_volumes_per_extruder;
        if (idx >= filaments.size()|| total_volumes.find(idx) == total_volumes.end()) 
        {
            continue;
        }

        double diameter = filaments[idx];
        double totalVolume = total_volumes[idx];
        double s = PI * sqr(0.5 * diameter);

        double length = totalVolume / s;

        json jsonObj;
        jsonObj["length"] = length;
        jsonObj["extruderIndex"] = idx+1;
        jsonArray.push_back(jsonObj);
    }

    return ;
}

void CxSentToPrinterDialog::get_nozzle_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate, nlohmann::json& json_data)
{
    if (!plate)
        return;

    GCodeProcessorResult* gcode_process_result = plate->get_slice_result();
    if (!gcode_process_result)
        return;

    const std::vector<float>& nozzle_diameters          = gcode_process_result->nozzle_diameters;
    const std::vector<float>& filament_nozzle_diameters  = gcode_process_result->filament_nozzle_diameters;
    const std::vector<int>&   filament_map                = gcode_process_result->generated_filament_map;

    // Backward compatibility: only emit the multi-nozzle fields when the machine actually
    // has more than one physical nozzle. Single-nozzle payload stays byte-for-byte identical.
    if (nozzle_diameters.size() <= 1)
        return;

    // Whole-machine nozzle capability list: [{ id: 1-based, diameter }, ...]
    nlohmann::json nozzles_json = nlohmann::json::array();
    for (size_t n = 0; n < nozzle_diameters.size(); ++n) {
        nlohmann::json item;
        item["id"]       = static_cast<int>(n) + 1; // 1-based physical nozzle id
        item["diameter"] = nozzle_diameters[n];
        nozzles_json.push_back(item);
    }
    json_data["nozzles"] = std::move(nozzles_json);

    // Per-filament(extruder) nozzle id and diameter, only for extruders used by this plate.
    nlohmann::json filament_nozzles_json = nlohmann::json::array();
    // Set of physical nozzle ids actually used by this plate.
    std::set<int> plate_nozzle_id_set;
    for (int extruder_id : plate_extruders) {
        const int idx = extruder_id - 1; // filament/extruder index, 0-based
        if (idx < 0)
            continue;

        int nozzle_id = 0; // 1-based physical nozzle
        if (idx < static_cast<int>(filament_map.size()) && filament_map[idx] > 0)
            nozzle_id = filament_map[idx];
        else
            nozzle_id = 1; // legacy fallback: Tn -> nozzle n, default first nozzle

        float diameter = 0.0f;
        if (idx < static_cast<int>(filament_nozzle_diameters.size()))
            diameter = filament_nozzle_diameters[idx];
        else {
            const int nidx = (nozzle_id > 0 && nozzle_id - 1 < static_cast<int>(nozzle_diameters.size())) ? nozzle_id - 1 : 0;
            diameter = nozzle_diameters[nidx];
        }

        nlohmann::json item;
        item["extruderIndex"] = extruder_id;   // 1-based, aligns with plate_extruders / filament_length
        item["nozzleId"]      = nozzle_id;      // 1-based physical nozzle
        item["nozzleDiameter"] = diameter;
        filament_nozzles_json.push_back(item);

        if (nozzle_id > 0)
            plate_nozzle_id_set.insert(nozzle_id);
    }
    json_data["filament_nozzles"] = std::move(filament_nozzles_json);

    // Physical nozzle ids used by this plate.
    nlohmann::json plate_nozzle_ids_json = nlohmann::json::array();
    for (int id : plate_nozzle_id_set)
        plate_nozzle_ids_json.push_back(id);
    json_data["plate_nozzle_ids"] = std::move(plate_nozzle_ids_json);
}

void CxSentToPrinterDialog::get_gcode_temperature_info(Slic3r::GUI::PartPlate* plate,  nlohmann::json& json_data)
{
    if(!plate) 
        return;
	Slic3r::Print* print = nullptr;
	plate->get_print((Slic3r::PrintBase **)&print, nullptr, nullptr);
    if(!print) return;

    GCodeProcessorResult* gcode_process_result = plate->get_slice_result();
    if (!gcode_process_result) 
    {
        return;
    }

    float nozzleDiameter = gcode_process_result->nozzle_diameter;
    int maxBedTemp = gcode_process_result->max_printer_bed_temp;
    int maxNozzleTem = gcode_process_result->max_printer_nozzle_temp;

    json_data["max_nozzle_temperature"] = maxNozzleTem;
    json_data["max_bed_temperature"] = maxBedTemp;
    json_data["nozzle_diameter"] = nozzleDiameter; 

    return ;
}

void CxSentToPrinterDialog::get_temperature_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate,  nlohmann::json& json_data)
{
    if(!plate) 
        return;
	Slic3r::Print* print = nullptr;
	plate->get_print((Slic3r::PrintBase **)&print, nullptr, nullptr);
    if(!print) return;

    const PrintConfig& config = print->config();
    const BedType curr_bed_type = config.curr_bed_type.value;
    append_bed_type(json_data, curr_bed_type);
    const ConfigOptionInts* bed_temp_1st_layer_opt = config.option<ConfigOptionInts>(get_bed_temp_1st_layer_key(curr_bed_type));
    const ConfigOptionInts* bed_temp_other_layer = config.option<ConfigOptionInts>(get_bed_temp_key(curr_bed_type));
    if(!bed_temp_1st_layer_opt || !bed_temp_other_layer)
    {
        return ;
    }

    int maxBedTemFirstLayer = 0;
    for (auto extruderID : plate_extruders) {
        int bedTemp = bed_temp_1st_layer_opt->get_at(extruderID - 1);
        if (bedTemp > maxBedTemFirstLayer)
            maxBedTemFirstLayer = bedTemp;
    }

    int maxBedTemOtherLayer = 0;
    for (auto extruderID : plate_extruders) {
        int bedTemp = bed_temp_other_layer->get_at(extruderID - 1);
        if (bedTemp > maxBedTemOtherLayer)
            maxBedTemOtherLayer = bedTemp;
    }
    int maxBedTemp = maxBedTemFirstLayer > maxBedTemOtherLayer ? maxBedTemFirstLayer : maxBedTemOtherLayer;


    GCodeProcessorResult* gcode_process_result = plate->get_slice_result();
    if (!gcode_process_result) 
    {
        return ;
    } 
    PrintEstimatedStatistics ps = gcode_process_result->print_statistics;

    int maxNozzleTem = 0;
    for (size_t i = 0; i < plate_extruders.size(); i++) 
    {
        int idx = plate_extruders[i] - 1;
        if (idx < 0) 
            continue;

        int nozzleTemFirstLayer = print->config().nozzle_temperature_initial_layer.get_at(idx);
        int nozzleTemp = print->config().nozzle_temperature.get_at(idx);
        nozzleTemFirstLayer = nozzleTemFirstLayer > nozzleTemp ? nozzleTemFirstLayer : nozzleTemp ;
        maxNozzleTem = maxNozzleTem > nozzleTemFirstLayer ? maxNozzleTem : nozzleTemFirstLayer ;
    }
    float nozzleDiameter = gcode_process_result->nozzle_diameter;
    json_data["max_nozzle_temperature"] = maxNozzleTem;
    json_data["max_bed_temperature"] = maxBedTemp;
    json_data["nozzle_diameter"] = nozzleDiameter; 

    return ;
}

std::string CxSentToPrinterDialog::get_user_operation_state_file_path() const
{
    return (fs::path(data_dir()) / "cache" / "send_to_printer" / "user_operation_state.json").make_preferred().string();
}

bool CxSentToPrinterDialog::save_user_operation_state(const nlohmann::json& state_data)
{
    try {
        const auto path = fs::path(get_user_operation_state_file_path());
        const auto dir  = path.parent_path();
        if (!dir.empty() && !fs::exists(dir))
            fs::create_directories(dir);

        boost::nowide::ofstream out(path.string(), std::ios::out | std::ios::trunc);
        if (!out.is_open()) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to open file: " << path.string();
            return false;
        }

        out << state_data.dump(-1, ' ', true);
        return true;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to save state, error=" << e.what();
        return false;
    }
}

nlohmann::json CxSentToPrinterDialog::load_user_operation_state() const
{
    nlohmann::json default_state = {
        {"print_calibration", 1},
        {"customColorList", nlohmann::json::array()}
    };

    try {
        const auto path = fs::path(get_user_operation_state_file_path());
        if (!fs::exists(path))
            return default_state;

        boost::nowide::ifstream in(path.string());
        if (!in.is_open()) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to open file: " << path.string();
            return default_state;
        }

        std::stringstream buffer;
        buffer << in.rdbuf();
        if (buffer.str().empty())
            return default_state;

        auto parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid state file: " << path.string();
            return default_state;
        }

        int print_calibration = 0;
        if (parsed.contains("print_calibration")) {
            try {
                if (parsed["print_calibration"].is_boolean())
                    print_calibration = parsed["print_calibration"].get<bool>() ? 1 : 0;
                else if (parsed["print_calibration"].is_number_integer())
                    print_calibration = parsed["print_calibration"].get<int>();
            } catch (...) {
                print_calibration = 0;
            }
        }

        parsed["print_calibration"] = (print_calibration == 1) ? 1 : 0;

        nlohmann::json custom_color_list = nlohmann::json::array();
        try {
            if (parsed.contains("customColorList") && parsed["customColorList"].is_array()) {
                const auto is_valid_slot_value = [](const nlohmann::json& value) {
                    return value.is_string() || value.is_number_integer() || value.is_number_unsigned();
                };
                for (const auto& item : parsed["customColorList"]) {
                    if (!item.is_object())
                        continue;
                    if (!item.contains("address") || !item["address"].is_string())
                        continue;
                    if (!item.contains("boxType") || !is_valid_slot_value(item["boxType"]))
                        continue;
                    if (!item.contains("boxId") || !is_valid_slot_value(item["boxId"]))
                        continue;
                    if (!item.contains("materialId") || !is_valid_slot_value(item["materialId"]))
                        continue;
                    if (!item.contains("customColor") || !item["customColor"].is_string())
                        continue;

                    const auto address      = item["address"].get<std::string>();
                    const auto custom_color = item["customColor"].get<std::string>();
                    if (address.empty() || custom_color.empty())
                        continue;

                    custom_color_list.push_back({
                        {"address", address},
                        {"boxType", item["boxType"]},
                        {"boxId", item["boxId"]},
                        {"materialId", item["materialId"]},
                        {"customColor", custom_color}
                    });
                }
            }
        } catch (...) {
            custom_color_list = nlohmann::json::array();
        }

        parsed["customColorList"] = custom_color_list;
        return parsed;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to load state, error=" << e.what();
        return default_state;
    }
}

void CxSentToPrinterDialog::handle_save_user_operation_state(const nlohmann::json& json_data)
{
    const nlohmann::json payload = json_data.contains("data") ? json_data["data"] : json_data;

    int print_calibration = 0;
    try {
        if (payload.is_object() && payload.contains("print_calibration")) {
            if (payload["print_calibration"].is_boolean())
                print_calibration = payload["print_calibration"].get<bool>() ? 1 : 0;
            else if (payload["print_calibration"].is_number_integer())
                print_calibration = payload["print_calibration"].get<int>();
        } else if (payload.is_number_integer()) {
            print_calibration = payload.get<int>();
        }
    } catch (...) {
        print_calibration = 0;
    }

    nlohmann::json state_data = load_user_operation_state();
    if (!state_data.is_object())
        state_data = nlohmann::json::object();
    state_data["print_calibration"] = (print_calibration == 1) ? 1 : 0;

    const bool ok = save_user_operation_state(state_data);

    nlohmann::json commandJson;
    commandJson["command"] = "save_user_operation_state";
    commandJson["data"]    = {
        {"success", ok},
        {"print_calibration", state_data["print_calibration"]}
    };

    wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
    run_script(strJS.ToStdString());
}

void CxSentToPrinterDialog::handle_request_user_operation_state(const nlohmann::json& json_data)
{
    (void)json_data;

    nlohmann::json commandJson;
    commandJson["command"] = "request_user_operation_state";
    commandJson["data"]    = load_user_operation_state();

    wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
    run_script(strJS.ToStdString());
}

bool CxSentToPrinterDialog::LoadFile(std::string jPath, std::string &sContent)
{
    try {
        boost::nowide::ifstream t(jPath);
        std::stringstream buffer;
        buffer << t.rdbuf();
        sContent=buffer.str();
        BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << boost::format(", load %1% into buffer")% jPath;
    }
    catch (std::exception &e)
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ",  got exception: "<<e.what();
        return false;
    }

    return true;
}

int CxSentToPrinterDialog::load_machine_preset_data()
{
    boost::filesystem::path vendor_dir = (boost::filesystem::path(Slic3r::data_dir()) / PRESET_SYSTEM_DIR ).make_preferred();
    if (boost::filesystem::exists((vendor_dir /"Creality"/"machineList").replace_extension(".json")))
    {
        std::string vendor_preset_path = vendor_dir.string() + "/Creality/machineList.json";
        boost::filesystem::path file_path(vendor_preset_path);

        boost::filesystem::path vendor_dir = boost::filesystem::absolute(file_path.parent_path() / "machineList").make_preferred();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(",  vendor path %1%.") % vendor_dir.string();
        try{
            std::string contents;
            LoadFile(vendor_preset_path, contents);
            json jLocal = json::parse(contents);
            json pmodels = jLocal["printerList"];

            nlohmann::json commandJson;
            commandJson["command"] = "get_machine_list";
            commandJson["data"]    = pmodels;
            wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
            run_script(strJS.ToStdString());
        }catch (nlohmann::detail::parse_error &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << vendor_preset_path
                                     << " got a nlohmann::detail::parse_error, reason = " << err.what();
            return -1;
        } catch (std::exception &e) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << vendor_preset_path << " got exception: " << e.what();
            return -1;
        }
    }else{
        auto printer_list_file = fs::path(data_dir()).append("system").append("Creality").append("machineList.json").string();
        std::string base_url   = get_cloud_api_url();
        auto preupload_profile_url = "/api/cxy/v2/slice/profile/official/printerList";
        Http::set_extra_headers(Slic3r::GUI::wxGetApp().get_extra_header());
                            Http http = Http::post(base_url + preupload_profile_url);
                            json        j;
                            j["engineVersion"]  = "3.0.0";
                            boost::uuids::uuid uuid = boost::uuids::random_generator()();
                                http.header("Content-Type", "application/json")
                                    .header("__CXY_REQUESTID_", to_string(uuid))
                                    .set_post_body(j.dump())
                                    .on_complete([&](std::string body, unsigned status) {
                                        if(status!=200){
                                            return -1;
                                        }
                                        try{
                                            json j = json::parse(body);
                                            json printer_list = j["result"];
                                            json list = printer_list["printerList"];

                                            nlohmann::json commandJson;
                                            commandJson["command"] = "get_machine_list";
                                            commandJson["data"] =  list;
                                            wxString strJS = wxString::Format("window.handleStudioCmd('%s');", RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true)));
                                            run_script(strJS.ToStdString());

                                            if(list.empty()){
                                                return -1;
                                            }

                                            auto out_printer_list_file = fs::path(data_dir()).append("system")
                                                                            .append("Creality")
                                                                            .append("machineList.json")
                                                                            .string();
                                            boost::nowide::ofstream c;
                                            c.open(out_printer_list_file, std::ios::out | std::ios::trunc);
                                            c << std::setw(4) << printer_list << std::endl;
                                            
                                        }catch(...){
                                            return -1;
                                        }
                                        return 0;
                                    }).perform_sync();
    }

    return 0;
}

} // namespace GUI
} // namespace Slic3r
