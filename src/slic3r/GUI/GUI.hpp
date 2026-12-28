#ifndef slic3r_GUI_hpp_
#define slic3r_GUI_hpp_

#include <string>
namespace boost { class any; }
namespace boost::filesystem { class path; }

#include <wx/string.h>

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"

class wxWindow;
class wxStaticText;
class wxBitmap;
class wxImage;
class wxSize;
class wxRect;
class wxColour;
class wxDC;
class wxMenuBar;
class wxComboCtrl;
class wxFileDialog;
class wxTopLevelWindow;

namespace Slic3r { 

class AppConfig;
class DynamicPrintConfig;
class Print;

namespace GUI {

inline constexpr int settings_card_width = 376;
inline constexpr int settings_card_margin = 6;
inline constexpr int settings_content_inset = 5;
inline constexpr int settings_process_group_inset_px = 2;
inline constexpr int settings_process_input_width = 126;
inline constexpr int settings_process_input_height = 24;
inline constexpr int settings_process_scrollbar_width = 12;
inline constexpr int settings_process_scrollbar_thumb_width = 4;
int settings_process_scrollbar_right_inset(const wxWindow& window);

inline constexpr int panel_disclosure_icon_size = 20;
inline const char* panel_disclosure_icon(bool collapsed, bool dark)
{
    if (collapsed)
        return dark ? "panel_disclosure_expand_dark" : "panel_disclosure_expand_light";
    return dark ? "panel_disclosure_collapse_dark" : "panel_disclosure_collapse_light";
}

inline constexpr char settings_heading_window_name[] = "right_settings_heading";
void style_settings_heading(wxStaticText& label);

// Scoped palette for the right-hand material/process settings, including native fields.
bool in_process_parameter_list(const wxWindow* window);
const wxWindow* preset_parameter_surface(const wxWindow* window);
wxColour settings_panel_background(wxWindow* window, const wxColour& colour);
void update_settings_panel_backgrounds(wxWindow* window, bool repaint = false);
wxBitmap make_settings_gradient_bitmap(const wxSize& size, const wxColour& top, const wxColour& bottom, double radius = 0.0);
enum class ScopeSwitchThumbLayer { Rim, Fill };
wxImage make_scope_switch_thumb_gradient(const wxSize& size, ScopeSwitchThumbLayer layer, double radius = 0.0);
wxImage make_inset_scope_switch_thumb(const wxSize& size, double scale, bool dark);
wxColour scope_switch_feedback_colour(bool dark, bool selected, bool pressed);
bool paint_settings_panel_background(wxDC& dc, wxWindow& window);
wxColour settings_panel_area_tint(bool dark);
void bind_settings_panel_background(wxWindow& window);
void bind_settings_label_background(wxStaticText& label);
wxColour toolbar_button_feedback_colour(bool dark, bool pressed);
void paint_parameter_section_divider(wxDC& dc, const wxRect& bounds, bool preset_editor = false);

void disable_screensaver();
void enable_screensaver();
bool debugged();
void break_to_debugger();

// Platform specific Ctrl+/Alt+ (Windows, Linux) vs. ⌘/⌥ (OSX) prefixes 
extern const std::string& shortkey_ctrl_prefix();
extern const std::string& shortkey_alt_prefix();

extern AppConfig* get_app_config();

extern void add_menus(wxMenuBar *menu, int event_preferences_changed, int event_language_change);

// Change option value in config
void change_opt_value(DynamicPrintConfig& config, const t_config_option_key& opt_key, const boost::any& value, int opt_index = 0);

// If monospaced_font is true, the error message is displayed using html <code><pre></pre></code> tags,
// so that the code formatting will be preserved. This is useful for reporting errors from the placeholder parser.
void show_error(wxWindow* parent, const wxString& message, bool monospaced_font = false);
void show_error(wxWindow* parent, const char* message, bool monospaced_font = false);
inline void show_error(wxWindow* parent, const std::string& message, bool monospaced_font = false) { show_error(parent, message.c_str(), monospaced_font); }
void show_error_id(int id, const std::string& message);   // For Perl
void show_info(wxWindow* parent, const wxString& message, const wxString& title = wxString());
void show_info(wxWindow* parent, const char* message, const char* title = nullptr);
inline void show_info(wxWindow* parent, const std::string& message,const std::string& title = std::string()) { show_info(parent, message.c_str(), title.c_str()); }
void warning_catcher(wxWindow* parent, const wxString& message);
void show_substitutions_info(const PresetsConfigSubstitutions& presets_config_substitutions);
void show_substitutions_info(const ConfigSubstitutions& config_substitutions, const std::string& filename);

// Creates a wxCheckListBoxComboPopup inside the given wxComboCtrl, filled with the given text and items.
// Items data must be separated by '|', and contain the item name to be shown followed by its initial value (0 for false, 1 for true).
// For example "Item1|0|Item2|1|Item3|0", and so on.
void create_combochecklist(wxComboCtrl* comboCtrl, const std::string& text, const std::string& items);

// Returns the current state of the items listed in the wxCheckListBoxComboPopup contained in the given wxComboCtrl,
// encoded inside an unsigned int.
unsigned int combochecklist_get_flags(wxComboCtrl* comboCtrl);

// Sets the current state of the items listed in the wxCheckListBoxComboPopup contained in the given wxComboCtrl,
// with the flags encoded in the given unsigned int.
void combochecklist_set_flags(wxComboCtrl* comboCtrl, unsigned int flags);

// wxString conversions:

// wxString from std::string in UTF8
wxString	from_u8(const std::string &str);
// std::string in UTF8 from wxString
std::string	into_u8(const wxString &str);
// wxString from boost path
wxString	from_path(const boost::filesystem::path &path);
// boost path from wxString
boost::filesystem::path	into_path(const wxString &str);

std::string get_vertion_type();
std::string get_cloud_api_url();
std::string get_cloud_webaddress();
std::string get_ai_creation_webaddress();
std::string get_file_md5(const std::string& path);
std::string user_feedback_website();

// Display an About dialog
extern void about();
// Display a Login dialog
extern void login();
// Ask the destop to open the datadir using the default file explorer.
extern void desktop_open_datadir_folder();
// Ask the destop to open one folder
extern void desktop_open_any_folder(const std::string path);
} // namespace GUI
} // namespace Slic3r

#endif
