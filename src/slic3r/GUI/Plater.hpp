#ifndef slic3r_Plater_hpp_
#define slic3r_Plater_hpp_

#include <chrono>
#include <memory>
#include <optional>
#include <functional>
#include <vector>
#include <boost/filesystem/path.hpp>
#include <unordered_map>
#include <unordered_set>

#include "nlohmann/json.hpp"

#include <wx/panel.h>
// BBS
#include <wx/notebook.h>

#include "Selection.hpp"
#include "SiderBar.h"

#include "libslic3r/enum_bitmask.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "Search.hpp"
#include "3DBed.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintPaletteAppend.hpp"
#include "libslic3r/PrintBase.hpp"

#include "libslic3r/calib.hpp"
#include "libslic3r/CutUtils.hpp"
#include "GLToolbarCollapse.h"
#include "GLToolbarProcess.h"
#include "CrProject.hpp"

#define FILAMENT_SYSTEM_COLORS_NUM      16

class wxButton;
class ScalableButton;
class wxScrolledWindow;
class wxString;
class ComboBox;
class Button;
class HoverBorderIcon;

namespace Slic3r {

enum class PaintReprojectRefinement;
class BuildVolume;
enum class BuildVolume_Type : unsigned char;
class Model;
class ModelObject;
class ModelInstance;
struct NozzleVariantInfo;
class Print;
class SLAPrint;
struct WipeTowerPreview;
struct WipeTowerPreviewInput;
//BBS: add partplatelist and SlicingStatusEvent
class PartPlateList;
class SlicingStatusEvent;
enum SLAPrintObjectStep : unsigned int;
enum class ConversionType : int;
class Ams;
enum class TextureMappingModulationMode : uint8_t;
namespace csg {
enum class BooleanFailReason;
}
using ModelInstancePtrs = std::vector<ModelInstance*>;


namespace UndoRedo {
    class Stack;
    enum class SnapshotType : unsigned char;
    struct Snapshot;
}

namespace GUI {

class GpuPaintCanonicalStoreOwner;
class GpuPaintProjectSave;
struct GpuPaintApplicationHistoryNavigation;
enum class ZaaUiChangeScope;
enum class ZaaUiReentryAction;
struct ZaaUiNormalizationRequest;

class MainFrame;
class ConfigOptionsGroup;
class ObjectSettings;
class ObjectLayers;
class ObjectList;
class GLCanvas3D;
class Mouse3DController;
class NotificationManager;
class DailyTipsWindow;
struct Camera;
class GLToolbar;
class PlaterPresetComboBox;
class PartPlateList;
class DeviceDataEvent;
class View3D;
struct ImageProjectionEditRequest;
struct MixedFilamentResult;

using t_optgroups = std::vector <std::shared_ptr<ConfigOptionsGroup>>;

class Plater;
enum class ActionButtonType : int;

#define EVT_PUBLISHING_START        1
#define EVT_PUBLISHING_STOP         2

//BBS: add EVT_SLICING_UPDATE declare here
wxDECLARE_EVENT(EVT_SLICING_UPDATE, Slic3r::SlicingStatusEvent);
wxDECLARE_EVENT(EVT_PUBLISH,        wxCommandEvent);
wxDECLARE_EVENT(EVT_OPEN_PLATESETTINGSDIALOG,        wxCommandEvent);
wxDECLARE_EVENT(EVT_PATHOLOGICAL_PROBE_REPAIR, wxCommandEvent);
wxDECLARE_EVENT(EVT_REPAIR_MODEL,        wxCommandEvent);
wxDECLARE_EVENT(EVT_FILAMENT_COLOR_CHANGED,        wxCommandEvent);
wxDECLARE_EVENT(EVT_INSTALL_PLUGIN_NETWORKING,        wxCommandEvent);
wxDECLARE_EVENT(EVT_INSTALL_PLUGIN_HINT,        wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_PLUGINS_WHEN_LAUNCH,        wxCommandEvent);
wxDECLARE_EVENT(EVT_PREVIEW_ONLY_MODE_HINT,        wxCommandEvent);
wxDECLARE_EVENT(EVT_GLCANVAS_COLOR_MODE_CHANGED,   SimpleEvent);
wxDECLARE_EVENT(EVT_PRINT_FROM_SDCARD_VIEW,   SimpleEvent);
wxDECLARE_EVENT(EVT_CREATE_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_MODIFY_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_ADD_FILAMENT, SimpleEvent);
wxDECLARE_EVENT(EVT_DEL_FILAMENT, SimpleEvent);
using ColorEvent = Event<wxColour>;
wxDECLARE_EVENT(EVT_ADD_CUSTOM_FILAMENT, ColorEvent);
wxDECLARE_EVENT(EVT_RE_SYNC_ALL, wxCommandEvent);
wxDECLARE_EVENT(EVT_DEVICE_LIST_UPDATED, wxCommandEvent);
wxDECLARE_EVENT(EVT_NOTIFY_PLATE_THUMBNAIL_UPDATE, wxCommandEvent);
wxDECLARE_EVENT(EVT_CURRENT_DEVICE_CHANGED, wxCommandEvent);
wxDECLARE_EVENT(EVT_AUTO_SYNC_CURRENT_DEVICE_FILAMENT, wxCommandEvent);
wxDECLARE_EVENT(EVT_ON_MAPPING_DEVICE_FILAMENT, wxCommandEvent);
wxDECLARE_EVENT(EVT_ON_SHOW_BOX_COLOR_SELECTION, wxCommandEvent);
wxDECLARE_EVENT(EVT_EXPORT_GCODE_FINISHED, wxCommandEvent);
wxDECLARE_EVENT(EVT_SUPPORT_TYPE_CHANGED, wxCommandEvent);
const wxString DEFAULT_PROJECT_NAME = "Untitled";

class Sidebar : public wxPanel
{
    ConfigOptionMode    m_mode;
    int                 m_last_em_unit{ 0 };
public:
    enum DockingState
    {
        None, Left, Right
    };

    Sidebar(Plater *parent);
    Sidebar(Sidebar &&) = delete;
    Sidebar(const Sidebar &) = delete;
    Sidebar &operator=(Sidebar &&) = delete;
    Sidebar &operator=(const Sidebar &) = delete;
    ~Sidebar();
    wxString get_filament_map_string();
    bool prepare_filament_nozzle_mapping_for_slice(bool will_post_slice_event = false, bool slice_all = false, int plate_index = -1);
    void create_printer_preset(int iType = 0);
    void add_other_printer();
    void remove_unused_filament_combos(const size_t current_extruder_count);
    void remove_unused_filament_combos_delete(const size_t indexcmb);
    void update_all_preset_comboboxes();
    //void update_partplate(PartPlateList& list);
    void update_presets(Slic3r::Preset::Type preset_type);
    //BBS
    void update_presets_from_to(Slic3r::Preset::Type preset_type, std::string from, std::string to);
    void updateLastFilement(const std::vector<std::string>& presetName);

    void change_top_border_for_mode_sizer(bool increase_border);
    void msw_rescale();
    void sys_color_changed();
    void search();
    void jump_to_option(size_t selected);
    void jump_to_option(const std::string& opt_key);
    void jump_to_option(const std::string& opt_key, Preset::Type type, const std::wstring& category);
    // BBS. Add on_filaments_change() method.
    void on_filaments_change(size_t num_filaments, int deleted_filament_id = -1, bool persist_changes = true);
    void add_filament();
    bool can_add_filament() const;
    void delete_filament(size_t filament_id = size_t(-1), int replace_filament_id = -1);    // 0 base, -1 means default
    void add_custom_filament(wxColour new_col);
    // Batch version: add multiple filaments in a single call. Avoids O(N^2) UI update cost
    // of calling add_custom_filament() N times (each call triggers on_filaments_change ->
    // full UI rebuild). Also sets each new filament's color individually, unlike the iterative
    // version which overwrites all new colors with the last one.
    // target_count: final physical filament count after this call
    // new_colors: colors for the new filaments, must have exactly (target_count - current) entries
    bool add_filaments_batch(int target_count, const std::vector<wxColour>& new_colors,
                             const std::vector<std::string>& preset_names = {});
    //new 
    void delete_filament_bbl(size_t filament_id = size_t(-1), int replace_filament_id = -1); // 0 base, -1 means default
    void change_filament(size_t from_id, size_t to_id);                                  // 0 base
    bool is_new_project_in_gcode3mf();
    // BBS
    void on_bed_type_change(BedType bed_type);
    void load_ams_list(std::string const & device, MachineObject* obj);
    std::map<int, DynamicPrintConfig> build_filament_ams_list(MachineObject* obj);
    void sync_ams_list();
	// Orca
    void show_SEMM_buttons(bool bshow);
    void update_dynamic_filament_list();
    // Creality
    void update_filament_panel(bool persist_changes = true);
    void update_mixed_filament_panel(bool sync_manager = true);  // <- 添加在这里
    bool append_mixed_filament_results(
        const std::vector<MixedFilamentResult> &results,
        const std::vector<wxColour> &new_physical_colors = {},
        const std::vector<std::string> &new_physical_preset_names = {},
        std::vector<unsigned int> *appended_ids = nullptr);
    bool append_mixed_filament_result(
        const MixedFilamentResult &result,
        const std::vector<wxColour> &new_physical_colors = {},
        const std::vector<std::string> &new_physical_preset_names = {});
    void schedule_texture_mapping_panel_refresh();
    void refresh_texture_mapping_object_list();
    void update_texture_mapping_panel();
    void open_texture_mapping_dialog();
    bool bind_texture_mapping_object(uint64_t stable_id, std::optional<ObjectID> object_id);
    bool add_texture_mapping_zone();
    bool set_texture_mapping_zone_components(
        uint64_t stable_id, const std::vector<unsigned int> &component_ids);
    bool set_texture_mapping_zone_modulation_mode(
        uint64_t stable_id, TextureMappingModulationMode mode);
    void set_texture_mapping_preview_result_colors(uint64_t stable_id, bool enabled);
    bool project_texture_mapping_image(uint64_t stable_id);
    bool project_texture_mapping_image_direct(uint64_t stable_id,
                                              const wxString &image_path,
                                              bool auto_project = false);
    bool show_texture_mapping_advanced_options(uint64_t stable_id);
    bool duplicate_texture_mapping_zone(uint64_t stable_id);
    bool rename_texture_mapping_zone(uint64_t stable_id, const std::string &name);
    bool toggle_texture_mapping_zone(uint64_t stable_id);
    bool delete_texture_mapping_zone(uint64_t stable_id);
    void refresh_filament_add_button_states();
    // Push project_config's mixed_filament_definitions into AppConfig (3mf load adopts as new global state),
    // then refresh the panel. Empty value clears AppConfig.
    void adopt_mixed_definitions_from_project_config();
    void show_mixed_filament_merge_menu(wxWindow* anchor, uint64_t source_stable_id);
    void merge_mixed_filament(uint64_t source_stable_id, int target_type, int target_index);
    void delete_mixed_filament(uint64_t stable_id);
    void show_flushDialog();
    void merge_physical_to_mixed(size_t physical_index, uint64_t mixed_stable_id);
    void show_auto_mapping(bool bshow);
    ObjectList*             obj_list();
    ObjectSettings*         obj_settings();
    ObjectLayers*           obj_layers();
    wxPanel*                scrolled_panel();
    wxPanel* print_panel();
    wxPanel* filament_panel();
    HoverBorderIcon*        autoMap_button();

    ConfigOptionsGroup*     og_freq_chng_params(const bool is_fff);
    wxButton*               get_wiping_dialog_button();

    // BBS
    void                    enable_buttons(bool enable);
    void                    set_btn_label(const ActionButtonType btn_type, const wxString& label) const;
    bool                    show_reslice(bool show) const;
	bool                    show_export(bool show) const;
	bool                    show_send(bool show) const;
    bool                    show_eject(bool show)const;
	bool                    show_export_removable(bool show) const;
	bool                    get_eject_shown() const;
    bool                    is_multifilament();
    void                    update_mode(const int mode = -1);
    bool                    is_collapsed();
    void                    collapse(bool collapse);
    void                    update_searcher();
    void                    update_ui_from_settings();
	bool                    show_object_list(bool show) const;
    void                    finish_param_edit();
    void                    auto_calc_flushing_volumes(const int modify_id, bool persist = true);
    void                    jump_to_object(ObjectDataViewModelNode* item);
    void                    can_search();
    void                    set_edit_filament(int index);
    void                    set_menu_filement_id(int id);
#ifdef _MSW_DARK_MODE
    void                    show_mode_sizer(bool show);
#endif
    int filament_size();
    void update_filament(int index);
    void sync_filament_box_state(int filament_index, const std::string& filament_color, const wxString& sync_label);
    Search::OptionsSearcher&        get_searcher();
    std::string&                    get_search_line();
    void on_re_sync_all_filaments(const std::string& selected_device_ip);
    void on_current_device_changed(wxCommandEvent& event);
    void on_auto_sync_current_device_filament(wxCommandEvent& event);
    void show_box_filament_content(bool bShow);
    void on_mapping_device_filament(wxCommandEvent& event);
    void on_show_box_color_selection(wxCommandEvent& event);
    void sync_current_device_filament();
    void clear_all_filament();

private:
    void DoEnable(bool enable) override;
    bool can_create_mixed_filament() const;
    bool can_one_click_mix() const;
    void update_filament_add_button_states();
    void update_mixed_filament_fold_icon();
    void begin_auto_mapping_feedback();
    void finish_auto_mapping_feedback(uint64_t generation, bool success, const std::string& error = {});

    struct priv;
    std::unique_ptr<priv> p;

    wxBoxSizer* m_scrolled_sizer = nullptr;
    ComboBox* m_bed_type_list = nullptr;
    ScalableButton* connection_btn = nullptr;
    HoverBorderIcon* ams_btn = nullptr;
};

class GCodeLoadingGuard
{
private:
    bool& m_flagRef;      // 引用 Plater 的加载标志位
    bool  m_acquiredLock; // 标记是否成功获取锁

public:
    // 构造时尝试获取锁
    explicit GCodeLoadingGuard(bool& flag) : m_flagRef(flag), m_acquiredLock(false)
    {
        if (!m_flagRef) {          // 当前尚未加锁
            m_flagRef      = true; // 获取锁
            m_acquiredLock = true; // 标记获取成功
        }
        // 锁已被占用时，m_acquiredLock 保持 false
    }

    // 只有构造时成功获取锁，析构时才释放
    ~GCodeLoadingGuard()
    {
        if (m_acquiredLock) { // 只有成功获取锁的实例才需要释放
            m_flagRef = false;
        }
    }

    // 查询是否成功获取锁
    bool IsLockAcquired() const { return m_acquiredLock; }

    // 禁止拷贝和赋值，Guard 不应被复制
    GCodeLoadingGuard(const GCodeLoadingGuard&)            = delete;
    GCodeLoadingGuard& operator=(const GCodeLoadingGuard&) = delete;
};

struct BusyCursor
{
    BusyCursor() { set(); }
    ~BusyCursor() { reset(); }
    void reset()
    {
        if (busy != nullptr) {
            delete busy;
            busy = nullptr;
        }
    }
    void set()
    {
        reset();
        busy = new wxBusyCursor();
    }

private:
    wxBusyCursor* busy = nullptr;
};

class Plater: public wxPanel
{
public:
    using fs_path = boost::filesystem::path;

    Plater(wxWindow *parent, MainFrame *main_frame);
    Plater(Plater &&) = delete;
    Plater(const Plater &) = delete;
    Plater &operator=(Plater &&) = delete;
    Plater &operator=(const Plater &) = delete;
    ~Plater() = default;

    bool Show(bool show = true);

    bool is_project_dirty() const;
    bool is_presets_dirty() const;
    void set_plater_dirty(bool is_dirty);
    void update_project_dirty_from_presets();
    int  save_project_if_dirty(const wxString& reason);
    void reset_project_dirty_after_save();
    void reset_project_dirty_initial_presets();
#if ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW
    void render_project_state_debug_window() const;
#endif // ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW

    Sidebar& sidebar();
    SidebarPrinter& sidebar_printer();
    const Model& model() const;
    Model& model();
    const Model& assemble_model() const;
    Model& assemble_model();
    Bed3D& bed();
    const Print& fff_print() const;
    Print& fff_print();
    const SLAPrint& sla_print() const;
    SLAPrint& sla_print();

    bool begin_image_projection_edit(std::unique_ptr<ImageProjectionEditRequest> request);

    int new_project(bool skip_confirm = false, bool silent = false, const wxString& project_name = wxString());
    // BBS: save & backup
    bool load_project(wxString const & filename = "", wxString const & originfile = "-");
    int  save_project(bool saveAs = false, FileType ft = FileType::FT_3MF, En3mfType type_3mf = En3mfType::From_Creality, bool with_gcode = false);
    int  save_project_nogcode(bool saveAs = false, FileType ft = FileType::FT_3MF, En3mfType type_3mf = En3mfType::From_Creality);
    //BBS download project by project id
    void import_model_id(wxString download_info);
    void download_project(const wxString& project_id);
    void request_model_download(wxString url);
    void request_download_project(std::string project_id);
    // BBS: check snapshot
    bool up_to_date(bool saved, bool backup);

    bool open_3mf_file(const fs::path &file_path, bool isModelAndConfig = false, bool* opened_project = nullptr);
    int  get_3mf_file_count(std::vector<fs::path> paths);
    void add_file();
    bool add_files(std::vector<fs::path> paths, bool* opened_project = nullptr); // Shared by menu import and completed cloud batches.
    void add_model(bool imperial_units = false, std::string fname = "", LoadStrategy extra_flags = LoadStrategy::Default);
    
    // Fire analytics event for model import
    void import_model_event(const std::vector<fs::path>& paths);
    
    // Fire analytics event for model export
    void export_model_event(const std::string& format);
    
    // Fire analytics event for preset import
    void import_preset_event(const std::string& format);
    
    // Fire analytics event for preset export
    void export_preset_event(const std::string& format);
    
    void import_zip_archive();
    void import_sl1_archive();
    void extract_config_from_project();
    void load_gcode();
    bool load_gcode(const wxString& filename);
    bool isLoadingGCode() { return m_isLoadingGCode; }
    void reload_gcode_from_disk();
    void refresh_print();

    // SoftFever
    void calib_pa(const Calib_Params& params);
    void calib_flowrate(int pass, float flowrate=1.0);
    void calib_temp(const Calib_Params& params);
    void calib_max_vol_speed(const Calib_Params& params);
    void calib_retraction(const Calib_Params& params);
    void calib_retraction_speed(const Calib_Params& params);
    void calib_limit_speed(const Calib_Params& params);
    void calib_speed_tower(const Calib_Params& params);
    void calib_jitter_speed(const Calib_Params& params);
    void calib_fan_speed(const Calib_Params& params);
    void calib_limit_acc(const Calib_Params& params);
    void calib_acc_tower(const Calib_Params& params);
    void calib_dec_acc(const Calib_Params& params);
    void calib_Arc_lerance();
    void calib_VFA(const Calib_Params& params);
    void set_calib_model(bool _value);

    BuildVolume_Type get_build_volume_type() const;

    //BBS: add only gcode mode
    bool only_gcode_mode() { return m_only_gcode; }
    void set_only_gcode(bool only_gcode) { m_only_gcode = only_gcode; }
    std::vector<int> get_gcode_extruders_in_only_gcode_mode();
    void check_sidebar_state_in_only_gcode_mode();

    //BBS: add only gcode mode
    bool using_exported_file() { return m_exported_file; }
    void set_using_exported_file(bool exported_file) {
        m_exported_file = exported_file;
    }

    // BBS
    wxString get_project_name();
    void update_all_plate_thumbnails(bool force_update = false);
    void invalid_all_plate_thumbnails();
    void force_update_all_plate_thumbnails();
    void update_plate_thumbnail(wxCommandEvent& event);//Optimize it in the future

    static wxColour get_next_color_for_filament();
    static wxString get_slice_warning_string(GCodeProcessorResult::SliceWarning& warning);

    bool preview_zip_archive(const boost::filesystem::path& archive_path);

    // BBS: restore
    std::vector<size_t> load_files(const std::vector<boost::filesystem::path>& input_files, LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig,  bool ask_multi = false);
    // To be called when providing a list of files to the GUI slic3r on command line.
    std::vector<size_t> load_files(const std::vector<std::string>& input_files, LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig,  bool ask_multi = false);
    // to be called on drag and drop
    bool load_same_type_files(const wxArrayString &filenames);
    bool load_files(const wxArrayString& filenames);

    const wxString& get_last_loaded_gcode() const { return m_last_loaded_gcode; }
    const fs::path& get_last_loaded_3mf() const { return m_last_loaded_3mf; }
    AuxiliariesInfo& get_auxiliaries_info() { return m_auxiliaries_info;}

    void update(bool conside_update_flag = false, bool force_background_processing_update = false);
    //BBS
    void object_list_changed();

    // Get the worker handling the UI jobs (arrange, fill bed, etc...)
    // Here is an example of starting up an ad-hoc job:
    //    queue_job(
    //        get_ui_job_worker(),
    //        [](Job::Ctl &ctl) {
    //            // Executed in the worker thread
    //
    //            CursorSetterRAII cursor_setter{ctl};
    //            std::string msg = "Running";
    //
    //            ctl.update_status(0, msg);
    //            for (int i = 0; i < 100; i++) {
    //                usleep(100000);
    //                if (ctl.was_canceled()) break;
    //                ctl.update_status(i + 1, msg);
    //            }
    //            ctl.update_status(100, msg);
    //        },
    //        [](bool, std::exception_ptr &e) {
    //            // Executed in UI thread after the work is done
    //
    //            try {
    //                if (e) std::rethrow_exception(e);
    //            } catch (std::exception &e) {
    //                BOOST_LOG_TRIVIAL(error) << e.what();
    //            }
    //            e = nullptr;
    //        });
    // This would result in quick run of the progress indicator notification
    // from 0 to 100. Use replace_job() instead of queue_job() to cancel all
    // pending jobs.
    Worker& get_ui_job_worker();
    const Worker & get_ui_job_worker() const;

    void select_view(const std::string& direction);
    //BBS: add no_slice logic
    void select_view_3D(const std::string& name, bool no_slice = true);
    void select_brim_ears();
    void select_ai_cloud_service();

    void reload_paint_after_background_process_apply();
    bool is_preview_shown() const;
    bool is_preview_loaded() const;
    bool is_view3D_shown() const;

    bool are_view3D_labels_shown() const;
    void show_view3D_labels(bool show);

    bool is_view3D_overhang_shown() const;
    void show_view3D_overhang(bool show);

    bool is_sidebar_enabled() const;
    void enable_sidebar(bool enabled);
    bool is_sidebar_collapsed() const;
    void collapse_sidebar(bool collapse);
    Sidebar::DockingState get_sidebar_docking_state() const;

    void reset_window_layout();
    // Describes a completed native import; independent of chat and file extension.
    struct AIImportContext {
        enum class Kind { None, Model, Project };
        Kind kind{Kind::None};
        size_t revision{0};
        std::vector<std::string> object_uids;
    };
    const AIImportContext& get_ai_import_context() const;
    void set_ai_sidebar_visible(bool visible);
    // Move the existing dock to a page with a horizontal sizer; nullptr restores it to the scene.
    void set_ai_sidebar_host(wxWindow* host = nullptr);
    bool is_ai_sidebar_visible() const;
    std::pair<int, int> get_prepare_toolbar_edges(const wxWindow& canvas) const;
    bool isSliceAll() const;

    // Called after the Preferences dialog is closed and the program settings are saved.
    // Update the UI based on the current preferences.
    void update_ui_from_settings();

    //BBS
    void select_curr_plate_all();
    void remove_curr_plate_all();

    void select_all();
    void deselect_all();
    void exit_gizmo();
    // Returns true when conversion owns this action; resume only after the
    // current painter has published its Model data and closed successfully.
    bool defer_gizmo_action(std::function<void()> continuation, bool require_closed = false);
    void remove(size_t obj_idx);
    void reset(bool apply_presets_change = false);
    void reset_with_confirm();
    //BBS: return int for various result
    int close_with_confirm(std::function<bool(bool yes_or_no)> second_check = nullptr); // BBS close project
    //BBS: trigger a restore project event
    void trigger_restore_project(int skip_confirm = 0);
    bool delete_object_from_model(size_t obj_idx, bool refresh_immediately = true); // BBS support refresh immediately
    void delete_all_objects_from_model(); //BBS delete all objects from model
    void set_selected_visible(bool visible);
    void remove_selected();
    void increase_instances(size_t num = 1);
    void decrease_instances(size_t num = 1);
    void set_number_of_copies(/*size_t num*/);
    void fill_bed_with_instances();
    bool is_selection_empty() const;
    void scale_selection_to_fit_print_volume();
    void convert_unit(ConversionType conv_type);
    // BBS: replace z with plane_points
    void cut(size_t obj_idx, size_t instance_idx, std::array<Vec3d, 4> plane_points, ModelObjectCutAttributes attributes);

    // BBS: segment model with CGAL
    void segment(size_t obj_idx, size_t instance_idx, double smoothing_alpha=0.5, int segment_number=5);
    void apply_cut_object_to_model(size_t init_obj_idx, const ModelObjectPtrs& cut_objects);
    void merge(size_t obj_idx, std::vector<int> &vol_indeces);

    void send_to_printer(bool isall = false);
    bool send_to_local_net_printer(bool isall = false, bool skip_safety_confirm = false);
    void send_script_to_printer_dialog(const std::string& strJS);
    void upload_3mf(bool isall = false);
    void upload_gcode(bool isall = false);
    void export_gcode(bool prefer_removable);
    void export_gcode_3mf(bool export_all = false);
    int export_gcode_3mf_headless(const fs::path& output_path_in, bool export_all, std::string& err); // Creality
    void send_gcode_finish(wxString name);
    void export_core_3mf(wxString requested_path = {});
    void export_cxprj();
    static TriangleMesh combine_mesh_fff(const ModelObject& mo, int instance_id, std::function<void(const std::string&)> notify_func = {});
    void export_stl(bool extended = false, bool selection_only = false, bool multi_stls = false, bool get_obj_name_idx_is_zero = false);
    //BBS: remove amf
    //void export_amf();
    //BBS add extra param for exporting 3mf silence
    // BBS: backup
    int export_3mf(const boost::filesystem::path& output_path = boost::filesystem::path(), SaveStrategy strategy = SaveStrategy::Default, int export_plate_idx = -1, Export3mfProgressFn proFn = nullptr, En3mfType type_3mf = En3mfType::From_Creality);

    //BBS
    void publish_project();

    void reload_from_disk();
    void replace_with_stl();
    void reload_all_from_disk();
    bool has_toolpaths_to_export() const;
    void export_toolpaths_to_obj() const;
    void close_checked_3rd_filament_vendor_tip();
    void check_filament_vendor_for_models();
    void reslice();
    void restore_belt_trans();
    void update_belt_trans();
    void add_belt_support();
    void remove_belt_support();
    void record_slice_preset(std::string action);
    void reslice_SLA_supports(const ModelObject &object, bool postpone_error_messages = false);
    void reslice_SLA_hollowing(const ModelObject &object, bool postpone_error_messages = false);
    void reslice_SLA_until_step(SLAPrintObjectStep step, const ModelObject &object, bool postpone_error_messages = false);

    void clear_before_change_mesh(int obj_idx,bool simplify=false);
    void changed_mesh(int obj_idx);

    void changed_object(ModelObject &object);
    void changed_object(int obj_idx);
    void changed_objects(const std::vector<size_t>& object_idxs);
    wxString get_zaa_ui_conflict_message(const ZaaUiNormalizationRequest& request,
                                         const ModelObjectPtrs& scoped_objects,
                                         const DynamicPrintConfig* changed_config = nullptr,
                                         bool* conflict_unresolvable = nullptr,
                                         bool spiral_already_enabled = false);
    bool apply_zaa_ui_normalization(const ZaaUiNormalizationRequest& request, const ModelObjectPtrs& scoped_objects,
                                    DynamicPrintConfig* changed_config, bool snapshot_already_taken,
                                    bool* changed_feature_rejected = nullptr,
                                    bool conflict_already_confirmed = false);
    // Serialize modal confirmation and mutation phases across Global/Object/Plate.
    // The transaction owner distinguishes a harmless duplicate field callback
    // from a competing enable queued by wxWidgets' nested modal event loop.
    bool try_begin_zaa_ui_normalization(const std::string& changed_key, ZaaUiChangeScope scope,
                                        const DynamicPrintConfig* changed_config);
    void end_zaa_ui_normalization();
    bool is_zaa_ui_normalization_in_progress() const;
    ZaaUiReentryAction get_zaa_ui_reentry_action(const std::string& changed_key, ZaaUiChangeScope scope,
                                                  bool changed_feature_enabled) const;
    void schedule_background_process(bool schedule = true);
    bool is_background_process_update_scheduled() const;
    void suppress_background_process(const bool stop_background_process) ;
    /* -1: send current gcode if not specified
     * -2: send all gcode to target machine */
    int send_gcode(int plate_idx = -1, Export3mfProgressFn proFn = nullptr);
    void send_gcode_legacy(int plate_idx = -1, Export3mfProgressFn proFn = nullptr, bool use_3mf = false);
    void send_gcode_to_fluidd(int plate_idx = -1, Export3mfProgressFn proFn = nullptr, bool use_3mf = false);
    int export_config_3mf(int plate_idx = -1, Export3mfProgressFn proFn = nullptr);
    //BBS jump to nonitor after print job finished
    void send_calibration_job_finished(wxCommandEvent &evt);
    void print_job_finished(wxCommandEvent &evt);
    void send_job_finished(wxCommandEvent& evt);
    void publish_job_finished(wxCommandEvent& evt);
    void open_platesettings_dialog(wxCommandEvent& evt);
    void on_change_color_mode(SimpleEvent& evt);
	void eject_drive();

    void check_object_need_repair(int obj_idx, const wxString& op_name = wxEmptyString);
    void check_object_need_repair(int obj_idx, const wxString& op_name, PaintReprojectRefinement refinement);

    void take_snapshot(const std::string &snapshot_name);
    //void take_snapshot(const wxString &snapshot_name);
    void take_snapshot(const std::string &snapshot_name, UndoRedo::SnapshotType snapshot_type);
    //void take_snapshot(const wxString &snapshot_name, UndoRedo::SnapshotType snapshot_type);
    size_t get_active_snapshot_time();
    void undo();
    void redo();
    void undo_to(int selection);
    void redo_to(int selection);
    void   undo_redo_to(size_t time_to_load);
    bool undo_redo_string_getter(const bool is_undo, int idx, const char** out_text);
    void undo_redo_topmost_string_getter(const bool is_undo, std::string& out_text);
    bool gpu_paint_history_crosses_application_boundary(size_t source, size_t target) const;
    // Available only inside the actual application Undo/Redo restore scope.
    bool gpu_paint_imported_snapshot_navigation(uint64_t project, uint64_t object, uint64_t volume,
        GpuPaintApplicationHistoryNavigation& navigation,
        std::shared_ptr<GpuPaintCanonicalStoreOwner>& seed) const;
    int update_print_required_data(Slic3r::DynamicPrintConfig config, Slic3r::Model model, Slic3r::PlateDataPtrs plate_data_list, std::string file_name, std::string file_path);
    bool search_string_getter(int idx, const char** label, const char** tooltip);
    // For the memory statistics.
    const Slic3r::UndoRedo::Stack& undo_redo_stack_main() const;
    bool is_assemble_undo_stack_active() const;
    // Pure active-stack metadata access; no snapshot loading or navigation.
    const Slic3r::UndoRedo::Stack& undo_redo_stack_active() const;
    GpuPaintProjectSave& gpu_paint_project_save();
    // Manual saves only. Prompts are deferred until the paint input lock is released.
    void offer_paint_recovery_copy(const wxString& requested = wxEmptyString);
    bool gpu_paint_preparation_pending() const;
    bool is_plater_dirty() const;
    void restore_gpu_paint_preparation_history(Slic3r::UndoRedo::Stack& checkpoint, bool dirty);
    void clear_undo_redo_stack_main();
    // Enter / leave the Gizmos specific Undo / Redo stack. To be used by the SLA support point editing gizmo.
    void enter_gizmos_stack();
    // BBS: return false if not changed
    bool leave_gizmos_stack();

    void on_filaments_change(size_t extruders_count, int deleted_filament_id = -1, bool persist_changes = true);

    // Apply one authoritative old->new N+M+T runtime namespace transaction to
    // every model, plate, structured-event, and live print-config reference.
    bool apply_runtime_filament_id_remap(const std::vector<unsigned int> &remap,
        const SurfacePaintPhysicalPaletteAppend &palette_append = {}, bool *roles_changed = nullptr);

    // Replace model assignments of one physical color with a physical filament
    // or public mixture. IDs are 1-based; palette entries and recipes stay intact.
    void replace_filament_on_model(unsigned int from_id, unsigned int to_id);

    void on_filaments_delete(size_t extruders_count, size_t filament_id, int replace_filament_id = -1);
    bool gpu_paint_legacy_annotation_consumer_admitted();
    bool recover_gpu_paint_history_before_entry();
    bool can_change_gpu_paint_mode();
    bool change_gpu_paint_mode(bool enabled, wxWindow* dialog_parent, wxString& error);
    bool gpu_paint_filament_change_admitted();
    // BBS
    void on_bed_type_change(BedType bed_type);
    bool update_filament_colors_in_full_config();
    void config_change_notification(const DynamicPrintConfig &config, const std::string& key);
    void on_config_change(const DynamicPrintConfig &config);
    // Backend entry points for the diameter-mode UI; source changes are transactional.
    void refresh_nozzle_configuration(const DynamicPrintConfig *validated_config = nullptr);
    bool set_nozzle_diameter_mode(bool multi, const std::string &single_diameter = {}, const std::string &printer_name = {},
                                  const std::vector<NozzleVariantInfo> *physical_nozzles = nullptr);
    bool set_filament_nozzle_variant(size_t filament, const NozzleVariantInfo &variant);
    void force_filament_colors_update();
    void force_print_bed_update();
    // On activating the parent window.
    void on_activate();
    std::vector<std::string> get_extruder_colors_from_plater_config(const GCodeProcessorResult* const result = nullptr) const;
    std::vector<std::string> get_colors_for_color_print(const GCodeProcessorResult* const result = nullptr) const;

    void update_menus();
    // BBS
    //void show_action_buttons(const bool is_ready_to_slice) const;

    wxString get_project_filename(const wxString& extension = wxEmptyString) const;
    wxString get_export_gcode_filename(const wxString& extension = wxEmptyString, bool only_filename = false, bool export_all = false) const;
    void set_project_filename(const wxString& filename);
    void update_print_error_info(int code, std::string msg, std::string extra);

    bool is_export_gcode_scheduled() const;

    const Selection& get_selection() const;
    int get_selected_object_idx();
    bool is_single_full_object_selection() const;
    GLCanvas3D* canvas3D();
    const GLCanvas3D * canvas3D() const;
    GLCanvas3D* get_current_canvas3D(bool exclude_preview = false);
    GLCanvas3D* get_view3D_canvas3D();
    GLCanvas3D* get_preview_canvas3D();
    GLCanvas3D* get_assmeble_canvas3D();
    wxWindow* get_assemble_wxglcanvas();
    bool is_allow_x_ray_in_assembly();
    wxWindow* get_select_machine_dialog();
    View3D*  get_vew3D();
    void reset_scene_filament_source_snapshot();
    bool capture_scene_filament_source_snapshot_if_needed();
    void rebaseline_scene_filament_source_snapshot();
    nlohmann::json get_scene_filament_source_snapshot() const;
    bool has_scene_filament_source_snapshot() const;

    bool import_downloaded_models(const std::vector<boost::filesystem::path>& files);
    void arrange();
    void orient();
    void find_new_position(const ModelInstancePtrs  &instances);
    void arrange_loaded_object_to_new_position(ModelInstance* new_instance,const std::vector<ModelInstance*>& ignore_insts = std::vector <ModelInstance*>());
    //BBS: add job state related functions
    void set_prepare_state(int state);
    int get_prepare_state();
    //BBS: add print job releated functions
    void get_print_job_data(PrintPrepareData* data);
    int get_send_calibration_finished_event();
    int get_print_finished_event();
    int get_send_finished_event();
    int get_publish_finished_event();

    void set_current_canvas_as_dirty();
    void unbind_canvas_event_handlers();
    void reset_canvas_volumes();

    PrinterTechnology   printer_technology() const;
    const DynamicPrintConfig * config() const;
    bool                set_printer_technology(PrinterTechnology printer_technology);

    //BBS
    void cut_selection_to_clipboard();

    void copy_selection_to_clipboard();
    void paste_from_clipboard();
    //BBS: add clone logic
    void clone_selection();
    void center_selection();

    void search(bool plater_is_active, Preset::Type  type, wxWindow *tag, TextInput *etag, wxWindow *stag);
    void mirror(Axis axis);
    void split_object();
    void split_volume();
    void optimize_rotation();
    void close_support_manual_hint();
    void OnSupportManualHintUpdate(wxCommandEvent& e);
    bool has_painted_support_on_current_plate();
    void update_support_manual_hint_by_type(SupportType st_new);
    bool selection_has_support_painted();
    // find all empty cells on the plate and won't overlap with exclusion areas
    static std::vector<Vec2f> get_empty_cells(const Vec2f step);

    //BBS:
    void fill_color(int extruder_id);

    bool can_delete() const;
    bool can_delete_all() const;
    bool can_add_model() const;
    bool can_add_plate() const;
    bool can_delete_plate() const;
    bool can_increase_instances() const;
    bool can_decrease_instances() const;
    bool can_set_instance_to_object() const;
    bool can_fix_through_netfabb() const;
    bool can_simplify() const;
    bool can_split_to_objects() const;
    bool can_split_to_volumes() const;
    bool can_arrange() const;
    //BBS
    bool can_cut_to_clipboard() const;
    bool can_layers_editing() const;
    bool can_paste_from_clipboard() const;
    bool can_copy_to_clipboard() const;
    bool can_undo() const;
    bool can_redo() const;
    bool can_reload_from_disk() const;
    bool can_replace_with_stl() const;
    bool can_mirror() const;
    bool can_split(bool to_objects) const;
#if ENABLE_ENHANCED_PRINT_VOLUME_FIT
    bool can_scale_to_print_volume() const;
#endif // ENABLE_ENHANCED_PRINT_VOLUME_FIT

    //BBS:
    bool can_fillcolor() const;
    bool has_assmeble_view() const;

    void msw_rescale();
    void sys_color_changed();

    // BBS
#if 0
    bool init_view_toolbar();
    void enable_view_toolbar(bool enable);
#endif

    bool init_collapse_toolbar();
    bool init_process_toolbar();
    void update_mode(const int mode = -1);

    const Camera& get_camera() const;
    Camera& get_camera();

    std::map<int, int> m_bed_type_list_creality;
    void               set_bed_type_list(std::map<int, int>& bed_type_list);
    int                get_bed_type_list(int index);
    int                get_bed_type_list_second(int index);
    BoundingBoxf3      get_bed_extended_bounding_box();

    // Creality: get picture from gcode
    std::string get_gcode_picture_path();
    ThumbnailData get_gcode_thumbnail();

    //BBS: partplate list related functions
    PartPlateList& get_partplate_list();
    std::shared_ptr<const WipeTowerPreview> request_wipe_tower_preview(int plate_index, WipeTowerPreviewInput input, bool for_shell = false);
    void validate_current_plate(bool& model_fits, bool& validate_error);
    bool is_tower_validation_pending() const;
    //BBS: select the plate by index
    int select_plate(int plate_index, bool need_slice = false);
    //BBS: update progress result
    bool apply_background_progress();
    //BBS: select the plate by hover_id
    int select_plate_by_hover_id(int hover_id, bool right_click = false, bool isModidyPlateName = false);
    //BBS: delete the plate, index= -1 means the current plate
    int delete_plate(int plate_index = -1);
    bool can_delete_plate_pause() const;
    void delete_plate_pause();
    //BBS: select the sliced plate by index
    int select_sliced_plate(int plate_index);
    //BBS: set bed positions
    void set_bed_position(Vec2d& pos);
    //BBS: is the background process slicing currently
    bool is_background_process_slicing() const;
    bool export_gcode_to_path(const fs::path& output_path, bool output_path_on_removable_media);
    bool cancel_background_slicing();
    //BBS: update slicing context
    void update_slicing_context_to_current_partplate();
    //BBS: show object info
    void show_object_info();
    //BBS
    bool show_publish_dialog(bool show = true);
    //BBS: post process string object exception strings by warning types
    void post_process_string_object_exception(StringObjectException &err);

#if ENABLE_ENVIRONMENT_MAP
    void init_environment_texture();
    unsigned int get_environment_texture_id() const;
#endif // ENABLE_ENVIRONMENT_MAP

    const BuildVolume& build_volume() const;

    // BBS
    //const GLToolbar& get_view_toolbar() const;
    //GLToolbar& get_view_toolbar();

    const CollapseBar::GLToolbar& get_collapse_toolbar() const;
    CollapseBar::GLToolbar& get_collapse_toolbar();

	const ProcessBar::GLToolbar& get_process_toolbar() const;
	ProcessBar::GLToolbar& get_process_toolbar();

    void update_preview_bottom_toolbar();
    void update_preview_moves_slider();
    void enable_preview_moves_slider(bool enable);

#if 0
    void update_partplate();
#endif

    void reset_gcode_toolpaths();
    void reset_last_loaded_gcode() { m_last_loaded_gcode = ""; }
    void invalid_slice_result_need_reslice();
    const Mouse3DController& get_mouse3d_controller() const;
    Mouse3DController& get_mouse3d_controller();

    //BBS: add bed exclude area
	void set_bed_shape() const;
    void set_bed_shape(const Pointfs& shape, const Pointfs& exclude_area, const double printable_height, const std::string& custom_texture, const std::string& custom_model, bool force_as_custom = false) const;
    //Creality: set gcode bed shape
    void set_gcode_bed_shape(const Pointfs& shape, const Pointfs& exclude_area, const double printable_height, const Preset& preset) const;

	const NotificationManager* get_notification_manager() const;
	NotificationManager* get_notification_manager();
    DailyTipsWindow* get_dailytips() const;
    //BBS: show message in status bar
    void show_status_message(std::string s);

    void init_notification_manager();

    void bring_instance_forward();

    bool need_update() const;
    void set_need_update(bool need_update);

    void select_bed_type(const std::string& bed_type_name);

    void show_send_localnet_printer_dlg(bool show = true);
    void create_send_to_printer_dlg();

    // ROII wrapper for suppressing the Undo / Redo snapshot to be taken.
	class SuppressSnapshots
	{
	public:
		SuppressSnapshots(Plater *plater) : m_plater(plater)
		{
			m_plater->suppress_snapshots();
		}
		~SuppressSnapshots()
		{
			m_plater->allow_snapshots();
		}
	private:
		Plater *m_plater;
	};

    // RAII wrapper for taking an Undo / Redo snapshot while disabling the snapshot taking by the methods called from inside this snapshot.
	class TakeSnapshot
	{
	public:
        TakeSnapshot(Plater *plater, const std::string &snapshot_name) : m_plater(plater)
        {
			m_plater->take_snapshot(snapshot_name);
			m_plater->suppress_snapshots();
		}
		/*TakeSnapshot(Plater *plater, const wxString &snapshot_name) : m_plater(plater)
		{
			m_plater->take_snapshot(snapshot_name);
			m_plater->suppress_snapshots();
		}*/
        TakeSnapshot(Plater* plater, const std::string& snapshot_name, UndoRedo::SnapshotType snapshot_type) : m_plater(plater)
        {
            m_plater->take_snapshot(snapshot_name, snapshot_type);
            m_plater->suppress_snapshots();
        }
        /*TakeSnapshot(Plater *plater, const wxString &snapshot_name, UndoRedo::SnapshotType snapshot_type) : m_plater(plater)
        {
            m_plater->take_snapshot(snapshot_name, snapshot_type);
            m_plater->suppress_snapshots();
        }*/

		~TakeSnapshot()
		{
			m_plater->allow_snapshots();
		}
	private:
		Plater *m_plater;
	};

    // BBS: limit to single snapshot taking by the methods called from inside
    // this snapshot.
    class SingleSnapshot
    {
    public:
        SingleSnapshot(Plater *plater) : m_plater(plater)
        {
            m_plater->single_snapshots_enter(this);
        }

        ~SingleSnapshot() { m_plater->single_snapshots_leave(this); }

        bool check(bool modify)
        {
            if (token && (this->modify || !modify)) return false;
            token = true;
            this->modify = modify;
            return true;
        }

    private:
        Plater *m_plater;
        bool    token = false;
        bool    modify = false;
    };

    bool inside_snapshot_capture();

    void toggle_render_statistic_dialog();
    bool is_render_statistic_dialog_visible() const;

    void toggle_show_wireframe();
    bool is_show_wireframe() const;
    void enable_wireframe(bool status);
    bool is_wireframe_enabled() const;

	// Wrapper around wxWindow::PopupMenu to suppress error messages popping out while tracking the popup menu.
	bool PopupMenu(wxMenu *menu, const wxPoint& pos = wxDefaultPosition);
    bool PopupMenu(wxMenu *menu, int x, int y) { return this->PopupMenu(menu, wxPoint(x, y)); }

    //BBS: add popup logic for table object
    bool PopupObjectTable(int object_id, int volume_id, const wxPoint& position);
    //BBS: popup selection at default position
    bool PopupObjectTableBySelection();

    // get same Plater/ObjectList menus
    wxMenu* plate_menu();
    wxMenu* object_menu();
    wxMenu* part_menu();
    wxMenu* text_part_menu();
    wxMenu* svg_part_menu();
    wxMenu* sla_object_menu();
    wxMenu* default_menu();
    wxMenu* instance_menu();
    wxMenu* layer_menu();
    wxMenu* multi_selection_menu();
    wxMenu* assemble_object_menu();
    wxMenu* assemble_part_menu();
    wxMenu* assemble_multi_selection_menu();
    wxMenu*     filament_action_menu(int active_filament_menu_id);
    int     GetPlateIndexByRightMenuInLeftUI();
    void    SetPlateIndexByRightMenuInLeftUI(int);
    static bool has_illegal_filename_characters(const wxString& name);
    static bool has_illegal_filename_characters(const std::string& name);
    static void show_illegal_characters_warning(wxWindow* parent);

    std::string get_preview_only_filename() { return m_preview_only_filename; };

    bool last_arrange_job_is_finished()
    {
        bool prevRunning = false;
        return m_arrange_running.compare_exchange_strong(prevRunning, true);
    };
    std::atomic<bool> m_arrange_running{false};

private:
    struct priv;
    std::unique_ptr<priv> p;

    int save_project_nogcode_to(const wxString& filename, En3mfType type_3mf);
    int export_core_3mf_to(const wxString& path);

    // Set true during PopupMenu() tracking to suppress immediate error message boxes.
    // The error messages are collected to m_tracking_popup_menu_error_message instead and these error messages
    // are shown after the pop-up dialog closes.
    bool 	 m_tracking_popup_menu = false;
    wxString m_tracking_popup_menu_error_message;

    wxString m_last_loaded_gcode;
    //BBS: add only gcode mode
    bool m_only_gcode { false };
    bool m_exported_file { false };
    bool skip_thumbnail_invalid { false };
    bool m_loading_project { false };
    std::string m_preview_only_filename; // UTF-8, like other std::string file paths.
    int m_valid_plates_count { 0 };

    bool m_isLoadingGCode{false};
    fs::path m_last_loaded_3mf;

    //Auxiliaries directories info from 3mf
    AuxiliariesInfo m_auxiliaries_info;

    void     reset_last_loaded_3mf();
    void suppress_snapshots();
    void allow_snapshots();
    // BBS: single snapshot
    void single_snapshots_enter(SingleSnapshot *single);
    void single_snapshots_leave(SingleSnapshot *single);
    // BBS: add project slice related functions
    bool try_validate_current_plate(bool& model_fits, bool& validate_error);
    int start_next_slice();
    void continue_reslice(std::chrono::steady_clock::time_point reslice_started_at,
                          std::chrono::steady_clock::time_point update_background_started_at);
    void abort_preflight_timing(std::chrono::steady_clock::time_point reslice_started_at, const char* reason);

    bool _calib_pa_pattern(const Calib_Params& params);
    void _calib_pa_tower(const Calib_Params& params);
    void _calib_pa_select_added_objects();

    void cut_horizontal(size_t obj_idx, size_t instance_idx, double z, ModelObjectCutAttributes attributes);
    void save_the_popup_successfully(const string& strPath);

    void apply_config_change(const DynamicPrintConfig &config, bool invalidate_slices);
    void invalidate_slice_results_and_update(bool force_background_processing_update);

    friend class SuppressBackgroundProcessingUpdate;
    friend class PlaterDropTarget;
    std::time_t m_startTime;

    struct BeltSupportSignature {
        size_t config_hash { 0 };
        size_t geom_hash   { 0 };
    };
    std::unordered_map<size_t, BeltSupportSignature> m_belt_support_cache;
};

class SuppressBackgroundProcessingUpdate
{
public:
    SuppressBackgroundProcessingUpdate();
    ~SuppressBackgroundProcessingUpdate();
private:
    bool m_was_scheduled;
};
std::string      check_boolean_possible(const std::vector<const ModelVolume *> &volumes, csg::BooleanFailReason& fail_reason);
std::vector<int> get_min_flush_volumes(const DynamicPrintConfig& full_config, size_t physical_nozzle_id = 0);
bool             sync_skeleton_flush_matrix_to_filaments(DynamicConfig& project_config, const std::vector<std::string>& extruder_colours, int deleted_filament_id = -1);
} // namespace GUI
} // namespace Slic3r

#endif
