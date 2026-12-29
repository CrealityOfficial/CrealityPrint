#ifndef slic3r_GUI_App_hpp_
#define slic3r_GUI_App_hpp_

#include <wx/app.h>
#include "Widgets/DialogWindow.hpp"
#include <wx/colour.h>
#include <wx/font.h>
#include <wx/string.h>
#include <wx/snglinst.h>
#include <wx/msgdlg.h>
#include <wx/fswatcher.h>
#include <wx/filename.h>

#include <map>
#include <memory>
#include <functional>
#include <string>
#include <atomic>
#include <thread>
//#include "ImGuiWrapper.hpp"
#include "ConfigWizard.hpp"
#include "OpenGLManager.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
//#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/UserNotification.hpp"
// #include "slic3r/Utils/NetworkAgent.hpp"
// #include "slic3r/GUI/WebViewDialog.hpp"--
// #include "slic3r/GUI/WebUserLoginDialog.hpp"--
#include "slic3r/GUI/BindDialog.hpp"
// #include "slic3r/GUI/HMS.hpp"
 #include "slic3r/GUI/Jobs/UpgradeNetworkJob.hpp"
#include "slic3r/GUI/HttpServer.hpp"
#include "../Utils/PrintHost.hpp"
#include "slic3r/GUI/GLEnums.hpp"
#include "UITour.hpp"
#include <mutex>
#include <stack>
#include "ModelDownloader.h"
#if AUTO_CONVERT_3MF
#include "AutoConvert3mfMgr.hpp"
#endif

//#define BBL_HAS_FIRST_PAGE          1
#define STUDIO_INACTIVE_TIMEOUT     15*60*1000
#define LOG_FILES_MAX_NUM           30
#define TIMEOUT_CONNECT             15
#define TIMEOUT_RESPONSE            15

#define BE_UNACTED_ON               0x00200001
#define SHOW_BACKGROUND_BITMAP_PIXEL_THRESHOLD 80
#ifndef _MSW_DARK_MODE
    #define _MSW_DARK_MODE            1
#endif // _MSW_DARK_MODE

class wxMenuItem;
class wxMenuBar;
class wxTopLevelWindow;
class wxDataViewCtrl;
class wxBookCtrlBase;
// BBS
class Notebook;
struct wxLanguageInfo;


namespace Slic3r {

class AppConfig;
class PresetBundle;
class PresetUpdater;
class ModelObject;
class Model;
class UserManager;
class DeviceManager;
class NetworkAgent;
class TaskManager;

namespace GUI{

class WebViewPanel;
class ZUserLogin;
class UpgradeNetworkJob;
class ImGuiWrapper;
class RemovableDriveManager;
class OtherInstanceMessageHandler;
enum class WakeupSource;
class MainFrame;
class Sidebar;
class ObjectSettings;
class ObjectList;
class ObjectLayers;
class Plater;
class ParamsPanel;
class NotificationManager;
class Downloader;
struct GUI_InitParams;
class ParamsDialog;
class PrinterDialog;
class HMSQuery;
class ModelMallDialog;
class PingCodeBindDialog;
class PrinterPresetConfig;
class UITour;
class LoginDialog;
class SatisfactionSurveyManager;

// Forward declaration
struct PackageInfo;

enum FileType
{
    FT_STEP,
    FT_STL,
    FT_OBJ,
    FT_AMF,
    FT_3MF,
    FT_GCODE,
    FT_GCODE_3MF,
    FT_MODEL,
    FT_ZIP,
    FT_PROJECT,
    FT_GALLERY,

    FT_INI,
    FT_SVG,

    FT_TEX,

    FT_SL1,

    FT_CXPROJECT,

    FT_ONLY_GCODE,
    FT_MESH_FILE,
    FT_CAD_FILE,
    FT_VIDEO,

    FT_SIZE,
};

extern wxString file_wildcards(FileType file_type, const std::string &custom_extension = std::string{});

enum ConfigMenuIDs {
    //ConfigMenuWizard,
    //ConfigMenuSnapshots,
    //ConfigMenuTakeSnapshot,
    //ConfigMenuUpdate,
    //ConfigMenuDesktopIntegration,
    ConfigMenuPreferences,
    ConfigMenuPrinter,
    //ConfigMenuModeSimple,
    //ConfigMenuModeAdvanced,
    //ConfigMenuLanguage,
    //ConfigMenuFlashFirmware,
    ConfigMenuCnt,
};

enum CameraMenuIDs {
    wxID_CAMERA_PERSPECTIVE,
    wxID_CAMERA_ORTHOGONAL,
    wxID_CAMERA_COUNT,
};


class Tab;
class ConfigWizard;
class GizmoObjectManipulation;

static wxString dots("...", wxConvUTF8);

// Does our wxWidgets version support markup?
#if wxUSE_MARKUP && wxCHECK_VERSION(3, 1, 1)
    #define SUPPORTS_MARKUP
#endif


#define  VERSION_LEN    4
class VersionInfo
{
public:
    std::string version_str;
    std::string version_name;
    std::string description;
    std::string url;
    bool        force_upgrade{ false };
    int      ver_items[VERSION_LEN];  // AA.BB.CC.DD
    VersionInfo();
    void parse_version_str(std::string str);
    static std::string convert_full_version(std::string short_version);
    static std::string convert_short_version(std::string full_version);
    static std::string get_full_version() {
        return convert_full_version(SLIC3R_VERSION);
    }

    /* return > 0, need update */
    int compare(std::string ver_str);
};

struct UserInfo
{
    bool bLogin=false;
    std::string token;
    std::string nickName;
    std::string avatar;
    std::string userId;
};
struct Customize_Config
{
    std::string cur_language = "";
};
class GUI_App : public wxApp
{
public:

    //BBS: remove GCodeViewer as seperate APP logic
    enum class EAppMode : unsigned char
    {
        Editor,
        GCodeViewer
    };

#if AUTO_CONVERT_3MF
    AutoConvert3mfMgr auto_convert_3mf_mgr;
#endif

private:
    bool            m_initialized { false };
    bool            m_post_initialized { false };
    bool            m_app_conf_exists{ false };
    EAppMode        m_app_mode{ EAppMode::Editor };
    bool            m_is_recreating_gui{ false };
#ifdef __linux__
    bool            m_opengl_initialized{ false };
#endif

    Customize_Config m_customize_config;
//#ifdef _WIN32
    wxColour        m_color_label_modified;
    wxColour        m_color_label_sys;
    wxColour        m_color_label_default;
    wxColour        m_color_window_default;
    wxColour        m_color_highlight_label_default;
    wxColour        m_color_hovered_btn_label;
    wxColour        m_color_default_btn_label;
    wxColour        m_color_highlight_default;
    wxColour        m_color_selected_btn_bg;
    bool            m_force_colors_update { false };
//#endif

public:
    std::chrono::steady_clock::time_point m_perf_slice_start_time;
    // 供 LoginDialog 异步回调校验对话框实例是否仍有效
    LoginDialog* get_login_dialog() const { return m_login_dialog; }
private:

    wxFont		    m_small_font;
    wxFont		    m_bold_font;
	wxFont			m_normal_font;
	wxFont			m_code_font;
    wxFont		    m_link_font;

    int             m_em_unit; // width of a "m"-symbol in pixels for current system font
                               // Note: for 100% Scale m_em_unit = 10 -> it's a good enough coefficient for a size setting of controls

    std::unique_ptr<wxLocale> 	  m_wxLocale;
    // System language, from locales, owned by wxWidgets.
    const wxLanguageInfo		 *m_language_info_system = nullptr;
    // Best translation language, provided by Windows or OSX, owned by wxWidgets.
    const wxLanguageInfo		 *m_language_info_best   = nullptr;

    OpenGLManager m_opengl_mgr;
    std::unique_ptr<RemovableDriveManager> m_removable_drive_manager;

    std::unique_ptr<ImGuiWrapper> m_imgui;
    std::unique_ptr<PrintHostJobQueue> m_printhost_job_queue;
	std::unique_ptr <OtherInstanceMessageHandler> m_other_instance_message_handler;
    std::unique_ptr <wxSingleInstanceChecker> m_single_instance_checker;
    std::string m_instance_hash_string;
	    size_t m_instance_hash_int;

    std::unique_ptr<Downloader> m_downloader;
    std::map<std::string, std::unique_ptr<ModelDownloader>> model_downloaders_;
    std::unique_ptr<SatisfactionSurveyManager> m_satisfaction_survey_manager;
    std::atomic<bool> m_startup_update_check_running {false};

    //BBS
    bool m_is_closing {false};
    bool m_profile_reload_pending {false};
    bool m_profile_reload_requires_project {false};
    bool m_native_profile_update_running {false};
    std::thread m_native_profile_update_thread;
    // Deferred restore-project: set true at startup when a pending hot-update is
    // waiting so that the "Update Ready" dialog appears before the "Restore
    // unsaved project?" prompt.
    bool m_restore_project_deferred {false};
    Slic3r::DeviceManager* m_device_manager { nullptr };
    Slic3r::UserManager* m_user_manager { nullptr };
    Slic3r::TaskManager* m_task_manager { nullptr };
    NetworkAgent* m_agent { nullptr };
    UserInfo m_user;
    std::vector<std::string> need_delete_presets;   // store setting ids of preset
    std::vector<bool> m_create_preset_blocked { false, false, false, false, false, false }; // excceed limit
    bool m_networking_compatible { false };
    bool m_networking_need_update { false };
    bool m_networking_cancel_update { false };
    std::shared_ptr<UpgradeNetworkJob> m_upgrade_network_job;
    std::list<std::string> m_cloud_download_model;


    // login widget
    ZUserLogin*     login_dlg { nullptr };
    LoginDialog*    m_login_dialog { nullptr };
    std::function<void()> m_login_success_action;
    unsigned int m_login_action_generation = 0;
    bool m_login_session_expired = false;
    void mark_login_session_expired();
    void complete_login_action(bool success);

    VersionInfo version_info;
    VersionInfo privacy_version_info;
    static std::string version_display;
    HMSQuery    *hms_query { nullptr };

    boost::thread    m_sync_update_thread;
    std::shared_ptr<int> m_user_sync_token;
    bool             m_is_dark_mode{ false };
    bool             m_is_easy_mode{ false };
    bool             m_adding_script_handler { false };
    bool             m_webview_runtime_repair_prompted { false };
    bool             m_side_popup_status{false};
    bool             m_show_http_errpr_msgdlg{false};
    wxString         m_info_dialog_content;
    HttpServer       m_http_server {LOCALHOST_PORT};
    bool             m_show_gcode_window{true};
    boost::thread    m_check_network_thread;

    std::string             m_openlink_url = "";

    //when software is launched for the first time (when "AppData\Roaming\Creality" directory first created)
    bool             m_app_first_launch{false};

    bool            m_app_launch_initialized { false };
    bool            m_cold_wakeup_reported { false };
    std::vector<WakeupSource> m_pending_wakeups;
    void            track_software_wakeup(WakeupSource source);

    //app startup start time
    std::chrono::steady_clock::time_point m_app_start_time;

    //app startup end time
    std::chrono::steady_clock::time_point m_app_end_time;

    //app close time
    std::chrono::steady_clock::time_point m_app_close_time;

    void            schedule_software_launch_analytics();

  public:
      //try again when subscription fails
    void            on_start_subscribe_again(std::string dev_id);
    void            openDevelopMode(bool open);
    // Turns the developer mode of the Preferences shortcut on or off for this session.
    void            set_factory_mode(bool enable);
    void            initDevelopParams();
    bool            isAlpha();
    bool            isDevelopParams(const std::string key);
	std::string     getDevelopParamsType(const std::string key);
    static std::string strip_extruder_index_suffix(const std::string& key);
    const std::map<std::string, std::string> getUserKeys();
    void            check_filaments_in_blacklist(std::string tag_supplier, std::string tag_material, bool& in_blacklist, std::string& action, std::string& info);
    std::string     get_local_models_path();
    bool            OnInit() override;
    void ProcessPendingEvents() override;
    bool ProcessIdle() override;
#if wxUSE_EXCEPTIONS
    void CallEventHandler(wxEvtHandler* handler, wxEventFunctor& functor,
                          wxEvent& event) const override;
#endif
    int             OnExit() override;
    void            init_user_profile();
    void            track_event(const std::string& event, const std::string& data);
    void            track_usage_event(const std::string& event, nlohmann::json fields = {});
    void            queue_software_wakeup(WakeupSource source);
    void            OnUnhandledException()  override;
    bool            initialized() const { return m_initialized; }
    inline bool     is_enable_multi_machine() { return this->app_config&& this->app_config->get("enable_multi_machine") == "true"; }
    int             get_server_port() { return m_http_server.get_port(); }
    bool            is_privacy_checked() { return m_privacy_checked;}
    bool            m_privacy_checked { false }; // true if user has accepted the privacy policy
    HttpServer*     get_server() { return &m_http_server;}
    std::map<std::string, bool> test_url_state;
    void            reinit_downloader();

    // Update packages for hot update (public for access from ReleaseNote)
    std::vector<PackageInfo> m_update_packages;
    std::string m_update_version;
    std::string m_update_base_package_name;
    std::string m_update_file_url;
    // Hotfix update: same major.minor.patch, only the 4th field differs. Requires the
    // updater to force-install the full package for a same-3-part version.
    bool m_update_force_full = false;

    //BBS: remove GCodeViewer as seperate APP logic
    explicit GUI_App(bool enable_test = false);
    //explicit GUI_App(EAppMode mode = EAppMode::Editor);
    ~GUI_App() override;

    void show_message_box(std::string msg) { show_dialog_message(msg); }
    // Warn before a mesh-rebuilding operation transfers painted surface data
    // approximately. Returns true only when the user chooses to continue.
    bool confirm_mesh_paint_warning();
    EAppMode get_app_mode() const { return m_app_mode; }
    Slic3r::DeviceManager* getDeviceManager() { return m_device_manager; }
    Slic3r::TaskManager*   getTaskManager() { return m_task_manager; }
    HMSQuery* get_hms_query() { return hms_query; }
    NetworkAgent* getAgent() { return m_agent; }
    bool is_editor() const { return m_app_mode == EAppMode::Editor; }
    bool is_gcode_viewer() const { return m_app_mode == EAppMode::GCodeViewer; }
    bool is_recreating_gui() const { return m_is_recreating_gui; }
    bool can_recreate_gui() const;
    SatisfactionSurveyManager* satisfaction_survey_manager() const { return m_satisfaction_survey_manager.get(); }
    bool can_show_satisfaction_survey() const;
    std::string logo_name() const { return is_editor() ? "CrealityPrint" : "CrealityPrint-gcodeviewer"; }

    void set_cloud_model_download(const std::string& data) { m_cloud_download_model.push_back(data); }
    std::list<std::string> get_cloud_model_download() { return m_cloud_download_model; }
    void clear_cloud_model_download() { m_cloud_download_model.clear(); }
    int         get_3mf_download_progress(const std::string& user_id, const std::string& file_id);
    std::string get_3mf_download_path(const std::string& user_id, const std::string& file_id);
    void        cancel_3mf_download(const std::string& user_id, const std::string& file_id);
    bool                   getExtraHeader(std::map<std::string, std::string>& mapHeader);
    
    // SoftFever
    bool show_gcode_window() const { return m_show_gcode_window; }
    void toggle_show_gcode_window();

    bool show_3d_navigator() const { return app_config->get_bool("show_3d_navigator"); }
    void toggle_show_3d_navigator() const { app_config->set_bool("show_3d_navigator", !show_3d_navigator()); }

    wxString get_inf_dialog_contect () {return m_info_dialog_content;};

    bool send_app_message(const std::string& msg,bool bforce = false);
    void reload_homepage();
    void reload_region_sensitive_views();
    //mouse_scheme
    void on_interinstance_message(const std::string& msg);

    std::vector<std::string> split_str(std::string src, std::string separator);
    // To be called after the GUI is fully built up.
    // Process command line parameters cached in this->init_params,
    // load configs, STLs etc.
    void            post_init();
    void            shutdown();
    // If formatted for github, plaintext with OpenGL extensions enclosed into <details>.
    // Otherwise HTML formatted for the system info dialog.
    static std::string get_gl_info(bool for_github);
    wxGLContext*    init_glcontext(wxGLCanvas& canvas);
    bool            init_opengl();

    void            init_download_path();
    std::string     resolve_download_path() const;
    void            post_openlink_cmd(std::string link);  //CP
    void            post_login_status_cmd(bool isSuccess, UserInfo user); // cp login status
    void            swith_community_sub_page(const std::string& pageName);
    void            switch_to_tab(const std::string& tabName);
#if wxUSE_WEBVIEW_EDGE
    void            init_webview_runtime();
    void            reinstall_webview_runtime();
    bool            mark_webview_runtime_repair_prompted();
#endif
    static unsigned get_colour_approx_luma(const wxColour& colour);
    static bool     dark_mode();
    static bool     easy_mode();
    const wxColour  get_label_default_clr_system();
    const wxColour  get_label_default_clr_modified();
    void            init_label_colours();
    void            update_label_colours_from_appconfig();
    void            update_publish_status();
    bool            has_model_mall();
    void            update_label_colours();
    // update color mode for window
    void            UpdateDarkUI(wxWindow *window, bool highlited = false, bool just_font = false);
    void            UpdateDarkUIWin(wxWindow* win);
    void            Update_dark_mode_flag();
    void            Update_easy_mode_flag();
    // update color mode for whole dialog including all children
    void            UpdateDlgDarkUI(wxDialog* dlg);
    void            UpdateFrameDarkUI(wxFrame* dlg);
    // update color mode for DataViewControl
    void            UpdateDVCDarkUI(wxDataViewCtrl* dvc, bool highlited = false);
    // update color mode for panel including all static texts controls
    void            UpdateAllStaticTextDarkUI(wxWindow* parent);
    void            init_fonts();
	void            update_fonts(const MainFrame *main_frame = nullptr);
    void            set_label_clr_modified(const wxColour& clr);
    void            set_label_clr_sys(const wxColour& clr);
    //update side popup status
    bool            get_side_menu_popup_status();
    void            set_side_menu_popup_status(bool status);
    void            link_to_network_check();

    void webGetDevicesInfo(json& result);
        

    const wxColour& get_label_clr_modified(){ return m_color_label_modified; }
    const wxColour& get_label_clr_sys()     { return m_color_label_sys; }
    const wxColour& get_label_clr_default() { return m_color_label_default; }
    const wxColour& get_window_default_clr(){ return m_color_window_default; }

    // BBS
//#ifdef _WIN32
    const wxColour& get_label_highlight_clr()   { return m_color_highlight_label_default; }
    const wxColour& get_highlight_default_clr() { return m_color_highlight_default; }
    const wxColour& get_color_hovered_btn_label() { return m_color_hovered_btn_label; }
    const wxColour& get_color_selected_btn_bg() { return m_color_selected_btn_bg; }
    void            force_colors_update();
#ifdef _MSW_DARK_MODE
    void            force_menu_update();
#endif //_MSW_DARK_MODE
//#endif

    const wxFont&   small_font()            { return m_small_font; }
    const wxFont&   bold_font()             { return m_bold_font; }
    const wxFont&   normal_font()           { return m_normal_font; }
    const wxFont&   code_font()             { return m_code_font; }
    const wxFont&   link_font()             { return m_link_font; }
    int             em_unit() const         { return m_em_unit; }
    bool            tabs_as_menu() const;
    wxSize          get_min_size() const;
    wxSize          get_min_size_ex(wxWindow* display_win) const;
    float           toolbar_icon_scale(const bool is_limited = false) const;
    void            set_auto_toolbar_icon_scale(float scale) const;
    void            check_printer_presets();

    void            recreate_GUI(const wxString& message);
    void            system_info();
    void            keyboard_shortcuts();
    // Creality:in purpose of skipping confirmation about unsaved preset when loading project
    bool            discard_all_current_preset_changes();
    void            load_project(wxWindow *parent, wxString& input_file) const;
    void            import_model(wxWindow *parent, wxArrayString& input_files, bool Category_or_not = false) const;
    void            import_zip(wxWindow* parent, wxString& input_file) const;
    void            load_gcode(wxWindow* parent, wxString& input_file) const;

    wxString transition_tridid(int trid_id);
    void            ShowUserGuide();
    void            ShowDownNetPluginDlg();
    void            ShowUserLogin(bool show = true,const wxString& loginUrl ="");
    void            ShowOnlyFilament();
    //BBS
    void            request_login(bool show_user_info = false, std::function<void()> on_success = {});
    bool            check_login();
    void            get_login_info();
    bool            is_user_login();
    
    //CX
    bool            is_login();
    bool            login_session_expired() const { return m_login_session_expired; }
    const UserInfo& get_user();

    void            request_user_login(int online_login = 0);
    void            request_user_handle(int online_login = 0);
    void            request_user_logout();
    int             request_user_unbind(std::string dev_id);
    std::string     handle_web_request(std::string cmd);
    void            handle_script_message(std::string msg);
    void            request_model_download(wxString url);
    void            download_project(std::string project_id);
    void            request_project_download(std::string project_id);
    void            request_open_project(std::string project_id);
    void            request_remove_project(std::string project_id);

    void            handle_http_error(unsigned int status, std::string body);
    void            on_http_error(wxCommandEvent &evt);
    void            on_set_selected_machine(wxCommandEvent& evt);
    void            on_update_machine_list(wxCommandEvent& evt);
    void            on_user_login(wxCommandEvent &evt);
    void            on_user_login_handle(wxCommandEvent& evt);
    void            enable_user_preset_folder(bool enable);

    // BBS
    bool            is_studio_active();
    void            reset_to_active();
    //Processing message events and user UI events in the main thread can be used in for code, but it is necessary to primarily determine whether to exit.
    void            process_msg_loop();
    //
    bool            m_studio_active = true;
    std::chrono::system_clock::time_point  last_active_point;

    void            check_update(bool show_tips, int by_user);
    void            check_new_version(bool show_tips = false, int by_user = 0);
    void            trigger_deferred_restore_project();
    void            check_new_version_sf(bool show_tips = false, int by_user = 0);
    void            check_new_version_cx(bool show_tips = false, int by_user = 0);
    void            check_new_version_cx_updated(bool show_tips = false, int by_user = 0);
    void            check_new_version_local(bool show_tips = false, int by_user = 0);
    void            process_update_packages(const std::vector<PackageInfo>& updater_packages, 
                                           const std::string& version, 
                                           const std::string& base_package_name,
                                           const std::string& manual_url = std::string(),
                                           bool show_tips = false, 
                                           int by_user = 0);
    void            request_new_version(int by_user);
    void            enter_force_upgrade();
    void            set_skip_version(bool skip = true);
    void            no_new_version();
    static std::string format_display_version();
    std::string     format_IP(const std::string& ip);
    void            show_dialog(wxString msg);
    void            push_notification(wxString msg, wxString title = wxEmptyString, UserNotificationStyle style = UserNotificationStyle::UNS_NORMAL);
    void reload_settings(int                query_type,
                         const std::string& url,
                         const std::string& version,
                         long long          update_time,
                         const std::string& file_type,
                         const std::string& setting_id,
                         int                total_count);

    void send_user_presets();
    void            remove_user_presets();
    void            sync_preset(Preset* preset);
    void            start_sync_user_preset(bool with_progress_dlg = false);
    void            save_user_default_filaments(AppConfig *new_app_config);
    bool            wait_cloud_token();
    void            stop_sync_user_preset();
    void            start_http_server();
    void            stop_http_server();
    void            switch_staff_pick(bool on);

    void            on_show_check_privacy_dlg(int online_login = 0);
    void            show_check_privacy_dlg(wxCommandEvent& evt);
    void            on_check_privacy_update(wxCommandEvent &evt);
    bool            check_privacy_update();
    void            check_privacy_version(int online_login = 0);
    void            check_track_enable();
    void            check_creality_privacy_version(bool bShowDlg = true);
    void            save_privacy_version();
	
	void			check_user_lite_mode_dlg();
	
    static bool     catch_error(std::function<void()> cb, const std::string& err);

    void            persist_window_geometry(wxTopLevelWindow *window, bool default_maximized = false);
    void            update_ui_from_settings();

    bool            switch_language();
    bool            load_language(wxString language, bool initial);

    Tab*            get_tab(Preset::Type type);
    Tab*            get_plate_tab();
    Tab*            get_model_tab(bool part = false);
    Tab*            get_layer_tab();
    ConfigOptionMode get_mode();
    std::string     get_mode_str();
    void            save_mode(const /*ConfigOptionMode*/int mode, bool need_save = true) ;
    void            update_develop_state() ;
    void             update_mode(const int mode = -1    );
    void            update_internal_development();
    void            show_ip_address_enter_dialog(wxString title = wxEmptyString);
    void            show_ip_address_enter_dialog_handler(wxCommandEvent &evt);
    bool            show_modal_ip_address_enter_dialog(wxString title = wxEmptyString);

    // BBS
    //void            add_config_menu(wxMenuBar *menu);
    //void            add_config_menu(wxMenu* menu);
    bool            has_unsaved_preset_changes() const;
    bool            has_current_preset_changes() const;
    void            update_saved_preset_from_current_preset();
    std::vector<std::pair<unsigned int, std::string>> get_selected_presets() const;
    bool            check_and_save_current_preset_changes(const wxString& caption, const wxString& header, bool remember_choice = true, bool use_dont_save_insted_of_discard = false);
    void            apply_keeped_preset_modifications();
    bool            check_and_keep_current_preset_changes(const wxString& caption, const wxString& header, int action_buttons, bool* postponed_apply_of_keeped_changes = nullptr);
    bool            can_load_project();
    bool            check_print_host_queue();
    bool            checked_tab(Tab* tab);
    bool            ensure_active_printer_filaments();
    void            reload_updated_presets(bool project_boundary = false);
    void            update_preset_params_from_notification(const nlohmann::json &confirmed);
    bool            native_profile_update_running() const { return m_native_profile_update_running; }
    //BBS: add preset combox re-active logic
    void            load_current_presets(bool active_preset_combox = false, bool check_printer_presets = true);
    std::vector<std::string> &get_delete_cache_presets();
    std::vector<std::string> get_delete_cache_presets_lock();
    void            delete_preset_from_cloud(std::string setting_id);
    void            preset_deleted_from_cloud(std::string setting_id);

    wxString        filter_string(wxString str);
    wxString        current_language_code() const { return m_wxLocale->GetCanonicalName(); }
	// Translate the language code to a code, for which Prusa Research maintains translations. Defaults to "en_US".
    wxString 		current_language_code_safe() const;
    // Translate the active wxWidgets locale to the locale keys registered by the embedded Creality web apps.
    wxString        current_frontend_language_code() const;
    bool            is_localized() const { return m_wxLocale->GetLocale() != "English"; }
    void            open_upload_3mf(size_t open_on_tab = 0, const std::string& highlight_option = std::string());
    void            open_preferences(size_t open_on_tab = 0, const std::string& highlight_option = std::string());
    void         open_config_relate(size_t open_on_tab = 0, const std::string& highlight_option = std::string());
    virtual bool OnExceptionInMainLoop() override;
    // Calls wxLaunchDefaultBrowser if user confirms in dialog.
    bool            open_browser_with_warning_dialog(const wxString& url, int flags = 0);
#ifdef __APPLE__
    void            OSXStoreOpenFiles(const wxArrayString &files);
    // wxWidgets override to get an event on open files.
    void            MacOpenFiles(const wxArrayString &fileNames) override;
    void            MacOpenURL(const wxString& url) override;
#endif /* __APPLE */

    Sidebar&             sidebar();
    GizmoObjectManipulation*  obj_manipul();
    ObjectSettings*      obj_settings();
    ObjectList*          obj_list();
    ObjectLayers*        obj_layers();
    Plater*              plater();
    const Plater*        plater() const;
    ParamsPanel*         params_panel();
    ParamsDialog*        params_dialog();
    PrinterDialog*       printer_dialog();
    Model&      		 model();
    NotificationManager * notification_manager();
    // Prepare to close the app for launching an update: mark closing and tear down update UI.
    void                 prepare_close_for_update();
    Downloader*          downloader();

    std::map<std::string, std::string> m_DevelopParamslist;
    std::string         m_mall_model_download_url;
    std::string         m_mall_model_download_name;
    ModelMallDialog*    m_mall_publish_dialog{ nullptr };
    PingCodeBindDialog* m_ping_code_binding_dialog{ nullptr };

    void            set_download_model_url(std::string url) {m_mall_model_download_url = url;}
    void            set_download_model_name(std::string name) {m_mall_model_download_name = name;}
    std::string     get_download_model_url() {return m_mall_model_download_url;}
    std::string     get_download_model_name() {return m_mall_model_download_name;}

    void            load_url(wxString url);
    void            open_mall_page_dialog();
    void            open_publish_page_dialog();
    void            remove_mall_system_dialog();
    void            run_script(wxString js);
    bool            is_adding_script_handler() { return m_adding_script_handler; }
    void            set_adding_script_handler(bool status) { m_adding_script_handler = status; }

    char            from_hex(char ch);
    std::string     url_encode(std::string value);
    std::string     url_decode(std::string value);

    void            popup_ping_bind_dialog();
    void            remove_ping_bind_dialog();
    void            SaveProfile(json profileJson);
    bool            apply_config(AppConfig*           app_config,
                                 AppConfig*           app_config_new,
                                 PresetBundle*        preset_bundle,
                                 const PresetUpdater* updater,
                                 bool&                apply_keeped_changes);
    bool            is_enable_test() { return m_enable_test; }
    // Parameters extracted from the command line to be passed to GUI after initialization.
    GUI_InitParams* init_params { nullptr };

    AppConfig*      app_config{ nullptr };
    AppConfig*           m_appconfig_new{nullptr};
    std::atomic<bool>    m_device_add_in_progress{false};
    PresetBundle*   preset_bundle{ nullptr };
    PresetUpdater*  preset_updater{ nullptr };
    MainFrame*      mainframe{ nullptr };
    Plater*         plater_{ nullptr };
    PrinterPresetConfig* printerPresetConfig{ nullptr };

	PresetUpdater*  get_preset_updater() { return preset_updater; }

    Notebook*       tab_panel() const ;
    int             extruders_cnt() const;
    int             extruders_edited_cnt() const;

    // BBS
    int             filaments_cnt() const;
    PrintSequence   global_print_sequence() const;
    bool check_machine_list(bool* machine_list_updated = nullptr);
    void start_async_material_list_update();
    // Re-download machineList.json for the current login region and refresh the machine
    // list cached by ProfileFamilyLoader. Returns immediately; the work runs on a
    // detached worker thread. Call this whenever the login region changes, otherwise the
    // add-printer navigation tree keeps showing the series of the previous region until
    // the next restart.
    void refresh_machine_list_for_region();
    std::vector<Tab *>      tabs_list;
    std::vector<Tab *>      model_tabs_list;
    Tab*                    plate_tab;

	RemovableDriveManager* removable_drive_manager() { return m_removable_drive_manager.get(); }
	OtherInstanceMessageHandler* other_instance_message_handler() { return m_other_instance_message_handler.get(); }
    wxSingleInstanceChecker* single_instance_checker() {return m_single_instance_checker.get();}

	void        init_single_instance_checker(const std::string &name, const std::string &path);
	void        set_instance_hash (const size_t hash) { m_instance_hash_int = hash; m_instance_hash_string = std::to_string(hash); }
    std::string get_instance_hash_string ()           { return m_instance_hash_string; }
	size_t      get_instance_hash_int ()              { return m_instance_hash_int; }

    ImGuiWrapper* imgui() { return m_imgui.get(); }

    PrintHostJobQueue& printhost_job_queue() { return *m_printhost_job_queue.get(); }

    void            open_web_page_localized(const std::string &http_address);
    bool            may_switch_to_SLA_preset(const wxString& caption);
    bool            run_wizard(ConfigWizard::RunReason reason, ConfigWizard::StartPage start_page = ConfigWizard::SP_WELCOME);
    void            show_desktop_integration_dialog();

    // Open e-shop recommended goods via cloud API and launch default browser
    // Protocol requires materialColor; materialType/materialName are optional
    void            OpenEshopRecommendedGoods(const std::string& materialColor,
                                             const std::string& materialType = std::string(),
                                             const std::string& materialName = std::string());

#if ENABLE_THUMBNAIL_GENERATOR_DEBUG
    // temporary and debug only -> extract thumbnails from selected gcode and save them as png files
    void            gcode_thumbnails_debug();
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG

    OpenGLManager& get_opengl_manager() { return m_opengl_mgr; }
    GLShaderProgram* get_shader(const std::string& shader_name) { return m_opengl_mgr.get_shader(shader_name); }
    GLShaderProgram* get_current_shader() { return m_opengl_mgr.get_current_shader(); }
	void bind_shader(const GLShaderProgram* p_shader);
    void unbind_shader();

    bool is_gl_version_greater_or_equal_to(unsigned int major, unsigned int minor) const { return m_opengl_mgr.get_gl_info().is_version_greater_or_equal_to(major, minor); }
    bool is_glsl_version_greater_or_equal_to(unsigned int major, unsigned int minor) const { return m_opengl_mgr.get_gl_info().is_glsl_version_greater_or_equal_to(major, minor); }
    int  GetSingleChoiceIndex(const wxString& message, const wxString& caption, const wxArrayString& choices, int initialSelection);

    // extend is stl/3mf/gcode/step etc 
    void            associate_files(std::wstring extend);
    void            disassociate_files(std::wstring extend);
    bool            check_url_association(std::wstring url_prefix, std::wstring& reg_bin);
    void            associate_url(std::wstring url_prefix);
    void            disassociate_url(std::wstring url_prefix);

    // URL download - PrusaSlicer gets system call to open prusaslicer:// URL which should contain address of download
    void            start_download(std::string url);
    int             load_machine_preset_data();
    bool            LoadFile(std::string jPath, std::string& sContent);

    std::string     get_plugin_url(std::string name, std::string country_code);
    int             download_plugin(std::string name, std::string package_name, InstallProgressFn pro_fn = nullptr, WasCancelledFn cancel_fn = nullptr);
    int             install_plugin(std::string name, std::string package_name, InstallProgressFn pro_fn = nullptr, WasCancelledFn cancel_fn = nullptr);
    std::string     get_http_url(std::string country_code, std::string path = {});
    std::string     get_model_http_url(std::string country_code);
    bool            is_compatibility_version();
    bool            check_networking_version();
    void            cancel_networking_install();
    void            restart_networking();
    void            check_config_updates_from_updater() { check_updates(false); }
    // BBS set extra header for http request
    std::map<std::string, std::string> get_extra_header();
    std::map<std::string, std::string> get_modellibrary_header();
    void setUserAccount(std::string userId, std::string tokenId);
    std::string account_device_json_file() { return "account_device_info.json"; }
    std::string preset_type_local_device() { return "local_device"; }
    std::string get_local_device_dir();

    // 跨实例登录同步：监听 user_info.json 变更
    void            start_user_info_watcher();
    void            on_user_info_file_event(wxFileSystemWatcherEvent& evt);

    long long get_app_startup_duration();
    long get_app_running_duration();
    void mark_app_close_time();
    json& get_app_launch_info() { return m_app_first_launch_data;}
    std::string get_client_id();
    json& get_privacy_data() { return privacyData;}
    bool  get_send_crash_report() { return m_send_crash_report;}

    // Temporarily disable the preparation-page tour; keep initial printer setup.
    static constexpr bool kEnableUserGuideTour = false;
    void startTour(int startIndex = 0);
    void startTour_Apple();
    void startTour_Simple();

    void set_picking_effect(EPickingEffect effect);
    EPickingEffect get_picking_effect() const;

    void set_picking_color(const ColorRGB& color);
    const ColorRGB& get_picking_color() const;

private:
    UITour* m_UITour = nullptr;
    bool install_preset_packages(const nlohmann::json &request, const std::string &prepared_directory = {}, bool notify = false);
    bool            on_init_inner(bool isdump_launcher = false);
    void            parse_args();
#if AUTO_CONVERT_3MF
    void parse_convert_3mf_args();
#endif
    void            on_init_custom_config();
    void            copy_network_if_available();
    bool            on_init_network(bool try_backup = false);
    void            init_networking_callbacks();
    void            init_app_config();
    void            restart_after_preferences(std::map<std::string, std::string> changes);
    void            remove_old_networking_plugins();
    void            init_http_extra_header();
    void            update_http_extra_header();
    bool            check_older_app_config(Semver current_version, bool backup);
    void            copy_older_config();
    void            window_pos_save(wxTopLevelWindow* window, const std::string &name);
    bool            window_pos_restore(wxTopLevelWindow* window, const std::string &name, bool default_maximized = false);
    void            window_pos_sanitize(wxTopLevelWindow* window);
    void            window_pos_center(wxTopLevelWindow *window);
    bool            select_language();

    bool            config_wizard_startup();
	void            check_updates(const bool verbose);

    void            save_app_first_launch_info();
    void            check_app_first_launch_info();

    bool                    m_init_app_config_from_older { false };
    bool                    m_datadir_redefined { false };
    std::string             m_older_data_dir_path;
    boost::optional<Semver> m_last_config_version;
    bool                    m_config_corrupted { false };
    std::string             m_open_method;
    bool                    need_exit_{false};
    json                    privacyData;

    //used to store a uuid when software launch for the first time, (used as a faked computer id for uploading analytics)
    json                    m_app_first_launch_data;

    bool                    m_send_crash_report {false};
    
    std::mutex                                                                         download_mtx_;
    std::list<std::tuple<wxString, wxString, wxString, wxString, wxString>> download_tasks_;
    std::map<std::string, std::map<std::string, std::string>>                          user_cloud_presets_;
    int                                                                                repeat_presets_ = 0;
    std::atomic<int>                                                               m_user_query_type = 0;//0: nothing 1: query 2: query and sync
    std::atomic<bool>                                                               m_user_syncing = false;
    bool                                                                            m_enable_test  = false;


    EPickingEffect          m_picking_effect{ EPickingEffect::Silhouette };
    ColorRGB                m_picking_color{ 1.0f, 1.0f, 1.0f };

    // 文件系统监听器：监控 user_info.json 改变以同步登录状态
    std::unique_ptr<wxFileSystemWatcher> m_user_info_watcher;

};

DECLARE_APP(GUI_App)
wxDECLARE_EVENT(EVT_CONNECT_LAN_MODE_PRINT, wxCommandEvent);
wxDECLARE_EVENT(EVT_TEST_HELPER_CMD, wxCommandEvent);

#if AUTO_CONVERT_3MF
wxDECLARE_EVENT(EVT_SLICE_ALL_PLATE_FINISHED, wxCommandEvent);
wxDECLARE_EVENT(EVT_ARRANGE_PLATE_FINISHED, wxCommandEvent);
#endif


bool is_support_filament(int extruder_id, bool strict_check = true);
bool is_soluble_filament(int extruder_id);
// check if the filament for model is in the list
bool has_filaments(const std::vector<string>& model_filaments);
} // namespace GUI
} // Slic3r

#endif // slic3r_GUI_App_hpp_
