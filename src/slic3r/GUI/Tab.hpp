#ifndef slic3r_Tab_hpp_
#define slic3r_Tab_hpp_

//	 The "Expert" tab at the right of the main tabbed window.
//
//	 This file implements following packages:
//	   Slic3r::GUI::Tab;
//	       Slic3r::GUI::Tab::Print;
//	       Slic3r::GUI::Tab::Filament;
//	       Slic3r::GUI::Tab::Printer;
//	   Slic3r::GUI::Tab::Page
//	       - Option page: For example, the Slic3r::GUI::Tab::Print has option pages "Layers and perimeters", "Infill", "Skirt and brim" ...
//	   Slic3r::GUI::SavePresetWindow
//	       - Dialog to select a new preset name to store the configuration.
//	   Slic3r::GUI::Tab::Preset;
//	       - Single preset item: name, file is default or external.

#include <optional>
#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/notebook.h>
#include <wx/listbook.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/bmpcbox.h>
#include <wx/bmpbuttn.h>
#include <wx/treectrl.h>
#include <wx/imaglist.h>

#include <map>
#include <vector>
#include <memory>
#include <utility>

//#include "BedShapeDialog.hpp"
#include "Event.hpp"
#include "wxExtensions.hpp"
#include "ConfigManipulation.hpp"
#include "PrimeTowerOptions.hpp"
#include "OptionsGroup.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/FDM/WipeTowerPolicy.hpp"
#include "libslic3r/ObjectID.hpp"
//BBS: GUI refactor
#include "Notebook.hpp"
#include "ParamsPanel.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/ComboBox.hpp"
#include "libslic3r/AppConfig.hpp"

class TabCtrl;
class Label;
class Button;
class MultiSwitchBoard;

class HoverBorderIcon;class wxDataViewTreeCtrl;

namespace Slic3r {

class ModelConfig;
class ModelObject;
class ObjectBase;
class Preset;

namespace GUI {

class TabPresetComboBox;
class OG_CustomCtrl;

// Single Tab page containing a{ vsizer } of{ optgroups }
// package Slic3r::GUI::Tab::Page;
using ConfigOptionsGroupShp = std::shared_ptr<ConfigOptionsGroup>;
class Page: public std::enable_shared_from_this<Page>
{
	//BBS: GUI refactor
	wxPanel*		m_tab_owner;
	wxWindow*		m_parent;
	wxString		m_title;
	size_t			m_iconID;
	wxBoxSizer*		m_vsizer;
	// BBS: new layout
	wxStaticText*	m_page_title;
    bool            m_show = true;
public:
	//BBS: GUI refactor
    Page(wxWindow* parent, const wxString& title, int iconID, wxPanel* tab_owner);
	~Page();

	bool				m_is_modified_values{ false };
	bool				m_is_nonsys_values{ true };
	// BBS
    bool            m_split_multi_line      = false;
    bool            m_option_label_at_right = false;

public:
	std::vector <ConfigOptionsGroupShp> m_optgroups;
	DynamicPrintConfig* m_config;

	wxBoxSizer*	vsizer() const { return m_vsizer; }
	wxWindow*	parent() const { return m_parent; }
	const wxString&	title()	 const { return m_title; }
	size_t		iconID() const { return m_iconID; }
	void		set_config(DynamicPrintConfig* config_in) { m_config = config_in; }
	void		reload_config();
    void        update_visibility(ConfigOptionMode mode, bool update_contolls_visibility);
    void        activate(ConfigOptionMode mode, std::function<void()> throw_if_canceled);
    void        clear();
    void        msw_rescale();
    void        sys_color_changed();
    void        refresh();
	Field*		get_field(const t_config_option_key& opt_key, int opt_index = -1) const;
    Line *      get_line(const t_config_option_key &opt_key);
	bool		set_value(const t_config_option_key& opt_key, const boost::any& value);
	// BBS. Add is_extruder_og parameter.
	ConfigOptionsGroupShp	new_optgroup(const wxString& title, const wxString& icon = wxEmptyString, int noncommon_label_width = -1, bool is_extruder_og = false);
	const ConfigOptionsGroupShp	get_optgroup(const wxString& title) const;

	bool		set_item_colour(const wxColour *clr) {
		if (m_item_color != clr) {
			m_item_color = clr;
			return true;
		}
		return false;
	}

	const wxColour	get_item_colour() {
			return *m_item_color;
	}
    bool get_show() const { return m_show; }

protected:
	// Color of TreeCtrlItem. The wxColour will be updated only if the new wxColour pointer differs from the currently rendered one.
	const wxColour*		m_item_color;
};


using PageShp = std::shared_ptr<Page>;
class Tab: public wxPanel
{
	//BBS: GUI refactor
protected:
	ParamsPanel*		m_parent;
/*#ifdef __WXOSX__
	wxPanel*			m_tmp_panel;
	int					m_size_move = -1;
#endif // __WXOSX__*/

    Preset::Type        m_type;
	std::string			m_name;
	const wxString		m_title;
	TabPresetComboBox*	m_presets_choice { nullptr };

	//BBS: GUI refactor
	wxPanel*			m_top_panel;
	wxStaticText* m_static_title;
    bool m_preset_editor_search_open = false;
    wxPanel* m_preset_filters = nullptr;
    TabPresetComboBox* m_wcb_choiceVendor = nullptr;
    TabPresetComboBox* m_wcb_choicePrintType = nullptr;
    void create_preset_filters(const wxString& second_label);
    void rescale_preset_filters();
	wxBoxSizer* m_main_sizer;
	wxBoxSizer* m_top_sizer;
	wxBoxSizer* m_top_left_sizer;
	wxGridSizer* m_top_right_sizer;
	wxBoxSizer* m_select_sizer;
	wxBoxSizer* m_tree_sizer;
	wxBoxSizer* m_process_variant_sizer {nullptr};
	MultiSwitchBoard* m_process_variant_switch {nullptr};
	int m_process_variant_selection {0};

	ScalableButton*		m_btn_compare_preset;
	HoverBorderIcon*		m_btn_save_preset;
	HoverBorderIcon*		m_btn_delete_preset;
	//ScalableButton*		m_btn_edit_ph_printer {nullptr};
	//ScalableButton*		m_btn_hide_incompatible_presets;
	//wxBoxSizer*			m_hsizer;
	//wxBoxSizer*			m_left_sizer;
	TabCtrl*			m_tabctrl;
	wxImageList*		m_icons;

	wxScrolledWindow*	m_page_view {nullptr};
	//wxBoxSizer*			m_page_sizer {nullptr};

    //ModeSizer*			m_mode_sizer {nullptr};

   	struct PresetDependencies {
		Preset::Type type	  = Preset::TYPE_INVALID;
		wxCheckBox 	*checkbox = nullptr;
		ScalableButton 	*btn  = nullptr;
		std::string  key_list; // "compatible_printers"
		std::string  key_condition;
		wxString     dialog_title;
		wxString     dialog_label;
	};
	PresetDependencies 	m_compatible_printers;
	PresetDependencies 	m_compatible_prints;

    /* Indicates, that default preset or preset inherited from default is selected
     * This value is used for a options color updating
     * (use green color only for options, which values are equal to system values)
     */
    bool                    m_is_default_preset {false};

	// just be used for edit filament dialog
    bool m_just_edit{false};

	wxWindow*			m_undo_btn{nullptr};
    void create_preset_undo_button();
	ScalableButton*			m_undo_to_sys_btn;
	//ScalableButton*			m_question_btn;
	HoverBorderIcon*			m_btn_search;
    StaticBox *				m_search_item;
    TextInput *				m_search_input;

	// Cached bitmaps.
	// A "flag" icon to be displayned next to the preset name in the Tab's combo box.
	ScalableBitmap			m_bmp_show_incompatible_presets;
	ScalableBitmap			m_bmp_hide_incompatible_presets;
	// Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
	ScalableBitmap 			m_bmp_value_lock;
	ScalableBitmap 			m_bmp_value_unlock;
	ScalableBitmap 			m_bmp_white_bullet;
	// The following bitmap points to either m_bmp_value_unlock or m_bmp_white_bullet, depending on whether the current preset has a parent preset.
	ScalableBitmap 		   *m_bmp_non_system;
	// Bitmaps to be shown on the "Undo user changes" button next to each input field.
	ScalableBitmap 			m_bmp_value_revert;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    ScalableBitmap 			m_bmp_edit_value;

    std::vector<ScalableButton*>	m_scaled_buttons = {};
    std::vector<ScalableBitmap*>	m_scaled_bitmaps = {};
    std::vector<ScalableBitmap>     m_scaled_icons_list = {};
	std::vector<HoverBorderIcon*>	m_hover_border_icons = {};

	// Colors for ui "decoration"
	wxColour			m_sys_label_clr;
	wxColour			m_modified_label_clr;
	wxColour			m_default_text_clr;

	// Tooltip text for reset buttons (for whole options group)
	wxString			m_ttg_value_lock;
	wxString			m_ttg_value_unlock;
	wxString			m_ttg_white_bullet_ns;
	// The following text points to either m_ttg_value_unlock or m_ttg_white_bullet_ns, depending on whether the current preset has a parent preset.
	wxString			*m_ttg_non_system;
	// Tooltip text to be shown on the "Undo user changes" button next to each input field.
	wxString			m_ttg_white_bullet;
	wxString			m_ttg_value_revert;

	// Tooltip text for reset buttons (for each option in group)
	wxString			m_tt_value_lock;
	wxString			m_tt_value_unlock;
	// The following text points to either m_tt_value_unlock or m_ttg_white_bullet_ns, depending on whether the current preset has a parent preset.
	wxString			*m_tt_non_system;
	// Tooltip text to be shown on the "Undo user changes" button next to each input field.
	wxString			m_tt_white_bullet;
	wxString			m_tt_value_revert;

	int					m_icon_count;
	std::map<std::string, size_t>	m_icon_index;		// Map from an icon file name to its index
	std::map<wxString, std::string>	m_category_icon;	// Map from a category name to an icon file name
	std::vector<PageShp>			m_pages;
	Page*				m_active_page {nullptr};
	wxSize				m_last_page_dpi;
	bool				m_disable_tree_sel_changed_event {false};
	bool				m_show_incompatible_presets;
	int					m_last_select_item = -1;

    std::vector<Preset::Type>	m_dependent_tabs;
	enum OptStatus { osSystemValue = 1, osInitValue = 2 };
	std::map<std::string, int>	m_options_list;
	int							m_opt_status_value = 0;

	bool				m_is_modified_values{ false };
	bool				m_is_nonsys_values{ true };
	bool				m_postpone_update_ui {false};

    void                set_type();

    int                 m_em_unit;
    // To avoid actions with no-completed Tab
    bool                m_completed { false };
    bool                m_page_tree_rebuild_deferred { false };
    ConfigOptionMode    m_mode = comAdvanced; // to correct first Tab update_visibility() set mode to Advanced

	struct Highlighter
	{
		void set_timer_owner(wxEvtHandler* owner, int timerid = wxID_ANY);
		void init(std::pair<OG_CustomCtrl*, bool*>);
		void init(wxWindow* window, bool* show_blink_ptr, bool highlight_foreground);
		void blink();
		void invalidate();

	private:
		wxWindow*		m_custom_ctrl	{nullptr};
		bool*			m_show_blink_ptr{nullptr};
		bool			m_highlight_foreground{false};
		wxColour		m_original_colour;
		int				m_blink_counter	{0};
	    wxTimer         m_timer;
	}
    m_highlighter;

	DynamicPrintConfig 	m_cache_config;
    std::optional<bool> m_cached_type_parameter_layout;
    LinkedOptionBackup m_no_wipe_printer_backup;
    std::string m_no_wipe_printer_name;
    std::string m_no_wipe_process_name;


	bool				m_page_switch_running = false;
	bool				m_page_switch_planned = false;

    bool				m_is_timelapse_wipe_tower_already_prompted = false;

public:
	PresetBundle*		m_preset_bundle;
	bool				m_show_btn_incompatible_presets = false;
	PresetCollection*	m_presets = nullptr;
	DynamicPrintConfig*	m_config;
	ogStaticText*		m_parent_preset_description_line = nullptr;
	ScalableButton*		m_detach_preset_btn	= nullptr;

	// map of option name -> wxColour (color of the colored label, associated with option)
    // Used for options which don't have corresponded field
	std::map<std::string, wxColour>	m_colored_Label_colors;

    // Counter for the updating (because of an update() function can have a recursive behavior):
    // 1. increase value from the very beginning of an update() function
    // 2. decrease value at the end of an update() function
    // 3. propagate changed configuration to the Plater when (m_update_cnt == 0) only
    int                 m_update_cnt = 0;

	SwitchButton *		m_mode_view = nullptr;
	int m_nPrintUnsavedChanges = -1;

public:
	// BBS
	Tab(ParamsPanel* parent, const wxString& title, Preset::Type type);

    ~Tab() {}

	wxWindow*	parent() const { return m_parent; }
	wxString	title()	 const { return m_title; }
	std::string	name()	 const { return m_presets->name(); }
    Preset::Type type()  const { return m_type; }
    // The tab is already constructed.
    bool 		completed() const { return m_completed; }
	virtual bool supports_printer_technology(const PrinterTechnology tech) const = 0;

	virtual void create_preset_tab();
    void        add_scaled_button(wxWindow* parent, ScalableButton** btn, const std::string& icon_name,
                                  const wxString& label = wxEmptyString,
                                  long style = wxBU_EXACTFIT | wxNO_BORDER);
	void        add_border_hover_icon(wxWindow* parent, HoverBorderIcon** btn, const std::string& icon_name, const wxSize& icon_size);
    void        add_scaled_bitmap(wxWindow* parent, ScalableBitmap& btn, const std::string& icon_name);
	void		update_ui_items_related_on_parent_preset(const Preset* selected_preset_parent);
    void         load_current_preset(Preset::Type trigger = Preset::Type::TYPE_INVALID);
    //BBS: reactive preset combo box
    void        reactive_preset_combo_box();
	void        rebuild_page_tree();
    void        defer_page_tree_rebuild() { m_page_tree_rebuild_deferred = true; }
    void        request_page_tree_rebuild();
    void        ensure_page_tree_rebuilt();
    void		update_btns_enabling();
    void		update_preset_choice();
	bool		isCurrent_reset_system();
    // Select a new preset, possibly delete the current one.
	bool		select_preset(std::string preset_name = "", bool delete_current = false, const std::string& last_selected_ph_printer_name = "",
                              bool force_select = false, bool* user_canceled = nullptr);
	bool		may_discard_current_dirty_preset(PresetCollection* presets = nullptr, const std::string& new_printer_name = "",
                                            bool no_transfer = false, std::vector<std::string>* switch_options = nullptr,
                                            bool* user_canceled = nullptr);

#if AUTO_CONVERT_3MF
    bool may_transfer_current_dirty_preset(PresetCollection*  presets          = nullptr,
                                           const std::string& new_printer_name = "",
                                           bool               no_transfer      = false,
                                           std::vector<std::string>* switch_options = nullptr);
#endif

    virtual void    clear_pages();
    virtual void    update_description_lines();
    virtual void    activate_selected_page(std::function<void()> throw_if_canceled);

	void		OnTreeSelChange(wxCommandEvent& event);
	void		OnKeyDown(wxKeyEvent& event);

	void		compare_preset();
	void		transfer_options(const std::string&name_from, const std::string&name_to, std::vector<std::string> options,
                                 const DynamicPrintConfig* source_printer = nullptr, const DynamicPrintConfig* target_printer = nullptr);
	//BBS: add project embedded preset relate logic
	void        save_preset(std::string name = std::string(), bool detach = false, bool save_to_project = false, bool from_input = false, std::string input_name = "", bool isSave = false);
	//void		save_preset(std::string name = std::string(), bool detach = false);

	// A filtered editor can supply the successor by name before deletion invalidates its rows.
	bool		delete_preset(const std::string& next_preset = {});
	void		toggle_show_hide_incompatible();
	void		update_show_hide_incompatible_button();
	void		update_ui_from_settings();
	void		update_label_colours();
	void		decorate();
    void        update_support_options_visibility();
	void		update_changed_ui();
	void		get_sys_and_mod_flags(const std::string& opt_key, bool& sys_page, bool& modified_page);
	void		update_changed_tree_ui();
	void		update_undo_buttons();

	void		on_roll_back_value(const bool to_sys = false);

	PageShp		add_options_page(const wxString& title, const std::string& icon, bool is_extruder_pages = false);
	PageShp		get_page(const wxString& title);
	std::vector<PageShp> get_pages() { return m_pages; }
	
	static wxString translate_category(const wxString& title, Preset::Type preset_type);

	virtual void	OnActivate();
	virtual void	on_preset_loaded() {}
	virtual void	build() = 0;
	virtual void	update() = 0;
	virtual void	toggle_options() = 0;
	virtual void	init_options_list();
    virtual void    update_custom_dirty() {}
	void			load_initial_data();
	void			update_dirty();
	//BBS update plater presets if update_plater_presets = true
	void			update_tab_ui(bool update_plater_presets = false);
	void			load_config(const DynamicPrintConfig& config);
	virtual void	reload_config();
    void            update_mode(const int mode = -1);
    void            update_visibility();
    virtual void    msw_rescale();
    virtual void	sys_color_changed();
	Field*			get_field(const t_config_option_key& opt_key, int opt_index = -1) const;
	Line*			get_line(const t_config_option_key& opt_key);
	std::pair<OG_CustomCtrl*, bool*> get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index = -1);

    Field*          get_field(const t_config_option_key &opt_key, Page** selected_page, int opt_index = -1);
    void            toggle_option(const std::string &opt_key, bool toggle, int opt_index = -1);
    void            toggleByUserMode();
    void            toggle_line(const std::string &opt_key, bool toggle); // BBS: hide some line
	wxSizer*		description_line_widget(wxWindow* parent, ogStaticText** StaticText, wxString text = wxEmptyString);
	bool			current_preset_is_dirty() const;
	bool			saved_preset_is_dirty() const;
	void            update_saved_preset_from_current_preset();

	DynamicPrintConfig*	get_config() { return m_config; }
    PresetCollection *  get_presets() { return m_presets; }
    TabPresetComboBox *  get_combo_box() { return m_presets_choice; }

	virtual void    on_value_change(const std::string& opt_key, const boost::any& value);

    void            update_wiping_button_visibility();
	void			activate_option(const std::string& opt_key, const wxString& category);
    void			apply_searcher();
	void			cache_config_diff(const std::vector<std::string>& selected_options, const DynamicPrintConfig* config = nullptr,
                                  const DynamicPrintConfig* source_printer = nullptr);
	void			apply_config_from_cache();
    void            show_timelapse_warning_dialog();

	const std::map<wxString, std::string>& get_category_icon_map() { return m_category_icon; }
	//BBS: GUI refactor
	bool update_current_page_in_background(int& item);
	void unselect_tree_item();
	// BBS: new layout
	void set_expanded(bool value);
	void restore_last_select_item();

	static bool validate_custom_gcode(const wxString& title, const std::string& gcode);
	bool        validate_custom_gcodes();
    bool        validate_custom_gcodes_was_shown{ false };
    void        set_just_edit(bool just_edit);

    void						edit_custom_gcode(const t_config_option_key& opt_key);
    virtual const std::string&	get_custom_gcode(const t_config_option_key& opt_key);
    virtual void				set_custom_gcode(const t_config_option_key& opt_key, const std::string& value);
	void			select_item(int item);
	void			select_item(wxString item);
    bool            get_page_is_modified_values(wxString item);

	TabCtrl* get_tabCtrl() { return m_tabctrl; };
    void place_preset_editor_controls(wxPanel& title_bar, wxSizer& title_row, wxPanel& workspace_header);
    void place_preset_filters(wxPanel& row);
    void refresh_preset_filter_theme();
    void show_preset_editor_controls(bool show);
    void update_process_extruder_switch(bool reload = false);
    void update_filament_nozzle_variant_switch(bool reload = false);

protected:
	void			create_line_with_widget(ConfigOptionsGroup* optgroup, const std::string& opt_key, const std::string& path, widget_t widget);
	wxSizer*		compatible_widget_create(wxWindow* parent, PresetDependencies &deps);
	void 			compatible_widget_reload(PresetDependencies &deps);
	void			load_key_value(const std::string& opt_key, const boost::any& value, bool saved_value = false);

	//BBS: GUI refactor
	// return true if cancelled
	bool			tree_sel_change_delayed(wxCommandEvent& event);
	void			on_presets_changed();
	void			build_preset_description_line(ConfigOptionsGroup* optgroup);
	void			update_preset_description_line();
	void			update_frequently_changed_parameters();
	void			set_tooltips_text();
    void            select_process_extruder(int selection, bool reload = true);
    bool            sync_process_nozzle_variant_rows(const std::string& opt_key, int source_index = -1);
    void            update_process_extruder_switch_visibility();

    virtual bool apply_no_tower_model_change_to_objects(const std::string&, bool) { return false; }

    ConfigManipulation m_config_manipulation;
    ConfigManipulation get_config_manipulation();
    friend class EditGCodeDialog;
};

class TabPrint : public Tab
{
public:
    bool enable_prime_tower_for_no_tower_warning();
    void set_wipe_tower_plate(ObjectID plate_id, WipeTowerPolicy::Plate plate);
	//BBS: GUI refactor
	TabPrint(ParamsPanel* parent, Preset::Type type = Preset::TYPE_PRINT) :
		Tab(parent, _(L("Process")), type) {  }
	~TabPrint() {}

	void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
	void		update() override;
	void		clear_pages() override;
    void        on_value_change(const std::string& opt_key, const boost::any& value) override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptFFF; }
	Page*           get_active_page() { return m_active_page; }
	void        rebind_infill_changed_event();

protected:
    virtual bool double_wall_color_parameter_changed(const std::string& key, const DynamicPrintConfig& candidate,
                                                     const std::vector<size_t>& source_indices) const;
    virtual void restore_double_wall_color_parameter();

private:
    bool on_double_wall_color_parameter_change(const std::string& opt_id, const boost::any& value);
    bool m_handling_double_wall_color_change = false;
    bool on_double_wall_color_parameter_reset(const std::string& key, const DynamicPrintConfig& reference,
                                              const std::vector<std::pair<int, int>>& indices);
    std::vector<size_t> sync_double_wall_color_candidate(DynamicPrintConfig& candidate,
                                                        const std::string& key, int requested_index);
    bool confirm_double_wall_color_parameter(const std::string& key, const DynamicPrintConfig& candidate,
                                              const std::vector<size_t>& source_indices);
    wxSizer* create_limit_mess_enable_widget(const std::string& title, wxWindow* parent);
    bool on_prime_tower_user_change(const std::string& opt_key, const boost::any& value);
    bool m_handling_prime_tower_change = false;
    void refresh_wipe_tower_options();
    ObjectID m_tower_plate_id;
    WipeTowerPolicy::Plate m_tower_plate;

private:
	ogStaticText*	m_recommended_thin_wall_thickness_description_line = nullptr;
	ogStaticText*	m_top_bottom_shell_thickness_explanation = nullptr;
    std::map<std::string, DynamicPrintConfig> m_automatic_extrusion_widths_backups;
};

class TabPrintModel : public TabPrint
{
public:
	//BBS: GUI refactor
	TabPrintModel(ParamsPanel* parent, std::vector<std::string> const & keys);
	~TabPrintModel() {}

	void build() override;

	void set_model_config(std::map<ObjectBase *, ModelConfig *> const & object_configs);

	bool has_model_config() const { return !m_object_configs.empty(); }

	void update_model_config();

	virtual void reset_model_config();

	bool has_key(std::string const &key);
    boost::any value(std::string const& key);

protected:
    bool apply_no_tower_model_change_to_objects(const std::string& key, bool enabled) override;
    bool double_wall_color_parameter_changed(const std::string& key, const DynamicPrintConfig& candidate,
                                             const std::vector<size_t>& source_indices) const override;
    void restore_double_wall_color_parameter() override;

	void            set_model_config_entries(ModelConfigEntries object_configs);
	virtual void    activate_selected_page(std::function<void()> throw_if_canceled);

	virtual void    on_value_change(const std::string& opt_key, const boost::any& value) override;

	virtual void    notify_changed(ObjectBase * object) = 0;
	virtual void    notify_config_changed(ObjectBase* object, ModelConfig* config)
		{ notify_changed(object); }

	virtual void	reload_config();

	virtual void	update_custom_dirty() override;

protected:
	std::vector<std::string> m_keys;
	PresetCollection m_prints;
	Tab * m_parent_tab;
	ModelConfigEntries m_object_configs;
	std::vector<std::string> m_all_keys;
	std::vector<std::string> m_null_keys;
	bool m_back_to_sys = false;
    bool m_double_wall_color_refresh_pending = false;
};


class TabPrintPlate : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintPlate(ParamsPanel* parent);
	~TabPrintPlate() {}
	void build() override;
	void reset_model_config() override;
	int show_spiral_mode_settings_dialog(bool is_object_config, const wxString& conflict_message = wxEmptyString,
	                                     bool spiral_already_enabled = false)
		{ return m_config_manipulation.show_spiral_mode_settings_dialog(
			is_object_config, conflict_message, ZaaUiChangeScope::Plate, spiral_already_enabled); }
	// Plate settings edit a detached ModelConfig projection. Synchronize that
	// projection after another scope changes a real Plate configuration.
	void sync_detached_configs_from_plates();

protected:
	virtual void    on_value_change(const std::string& opt_key, const boost::any& value) override;
	virtual void    notify_changed(ObjectBase* object) override;
	virtual void	update_custom_dirty() override;

private:
	bool prepare_spiral_mode_transition(bool as_global, bool spiral_mode,
	                                    const std::string& snapshot_name,
	                                    bool& snapshot_taken);
};

class TabPrintObject : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintObject(ParamsPanel* parent);
	~TabPrintObject() {}
protected:
	virtual void    notify_changed(ObjectBase * object) override;
};

class TabPrintPart : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintPart(ParamsPanel* parent);
	~TabPrintPart() {}
protected:
	virtual void    notify_changed(ObjectBase * object) override;
};

class TabPrintLayer : public TabPrintModel
{
public:
	//BBS: GUI refactor
	TabPrintLayer(ParamsPanel* parent);
	~TabPrintLayer() {}
	void set_layer_configs(const std::vector<std::pair<ModelObject*, ModelConfig*>>& layer_configs);
protected:
	virtual void    notify_changed(ObjectBase* object) override;
	virtual void    notify_config_changed(ObjectBase* object, ModelConfig* config) override;
	virtual void    update_custom_dirty() override;
};

class TabFilament : public Tab
{
private:
    friend class Tab;
    int             m_active_extruder{0};

	ogStaticText*	m_volumetric_speed_description_line {nullptr};
	ogStaticText*	m_cooling_description_line {nullptr};

    void            add_filament_overrides_page();
    void            update_filament_overrides_page();
    void            update_filament_nozzle_variant_switch_impl(bool reload);

    void update_filament_overrides_page(const DynamicPrintConfig* printers_config);
	void 			update_volumetric_flow_preset_hints();

    std::map<std::string, wxCheckBox*> m_overrides_options;

public:
	//BBS: GUI refactor
	TabFilament(ParamsPanel* parent) :
		Tab(parent, _(L("Filament")), Slic3r::Preset::TYPE_FILAMENT) {}
	~TabFilament() {}

    void on_value_change(const std::string& opt_key, const boost::any& value) override;

	void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
	void		update() override;
	void		clear_pages() override;
	void		create_preset_tab() override;
	void		sys_color_changed() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptFFF; }
	bool		changedSelectFilament(std::string presetName);

    void                set_active_extruder_by_preset_index(int extruder_index);

    const std::string&	get_custom_gcode(const t_config_option_key& opt_key) override;
    void				set_custom_gcode(const t_config_option_key& opt_key, const std::string& value) override;
	void updateVentorList(const std::unordered_set<wxString>& ventorList, const wxString& curPreset = wxString());
	void updatePrintList(const std::unordered_set<wxString>& printerList, const wxString& curPreset = wxString());
};

class TabPrinter : public Tab
{
private:
	bool		m_use_silent_mode = false;
	void		append_option_line(ConfigOptionsGroupShp optgroup, const std::string opt_key);
	bool		m_rebuild_kinematics_page = false;

	ogStaticText*	m_fff_print_host_upload_description_line {nullptr};
	ogStaticText*	m_sla_print_host_upload_description_line {nullptr};

    std::vector<PageShp>			m_pages_fff;
    std::vector<PageShp>			m_pages_sla;

    wxBoxSizer*         m_presets_sizer                 {nullptr};
public:
	ScalableButton*	m_reset_to_filament_color = nullptr;

	size_t		m_extruders_count;
	size_t		m_extruders_count_old = 0;
	size_t		m_initial_extruders_count;
	size_t		m_sys_extruders_count;
	size_t		m_cache_extruder_count = 0;

    PrinterTechnology               m_printer_technology = ptFFF;

	//BBS: GUI refactor
    TabPrinter(ParamsPanel* parent) :
        Tab(parent, _L("Machine"), Slic3r::Preset::TYPE_PRINTER) {}
	~TabPrinter() {}

	void		build() override;
    void		build_fff();
    void		build_sla();
	void		reload_config() override;
	void		on_value_change(const std::string& opt_key, const boost::any& value) override;
	void		activate_selected_page(std::function<void()> throw_if_canceled) override;
	void		clear_pages() override;
	void		toggle_options() override;
    void		update() override;
    void		update_fff();
    void		update_sla();
    void        update_pages(); // update m_pages according to printer technology
	void		extruders_count_changed(size_t extruders_count);
	PageShp		build_kinematics_page();
	void		build_unregular_pages(bool from_initial_build = false);
	void		on_preset_loaded() override;
	void		init_options_list() override;
	void		msw_rescale() override;
	void        refresh_nozzle_variant_ui(bool reload_fields = true);
	bool        sync_motion_nozzle_variant_rows(const std::string& opt_key, int requested_source_index);
	bool 		supports_printer_technology(const PrinterTechnology /* tech */) const override { return true; }

	wxSizer*	create_bed_shape_widget(wxWindow* parent);
	void		cache_extruder_cnt(const DynamicPrintConfig* config = nullptr);
	bool		apply_extruder_cnt_from_cache();

	void changedSelectPrint(size_t selection);
	bool changedSelectPrint(std::string presetName);
	void create_preset_tab() override;
	void updateVentorList(const std::unordered_set<wxString>& ventorList, const wxString& curPreset = wxString());
	void updatePrintList(const std::unordered_set<wxString>& printerList, const wxString& curPreset = wxString());
};

class TabSLAMaterial : public Tab
{
public:
	//BBS: GUI refactor
    TabSLAMaterial(ParamsPanel* parent) :
		Tab(parent, _(_devL("Material Settings")), Slic3r::Preset::TYPE_SLA_MATERIAL) {}
    ~TabSLAMaterial() {}

	void		build() override;
	void		reload_config() override;
	void		toggle_options() override;
	void		update() override;
    void		init_options_list() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptSLA; }
};

class TabSLAPrint : public Tab
{
public:
	//BBS: GUI refactor
    TabSLAPrint(ParamsPanel* parent) :
        Tab(parent, _(L("Process Settings")), Slic3r::Preset::TYPE_SLA_PRINT) {}
    ~TabSLAPrint() {}

	ogStaticText* m_support_object_elevation_description_line = nullptr;

    void		build() override;
	void		reload_config() override;
	void		update_description_lines() override;
	void		toggle_options() override;
    void		update() override;
	void		clear_pages() override;
	bool 		supports_printer_technology(const PrinterTechnology tech) const override { return tech == ptSLA; }
};

class TabbarPresetCombox : public ::ComboBox
{
public:
	TabbarPresetCombox(wxWindow* parent, const wxSize& size = wxDefaultSize);
    ~TabbarPresetCombox();

	void Clear();

	void* GetClientData(unsigned int n) const;
};

class HTabbarPrinter : public wxPanel
{
public:
	HTabbarPrinter(ParamsPanel* parent, Preset::Type preset_type, PresetBundle* preset_bundle);

    void ShowPrinter(bool show);
    void ShowFilament(bool show);

    void SetMahineType(const wxString& type);
    void SetMahineName(const wxString& name);

	void OnUpdateVendor(const std::map<std::string, ProfileMachine>& machines, const std::string& vendor);
	void OnUpdateModel(const std::vector<const ProfileMachine*> machines, const std::string& model);

private:
	ParamsPanel* m_parent = nullptr;
	PresetBundle* m_preset_bundle{ nullptr };
	PresetCollection* m_printer_collection{ nullptr };
	PresetCollection* m_filament_collection{ nullptr };

	Label* m_label_machine_type = nullptr;
	Label* m_label_machine_name = nullptr;

	wxBoxSizer* m_machine_sizer = nullptr;
	wxBoxSizer* m_vendor_model_sizer = nullptr;

	TabbarPresetCombox* m_vendor_choice = nullptr;
	TabbarPresetCombox* m_model_choice = nullptr;

	StaticBox* m_search_box = nullptr;
	ScalableButton* m_search_button = nullptr;
	TextInput* m_search_text_input = nullptr;
	SwitchButton* m_mode_view = nullptr;
	wxStaticText* m_mode_title = nullptr;
};

struct TabbarDataViewModelNode
{
	int64_t index;
	TabbarDataViewModelNode* parent;
	bool is_container;
	std::vector<TabbarDataViewModelNode*> children;
	bool available = true;
	wxString text;
	std::string name;
};

class TabbarDataViewModel : public wxDataViewModel
{
public:
    TabbarDataViewModel() = default;

	~TabbarDataViewModel() override;

	unsigned int GetColumnCount() const override;

	wxString GetColumnType(unsigned int col) const override;

	wxString GetText(const wxDataViewItem& item) const;

	std::string GetName(const wxDataViewItem& item) const;

	void GetValue(wxVariant& variant, const wxDataViewItem& item, unsigned int col) const override;

	bool SetValue(const wxVariant& variant, const wxDataViewItem& item, unsigned int col) override;

    wxDataViewItem GetParent(const wxDataViewItem& item) const override;

    bool IsContainer(const wxDataViewItem& item) const override;

    unsigned int GetChildren(const wxDataViewItem& item, wxDataViewItemArray& children) const override;

	bool HasContainerColumns(const wxDataViewItem& WXUNUSED(item)) const override { return true; }

	wxDataViewItem AddRoot(const wxString& name);

	wxDataViewItem AddChild(const wxDataViewItem& parent, const wxString& child, const std::string& name);

	void DeleteChildren(const wxDataViewItem& parent);

	void SetAvailable(const wxDataViewItem& item);

    bool GetAttr(const wxDataViewItem& WXUNUSED(item), unsigned int WXUNUSED(col), wxDataViewItemAttr& WXUNUSED(attr)) const override;

private:
	wxDataViewItem _AddChild(int parent, const wxString& child, const std::string& name);
	std::pair<wxDataViewItem, wxDataViewItem> _CreateNode(int parent, const wxString& child, const std::string& name);

private:
	int m_next_index = 1;
	std::vector<int> m_roots;
	std::unordered_map<int64_t, TabbarDataViewModelNode> m_nodes;
};

class VTabbarPrinter : public wxPanel
{
public:
	VTabbarPrinter(ParamsPanel* parent, Preset::Type preset_type, PresetBundle* preset_bundle);

	void OnUpdateName(const std::set<std::string>& user_names, const std::set<std::string>& sys_names, const std::string& name,
                      const std::unordered_set<std::string>& presets, const std::map<std::string, std::string>& display_names = {});

private:
	void _OnUpdateName(wxDataViewItem root, const std::set<std::string>& names, const std::string& selected_name,
                       const std::unordered_set<std::string>& presets, const std::map<std::string, std::string>& display_names);

private:
	wxMenu* m_menu = nullptr;
    ParamsPanel* m_parent = nullptr;
    PresetBundle* m_preset_bundle{ nullptr };
    PresetCollection* m_printer_collection{ nullptr };
    PresetCollection* m_filament_collection{ nullptr };
	Button* m_create_button = nullptr;

	TabbarDataViewModel m_printer_veiw_store;
	wxDataViewCtrl* m_priner_view;
	wxDataViewItem m_printer_user_item;
	wxDataViewItem m_printer_system_item;
};

class TabbarController
{
public:
	virtual ~TabbarController() = default;

	virtual void OnInit(Preset& preset) = 0;
	virtual void OnExit() = 0;

	virtual void OnSelectName(const wxString& name) = 0;
};


class TabbarCtrlPrinter : public TabbarController
{
public:
	TabbarCtrlPrinter(ParamsPanel* parent, HTabbarPrinter* h_tabbar, VTabbarPrinter* v_tabbar, PresetBundle* preset_bundle);

    ~TabbarCtrlPrinter() = default;

	void OnInit(Preset& preset) override;
	void OnExit() override;

	void OnSelectName(const wxString& name) override;

	void OnSelectWildVendorModel();
	void OnSelectWildVendor();
	void OnSelectWildModel(const wxString& vendor);
	void OnSelectVendor(const wxString& vendor);
	void OnSelectVendorModel(const wxString& vendor, const wxString& model);

private:
	void _SetPrimitivePreset(const Preset& preset);
	std::string _GetPrimitivePreset() const;

    void _SetCurrentPreset(Preset* preset);
    void _ResetCurrentPreset();

private:
	ParamsPanel* m_parent = nullptr;

	HTabbarPrinter* m_h_tabbar = nullptr;
	VTabbarPrinter* m_v_tabbar = nullptr;
	PresetCollection* m_printer_collection{ nullptr };

    std::string m_primitive_preset_name;
    bool m_current_preset_visible = false;
    Preset* m_current_preset = nullptr;

	std::unordered_set<std::string> m_presets;
	const std::map<std::string, ProfileMachine>* m_system_machines = nullptr;
};

class TabbarCtrlFilament : public TabbarController
{
public:
	TabbarCtrlFilament(ParamsPanel* parent, HTabbarPrinter* h_tabbar, VTabbarPrinter* v_tabbar, PresetBundle* preset_bundle);

    ~TabbarCtrlFilament() = default;

    void OnInit(Preset& preset) override;
	void OnExit() override;

    void OnSelectVendor(const wxString& vendor);
    void OnSelectModel(const wxString& model);
    void OnSelectName(const wxString& name) override;

private:
    void _SetPrimitivePreset(const Preset& preset);
    std::string _GetPrimitivePreset() const;

    void _SetCurrentPreset(Preset* preset);
    void _ResetCurrentPreset();

private:
	ParamsPanel* m_parent = nullptr;

    HTabbarPrinter* m_h_tabbar = nullptr;
    VTabbarPrinter* m_v_tabbar = nullptr;
	PresetCollection* m_printer_collection{ nullptr };
	PresetCollection* m_filament_collection{ nullptr };

    std::string m_primitive_preset_name;
    bool m_current_preset_visible = false;
    Preset* m_current_preset = nullptr;
	std::unordered_set<std::string> m_presets;
};

} // GUI
} // Slic3r

#endif /* slic3r_Tab_hpp_ */
