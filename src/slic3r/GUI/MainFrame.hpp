#ifndef slic3r_MainFrame_hpp_
#define slic3r_MainFrame_hpp_

#include "libslic3r/PrintConfig.hpp"

#include <wx/frame.h>
#include <wx/settings.h>
#include <wx/string.h>
#include <wx/filehistory.h>
#ifdef __APPLE__
#include <wx/taskbar.h>
#endif // __APPLE__

#include <string>
#include <map>

#include "GUI_Utils.hpp"
#include "Event.hpp"
#include "UnsavedChangesDialog.hpp"

#include <boost/property_tree/ptree_fwd.hpp>

// BBS
#include "BBLTopbar.hpp"
#include "PrinterWebView.hpp"
#include "calib_dlg.hpp"
#include "MultiMachinePage.hpp"
#include "print_manage/App/PrinterMgrView.hpp"
#include "print_manage/App/FilamentMgrView.hpp"

#define ENABEL_PRINT_ALL 0

class SideButton;
class Notebook;
class wxBookCtrlBase;
class wxProgressDialog;

namespace Slic3r {

namespace GUI
{
class ProjectPanel;
class CalibrationPanel;
class MonitorPanel;
class ParamsPanel;
class Tab;
class PrintHostQueueDialog;
class Plater;
class MainFrame;
class ParamsDialog;
class PrinterDialog;

// GNOME-style rounded window corners (Wayland, undecorated main window, not maximized/tiled/fullscreen).
// Returns true and the corner radius in logical pixels when the window holding `window` is drawn with
// rounded corners; OpenGL canvases use it to clear their own pixels outside the arc.
bool window_corner_radius(wxWindow* window, double& radius);
class WebModelLibraryView;
enum QuickSlice
{
    qsUndef = 0,
    qsReslice = 1,
    qsSaveAs = 2,
    qsExportSVG = 4,
    qsExportPNG = 8
};

struct PresetTab {
    std::string       name;
    Tab*              panel;
    PrinterTechnology technology;
};

// ----------------------------------------------------------------------------
// SettingsDialog
// ----------------------------------------------------------------------------

class SettingsDialog : public DPIDialog//DPIDialog
{
    //wxNotebook* m_tabpanel { nullptr };
    Notebook* m_tabpanel{ nullptr };
    MainFrame*      m_main_frame { nullptr };
    wxMenuBar*      m_menubar{ nullptr };
public:
    SettingsDialog(MainFrame* mainframe);
    ~SettingsDialog() = default;
    //void set_tabpanel(wxNotebook* tabpanel) { m_tabpanel = tabpanel; }
    void set_tabpanel(Notebook* tabpanel) { m_tabpanel = tabpanel; }
    wxMenuBar* menubar() { return m_menubar; }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;
};

class MainFrame : public DPIFrame
{
    bool        m_loaded {false};
    wxTimer* m_reset_title_text_colour_timer{ nullptr };

    wxString    m_qs_last_input_file = wxEmptyString;
    wxString    m_qs_last_output_file = wxEmptyString;
    wxString    m_last_config = wxEmptyString;

    wxMenuBar*  m_menubar{ nullptr };
    //wxMenu* publishMenu{ nullptr };
    wxMenu *    m_calib_menu{nullptr};
    bool        enable_multi_machine{ false };

#if 0
    wxMenuItem* m_menu_item_repeat { nullptr }; // doesn't used now
#endif
    wxMenuItem* m_menu_item_reslice_now { nullptr };
    wxSizer*    m_main_sizer{ nullptr };

    size_t      m_last_selected_tab;

    std::string     get_base_name(const wxString &full_name, const char *extension = nullptr) const;
    std::string     get_dir_name(const wxString &full_name) const;

    void on_presets_changed(SimpleEvent&);
    void on_value_changed(wxCommandEvent&);

    bool can_start_new_project() const;
    bool can_open_project() const;
    bool can_add_models() const;
    bool can_export_model() const;
    bool can_export_toolpaths() const;
    bool can_export_supports() const;
    bool can_export_all_gcode() const;
    bool can_print_3mf() const;
    bool can_send_gcode() const;
    //bool can_export_gcode_sd() const;
    //bool can_eject() const;
    bool can_slice() const;
    bool can_change_view() const;
    bool can_select() const;
    bool can_deselect() const;
    bool can_clone() const;
    bool can_delete() const;
    bool can_delete_all() const;
    void bind_diff_dialog();

    // BBS
    wxBoxSizer* create_side_tools();
    

    // MenuBar items changeable in respect to printer technology
    enum MenuItems
    {                   //   FFF                  SLA
        miExport = 0,   // Export G-code        Export
        miSend,         // Send G-code          Send to print
        miMaterialTab,  // Filament Settings    Material Settings
        miPrinterTab,   // Different bitmap for Printer Settings
    };

    // vector of a MenuBar items changeable in respect to printer technology
    std::vector<wxMenuItem*> m_changeable_menu_items;

    struct FileHistory : wxFileHistory
    {
        FileHistory(int max) : wxFileHistory(max) {}
        std::wstring GetThumbnailUrl(int index) const;
        std::wstring GetFileOpenTime(int index) const;

        virtual void AddFileToHistory(const wxString &file);
        virtual void RemoveFileFromHistory(size_t i);
        size_t FindFileInHistory(const wxString &file);

        void LoadThumbnails();

        void SetMaxFiles(int max);

        std::deque<std::string> GetFileOpenTimeVector();

    private:
        std::deque<std::string> m_thumbnails;
        std::deque<std::string> m_file_open_time;
        bool m_load_called = false;
    };

    FileHistory m_recent_projects;

    enum class ESettingsLayout
    {
        //BBS GUI refactor: remove unused layout
        Unknown,
        Old,
        //New,
        //Dlg,
        GCodeViewer
    };

    ESettingsLayout m_layout{ ESettingsLayout::Unknown };

protected:
    bool m_preview_only_transition_in_progress = false;

    wxSize GetMinimumWindowSize() const;
    void UpdateMinimumWindowSize();
    virtual void on_dpi_changed(const wxRect &suggested_rect) override;
    virtual void on_sys_color_changed() override;

#ifdef __WXMSW__
    WXLRESULT MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam) override;
#endif

public:
    MainFrame();
    ~MainFrame() = default;

    //BBS GUI refactor
    enum TabPosition
    {
        tpHome          = 0,
        tpOnlineModel   = 1,
        tp3DEditor      = 2,
        tpPreview       = 3,
        tpMonitor       = 4,
        tpMultiDevice   = 5,
        tpProject       = 6,
        tpCalibration   = 7,
        tpAuxiliary     = 8,
        toDebugTool     = 9,
        tpDeviceMgr     = 10,
        tpAICreation    = 11,
        tpFilamentMgr   = 12,
    };

    //BBS: add slice&&print status update logic
    enum SlicePrintEventType
    {
        eEventObjectUpdate = 0,
        eEventPlateUpdate = 1,
        eEventParamUpdate = 2,
        eEventSliceUpdate = 3,
        eEventPrintUpdate = 4
    };

    // BBS GUI refactor
    enum PrintSelectType {
        ePrintAll            = 0,
        ePrintPlate          = 1,
        eExportSlicedFile    = 2,
        eExportGcode         = 3,
        eSendGcode           = 4,
        eSendToPrinter       = 5,
        eSendToPrinterAll    = 6,
        eUploadGcode         = 7,
        eExportAllSlicedFile = 8,
        ePrintMultiMachine   = 9,
        eSendToLocalNetPrinter = 10,
        eUpload3mf           = 11,
        eSendToMultLocalNetPrinter = 12,
        eSendToFluiddPrinter = 13
    };

    enum SliceSelectType {
        eSlicePlate = 0,
        eSliceAll   = 1,
    };

    void init_tabpanel();
    bool can_reslice() const;
    void slice_plate(SliceSelectType all);
    bool has_filament_nozzle_error(SliceSelectType type) const;
    void set_filament_nozzle_errors(bool current_plate, bool all_plates);
    void print_plate(PrintSelectType);

    void update_layout();

	// Called when closing the application and when switching the application language.
	void 		shutdown();
    void        destroy_webviews_for_recreate();

    Plater*     plater() { return m_plater; }
    bool        can_export_gcode() const;

    // BBS
    BBLTopbar* topbar() { return m_topbar; }

    // for cali to update tab when save new preset
    void update_filament_tab_ui();

    void        update_title();
    void        set_max_recent_count(int max);

    void        show_publish_button(bool show);

	void        update_title_colour_after_set_title();
    void        show_option(bool show);

    void        create_preset_tabs();
    //BBS: GUI refactor
    void        add_created_tab(Tab* panel, const std::string& bmp_name = "");
    bool        is_active_and_shown_tab(wxPanel* panel);

    // Register Win32 RawInput callbacks (3DConnexion) and removable media insert / remove callbacks.
    // Called from wxEVT_ACTIVATE, as wxEVT_CREATE was not reliable (bug in wxWidgets?).
    void        register_win32_callbacks();
    void        init_menubar_as_editor();
    void        init_menubar_as_gcodeviewer();
    void        update_menubar();
    // Open item in menu by menu and item name (in actual language)
    void        open_menubar_item(const wxString& menu_name,const wxString& item_name);

    //BBS
    void        show_log_window();

    void        update_ui_from_settings();
    //BBS
    void        show_sync_dialog();
    void        update_side_preset_ui();
    void        on_select_default_preset(SimpleEvent& evt);

    bool        is_loaded() const { return m_loaded; }
    bool        is_last_input_file() const  { return !m_qs_last_input_file.IsEmpty(); }
    //BBS GUI refactor: remove unused layout new/dlg
    //bool        is_dlg_layout() const { return m_layout == ESettingsLayout::Dlg; }

    void        reslice_now();
    void export_config(const wxString& export_type = "");
    void        export_presets();
    // Query user for the config file and open it.
    void        load_config_file();
    void        loadOldPresetsFromFolder();
    void        checkHaveOldPresetsNeedLoad();
    // Open a config file. Return true if loaded.
    bool        load_config_file(const std::string &path);

    //BBS: export current config bundle as BBL default reference
    //void        export_current_configbundle();
    //BBS: export all the system preset configs to seperate files
    //void        export_system_configs();
    //void        export_configbundle(bool export_physical_printers = false);
    //void        load_configbundle(wxString file = wxEmptyString);
    void        load_config(const DynamicPrintConfig& config);
    //BBS: jump to monitor
    void        jump_to_monitor(std::string dev_id = "");
    void        jump_to_multipage();
    //BBS: hint when jump to 3Deditor under preview only mode
    bool        preview_only_hint();
    // Select tab in m_tabpanel
    // When tab == -1, will be selected last selected tab

    //Creality: control the tab event
    void        enable_tab_event(bool enabled) { m_tab_event_enabled = enabled; }   // enable or disable the tab switch event

    //BBS: GUI refactor
    void        select_tab(wxPanel* panel);
    void        select_tab(size_t tab = size_t(-1));
    void        request_select_tab(TabPosition pos);
    int         get_calibration_curr_tab();
    void        select_view(const std::string& direction);
    // Propagate changed configuration from the Tab to the Plater and save changes to the AppConfig
    void        on_config_changed(DynamicPrintConfig* cfg) const ;
    void        set_print_button_to_default(PrintSelectType select_type);

    bool can_save() const;
    bool can_save_as() const;
    //BBS
    bool can_upload() const;
    void save_project();
    bool save_project_as(const wxString& filename = wxString());

    void        add_to_recent_projects(const wxString& filename);
    void        get_recent_projects(boost::property_tree::wptree &tree, int images);
    void        open_recent_project(size_t file_id, wxString const & filename);
    void        remove_recent_project(size_t file_id, wxString const &filename);

    void        technology_changed();

    //BBS
    void        load_url(wxString url);
    void        load_printer_url(wxString url, wxString apikey = "");
    void        load_printer_url();
    bool        is_printer_view() const;
    void        refresh_plugin_tips();
    void RunScript(wxString js);

    //SoftFever
    void show_device(bool bBBLPrinter);

    void set_content_visible(bool visiable);
    // 刷新设备管理页（触发前端 refresh_all_device）
    void refresh_device_page();

    void switch_to_device_page();

    PrinterMgrView* get_printer_mgr_view() { return m_printer_mgr_view; }
    FilamentMgrView* get_filament_mgr_view() { return m_filament_mgr_view; }
    WebModelLibraryView* get_modellibrary_view(){ return m_webmodellibrary_view; }
    WebModelLibraryView* get_ai_creation_view() { return m_ai_creation_view; }
    void update_model_webviews_user_agent();
    PA_Calibration_Dlg* m_pa_calib_dlg{ nullptr };
    Temp_Calibration_Dlg* m_temp_calib_dlg{ nullptr };
    MaxVolumetricSpeed_Test_Dlg* m_vol_test_dlg { nullptr };
    VFA_Test_Dlg* m_vfa_test_dlg { nullptr };
    Retraction_Test_Dlg* m_retraction_calib_dlg{ nullptr };
    Retraction_Speed_Dlg*   m_retraction_speed_calib_dlg{nullptr};
    Limit_Speed_Dlg*             m_limit_speed_dlg{nullptr};     
    Speed_Tower_Dlg*             m_speed_tower_dlg{nullptr};
    Jitter_Speed_Dlg*            m_jitter_speed_dlg{nullptr};
    Fan_Speed_Dlg*               m_fan_speed_dlg{nullptr};
    Limit_Acceleration_Dlg*      m_limit_acc_dlg{nullptr};
    Acceleration_Tower_Dlg*      m_acc_tower_dlg{nullptr};
    Dec_Acceleration_Dlg*        m_dec_acc_dlg{nullptr};
    High_Flowrate_Dlg*           m_high_flowrate_dlg{nullptr};
    XY_Offset_Calibration_Dlg*   m_xy_offset_calib_dlg{nullptr};

    // BBS. Replace title bar and menu bar with top bar.
    BBLTopbar*            m_topbar{ nullptr };
    bool m_minimum_size_update_pending{false};
    void* m_last_monitor{nullptr};
    bool m_sidebar_theme_repaint_pending{false};
    void repaint_sidebar_after_theme_change();
    bool m_ai_history_close_pending{false};
    bool m_ai_history_close_ready{false};
    PrintHostQueueDialog* printhost_queue_dlg() { return m_printhost_queue_dlg; }
    Plater*               m_plater { nullptr };
    //BBS: GUI refactor
    //MonitorPanel*         m_monitor{ nullptr };

    //AuxiliaryPanel*       m_auxiliary{ nullptr };
    //MultiMachinePage*     m_multi_machine{ nullptr };
    //ProjectPanel*         m_project{ nullptr };

    //CalibrationPanel*     m_calibration{ nullptr };
    WebViewPanel*         m_webview { nullptr };
    PrinterWebView*       m_printer_view{nullptr};
    PrinterMgrView*       m_printer_mgr_view{nullptr};
    FilamentMgrView*      m_filament_mgr_view{nullptr};
    WebModelLibraryView*  m_webmodellibrary_view{ nullptr };
    WebModelLibraryView*  m_ai_creation_view{ nullptr };
    wxLogWindow*          m_log_window { nullptr };
    // BBS
    //wxBookCtrlBase*       m_tabpanel { nullptr };
    Notebook*             m_tabpanel{ nullptr };
    wxBoxSizer*           m_side_tools{ nullptr };
    ParamsPanel*          m_param_panel{ nullptr };
    ParamsDialog*         m_param_dialog{ nullptr };
    PrinterDialog*         m_printer_dialog{ nullptr };
    //BBS
    SettingsDialog        m_settings_dialog;
    std::unique_ptr<DiffPresetDialog> diff_dialog;
    wxWindow*             m_plater_page{ nullptr };
    PrintHostQueueDialog* m_printhost_queue_dlg;

    //Creality
    bool m_tab_event_enabled{ true };
    
    mutable int m_print_select{ ePrintAll };
    mutable int m_slice_select{ eSliceAll };
    // Button* m_publish_btn{ nullptr };
    SideButton* m_slice_btn{ nullptr };
    SideButton* m_slice_option_btn{ nullptr };
    SideButton* m_print_btn{ nullptr };
    SideButton* m_print_option_btn{ nullptr };
    mutable bool          m_slice_enable{ true };
    mutable bool          m_print_enable{ true };
    bool m_current_plate_filament_nozzle_error{ false };
    bool m_all_plates_filament_nozzle_error{ false };
    bool get_enable_slice_status(bool check_filament_nozzles = true);
    void refresh_slice_button();
    bool get_enable_print_status(bool is_all_or_any_of_them = true);
    bool get_enable_print_status(PrintSelectType action, bool is_all_or_any_of_them);
    void  trackEvent(const std::string& event, const std::string& data);
    //BBS
    void update_side_button_style();
    void update_slice_print_status(SlicePrintEventType event, bool can_slice = true, bool can_print = true);

#ifdef __APPLE__
    std::unique_ptr<wxTaskBarIcon> m_taskbar_icon;
#endif // __APPLE__

#ifdef _WIN32
    void*				m_hDeviceNotify { nullptr };
    uint32_t  			m_ulSHChangeNotifyRegister { 0 };
	static constexpr int WM_USER_MEDIACHANGED { 0x7FFF }; // WM_USER from 0x0400 to 0x7FFF, picking the last one to not interfere with wxWidgets allocation
#endif // _WIN32
};

wxDECLARE_EVENT(EVT_HTTP_ERROR, wxCommandEvent);
wxDECLARE_EVENT(EVT_USER_LOGIN, wxCommandEvent);
wxDECLARE_EVENT(EVT_USER_LOGIN_HANDLE, wxCommandEvent);
wxDECLARE_EVENT(EVT_CHECK_PRIVACY_VER, wxCommandEvent);
wxDECLARE_EVENT(EVT_CHECK_PRIVACY_SHOW, wxCommandEvent);
wxDECLARE_EVENT(EVT_SHOW_IP_DIALOG, wxCommandEvent);
wxDECLARE_EVENT(EVT_SET_SELECTED_MACHINE, wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_MACHINE_LIST, wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_PRESET_CB, SimpleEvent);



} // GUI
} //Slic3r

#endif // slic3r_MainFrame_hpp_
