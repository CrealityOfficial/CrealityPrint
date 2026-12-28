#include <cstdint>
#include <memory>
#include "wx/artprov.h"
#include "wx/cmdline.h"
#include "wx/notifmsg.h"
#include "wx/settings.h"
#include <wx/webview.h>
#include <wx/string.h>

#if wxUSE_WEBVIEW_EDGE
#include "wx/msw/webview_edge.h"
#endif

#include "wx/webviewarchivehandler.h"
#include "wx/webviewfshandler.h"
#include "wx/numdlg.h"
#include "wx/infobar.h"
#include "wx/filesys.h"
#include "wx/fs_arc.h"
#include "wx/fs_mem.h"
#include "wx/stdpaths.h"
#include <wx/panel.h>
#include <wx/tbarbase.h>
#include "wx/textctrl.h"
#include <wx/timer.h>
#include "nlohmann/json_fwd.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"

namespace Slic3r {
namespace GUI {

struct SendToPrinterUiGate;

class Plater;
class PartPlate;

class CxSentToPrinterDialog : public DPIWebDialog
{
public:
    enum SendType
    {
        Single = 1, // send single plate
        Multi = 2   // send multiple plates
    };
    CxSentToPrinterDialog(Plater* plater = nullptr,SendType type = Single,std::string mapString="");
    ~CxSentToPrinterDialog();

    void load_url(const wxString& url, const wxString& apikey = "");
    void UpdateState();
    void OnClose(wxCloseEvent& evt);
    void OnError(wxWebViewEvent& evt);
    void OnLoaded(wxWebViewEvent& evt);
    void reload();
    void OnScriptMessage(wxWebViewEvent& evt);
    void ExecuteScriptCommand(const std::string& commandInfo, bool async = false);
    void RegisterHandler(const std::string& command, std::function<void(const nlohmann::json&)> handler);
    void UnregisterHandler(const std::string& command);

    virtual bool Show(bool show = true) wxOVERRIDE;

    bool get_show_status() { return m_show_status; }
    bool send_was_canceled() const { return m_send_was_canceled; }

    void on_dpi_changed(const wxRect& suggested_rect) override;
    void update_plate_preview_img_on_send_page();

    int load_machine_preset_data();

    void run_script(std::string content);

private:
    void bind_events();
    void clear_cloud_device_refresh_target();
    void SendAPIKey();
    std::string get_plate_data_on_show();
    std::string get_onlygcode_plate_data_on_show();
    std::string get_updated_plate_preview_img(int plateIndex);
    void update_send_page_content();
    void invalidate_ui_gate();
    void run_script_if_ready(const wxString& script);
    void close_after_upload_stopped(bool invalidate_cancelled_generation = false);
    bool LoadFile(std::string jPath, std::string & sContent);
    void handle_register_complete(const nlohmann::json& json_data);
    void handle_send_gcode(const nlohmann::json& json_data);
    void handle_send_3mf(const nlohmann::json& json_data);
    void handle_cancel_send(const nlohmann::json& json_data);
    void handle_start_heartbeat_cmd(const nlohmann::json& json_data);
    void handle_stop_heartbeat_cmd(const nlohmann::json& json_data);
    void handle_set_video_elapse_cmd(const nlohmann::json& json_data);
    std::string build_match_color_cmd_info(int plateIndex, const std::string& ipAddress);
    void handle_request_color_match_info(const nlohmann::json& json_data);
    void handle_receive_color_match_info(const nlohmann::json& json_data);
    void handle_send_start_print_cmd(const nlohmann::json& json_data);
    void handle_request_update_plate_thumbnail(const nlohmann::json& json_data);
    void handle_get_webrtc_local_param(const nlohmann::json& json_data);
    double get_gcode_total_weight();
    void get_gcode_display_info(wxString& total_weight_str, wxString& print_time, Slic3r::GUI::PartPlate* plate);
    void get_filament_length_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate, nlohmann::json& jsonArray);
    void get_temperature_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate,  nlohmann::json& json_data);
    void get_gcode_temperature_info(Slic3r::GUI::PartPlate* plate,  nlohmann::json& json_data);
    // Creality multi-nozzle: append per-plate nozzle grouping fields (physical nozzle diameters,
    // per-filament nozzle id/diameter). No-op / single-nozzle stays byte-for-byte compatible.
    void get_nozzle_info(std::vector<int> plate_extruders, Slic3r::GUI::PartPlate* plate, nlohmann::json& json_data);
    void notify_update_plate_thumbnail_data(const nlohmann::json& json_data);
    void post_notify_event(const std::vector<int>& plate_extruders, const std::vector<std::string>& extruder_match_colors, bool bUpdateSelf=true);
    void restore_extruder_colors();
    void OnCloseWindow(wxCloseEvent& event);
    void handle_set_error_cmd(const nlohmann::json& json_data);
    void handle_save_user_operation_state(const nlohmann::json& json_data);
    void handle_request_user_operation_state(const nlohmann::json& json_data);
    std::string get_user_operation_state_file_path() const;
    bool save_user_operation_state(const nlohmann::json& state_data);
    nlohmann::json load_user_operation_state() const;
    void replaceIllegalChars(std::string& str);
    void check_upload_analytics_data(const std::string& device_ip);
    void fire_print_send_event(const nlohmann::json& frontend_data, const std::string& error_code);
    void fire_print_begin_event(const nlohmann::json& json_data);

    wxWebView* m_browser;
    long       m_zoomFactor;
    wxString   m_apikey;
    bool       m_apikey_sent;
    wxColour   m_colour_def_color{ wxColour(0, 255, 0) };

    bool m_show_status = false;
    Plater*	 m_plater{ nullptr };
    int      m_request_color_match_plateIndex {0};
    SendType m_sendtype {Single}; // 1: single, 2: multi
    bool     m_is_first_show {true};
    wxString m_uploadingIp = wxEmptyString;
    std::string m_upload_task_id;
    std::string m_last_send_format;  // "GCode" or "3MF", stored when upload starts
    bool m_print_send_fired = false; // prevents duplicate print_send event firing
    // when open this SendToPrinterDialog, backup the extruder colors, then restore them when dialog closed
    std::vector<std::string> m_backup_extruder_colors;

    std::unordered_map<std::string, std::function<void(const nlohmann::json&)>> m_commandHandlers;
    std::string m_mapString;
    std::shared_ptr<SendToPrinterUiGate> m_ui_gate;
    bool m_close_pending = false;
    bool m_close_allowed = false;
    bool m_is_only_gcode_mode = false;
    bool m_send_was_canceled = false;
};

} // namespace GUI
} // namespace Slic3r
