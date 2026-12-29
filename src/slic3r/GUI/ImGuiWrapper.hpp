#ifndef slic3r_ImGuiWrapper_hpp_
#define slic3r_ImGuiWrapper_hpp_

#include <string>
#include <map>
#include <cstdlib>
#include <chrono>

#include <imgui/imgui.h>

#include <wx/string.h>

#include "libslic3r/Point.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"

namespace Slic3r {
namespace Search {
struct OptionViewParameters;
} // namespace Search
} // namespace Slic3r

class wxString;
class wxMouseEvent;
class wxKeyEvent;
struct ImRect;


namespace Slic3r {
namespace GUI {

enum class ScopeSwitchThumbLayer;

bool get_data_from_svg(const std::string &filename, unsigned int max_size_px, ThumbnailData &thumbnail_data);

bool slider_behavior(ImGuiID id, const ImRect& region, const ImS32 v_min, const ImS32 v_max, ImS32* out_value, ImRect* out_handle, ImGuiSliderFlags flags = 0, const int fixed_value = -1, const ImVec4& fixed_rect = ImVec4());
bool button_with_pos(ImTextureID   user_texture_id,
                     const ImVec2 &size,
                     const ImVec2 &pos,
                     const ImVec2 &uv0           = ImVec2(0, 0),
                     const ImVec2 &uv1           = ImVec2(1, 1),
                     int           frame_padding = -1,
                     const ImVec4 &bg_col        = ImVec4(0, 0, 0, 0),
                     const ImVec4 &tint_col      = ImVec4(1, 1, 1, 1),
                     const ImVec2 &margin        = ImVec2(0, 0));
bool begin_menu(const char *label, bool enabled = true);
void end_menu();
bool menu_item_with_icon(const char *label, const char *shortcut, ImVec2 icon_size = ImVec2(0, 0), ImU32 icon_color = 0, bool selected = false, bool enabled = true, bool* hovered = nullptr);


class ImGuiWrapper
{
    const ImWchar* m_glyph_ranges{ nullptr };
    const ImWchar* m_glyph_basic_ranges { nullptr };
    // Chinese, Japanese, Korean
    bool m_font_cjk{ false };
    bool m_is_korean{ false };
    float m_font_size{ 18.0 };
    float m_tool_popup_font_size{ 16.0f };
    unsigned m_font_texture{ 0 };
    int m_scope_thumb_rim_rect = -1;
    int m_scope_thumb_fill_rect = -1;
    unsigned m_font_another_texture{ 0 };
    float m_style_scaling{ 1.0 };
    unsigned m_mouse_buttons{ 0 };
    bool m_disabled{ false };
    bool m_new_frame_open{ false };
    // 修复: 字体纹理构建失败（低内存）后的退避状态，避免每帧反复申请大块内存造成 retry storm�?
    // 失败后在 m_font_init_retry_delay 内不再重试，超时后允许再次尝试以便内存恢复时自愈�?
    bool m_font_init_failed{ false };
    std::chrono::steady_clock::time_point m_font_init_last_fail_time{};
    static constexpr std::chrono::seconds m_font_init_retry_delay{ 10 };
#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    bool m_requires_extra_frame{ false };
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    std::map<wchar_t, int> m_custom_glyph_rects_ids;
    std::string m_clipboard_text;
public:
    struct GlassWindow {
        ImGuiID id;
        ImVec4 tint;
    };

private:
    std::vector<GlassWindow> m_glass_windows;

public:
    struct LastSliderStatus {
        bool hovered { false };
        bool edited  { false };
        bool clicked { false };
        bool deactivated_after_edit { false };
        // flag to indicate possibility to take snapshot from the slider value
        // It's used from Gizmos to take snapshots just from the very beginning of the editing
        bool can_take_snapshot { false };
        // When Undo/Redo snapshot is taken, then call this function
        void invalidate_snapshot() { can_take_snapshot = false; }
    };

    ImGuiWrapper();
    ~ImGuiWrapper();
    bool is_korean() const { return m_is_korean; }

    void read_glsl_version();

    void set_language(const std::string &language);
    void set_display_size(float w, float h);
    void set_scaling(float font_size, float scale_style, float scale_both, float tool_popup_scale);
    bool update_mouse_data(wxMouseEvent &evt);
    bool update_key_data(wxKeyEvent &evt);
    void reset_imgui_input_state();
    void reset_imgui_keyboard_state();

    float get_font_size() const { return m_font_size; }
    float get_style_scaling() const { return m_style_scaling; }
    const ImWchar *get_glyph_ranges() const { return m_glyph_ranges; } // language specific

    void new_frame();
    bool prepare_glass_window(const char* name);
    bool begin_glass_child(const char* name, const ImVec2& size, bool border, ImGuiWindowFlags flags, const ImVec4& tint);
    const std::vector<GlassWindow>& glass_windows() const { return m_glass_windows; }
    void render();

    float scaled(float x) const { return x * m_font_size; }
    ImVec2 scaled(float x, float y) const { return ImVec2(x * m_font_size, y * m_font_size); }
    /// <summary>
    /// Extend ImGui::CalcTextSize to use string_view
    /// </summary>
    static ImVec2 calc_text_size(std::string_view text, bool  hide_text_after_double_hash = false, float wrap_width = -1.0f);
    static ImVec2 calc_text_size(const std::string& text, bool  hide_text_after_double_hash = false, float wrap_width = -1.0f);
    static ImVec2 calc_text_size(const wxString &text, bool  hide_text_after_double_hash = false, float wrap_width = -1.0f);
    ImVec2 calc_button_size(const wxString &text, const ImVec2 &button_size = ImVec2(0, 0)) const;
    float find_widest_text(std::vector<wxString> &text_list);
    ImVec2 get_item_spacing() const;
    float  get_slider_float_height() const;
    const LastSliderStatus& get_last_slider_status() const { return m_last_slider_status; }
    LastSliderStatus& get_last_slider_status() { return m_last_slider_status; }

    void set_next_window_pos(float x, float y, int flag, float pivot_x = 0.0f, float pivot_y = 0.0f);
    void set_next_window_bg_alpha(float alpha);
	void set_next_window_size(float x, float y, ImGuiCond cond);

    /* BBL style widgets */
    bool bbl_combo_with_filter(const char* label, const std::string& preview_value, const std::vector<std::string>& all_items, std::vector<int>* filtered_items_idx, bool* is_filtered, float item_height = 0.0f, float popup_width = 0.0f);
    bool bbl_input_double(const wxString &label, const double &value, const std::string &format = "%0.2f");
    bool bbl_slider_float(const std::string &label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {});
    bool bbl_slider_float_style(const std::string &label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {});

    bool bbl_slider_int_style(
        const std::string& label, int* v, int v_min, int v_max, const char* format, bool clamp, const wxString& tooltip);
    bool bbl_slider_int(
        const std::string& label, int* v, int v_min, int v_max, const char* format, bool clamp, const wxString& tooltip);

    /* dragable window */
    void set_draggable_window_pos(float x, float y, int flag, float pivot_x, float pivot_y, bool force = false);
    void clamp_draggable_window_on_release(float min_x, float min_y);
    // drag_region_height: height in pixels, measured from the top of the window,
    // in which a press starts dragging the window. Zero keeps the default
    // title bar strip. Windows that draw their own header can pass their
    // header height so the header becomes the drag handle.
    bool begin_with_drag(const std::string& name, int flags = 0, float drag_region_height = 0.f);
    bool begin_with_drag(const wxString& name, int flags = 0, float drag_region_height = 0.f);

    bool begin(const std::string &name, int flags = 0);
    bool begin(const wxString &name, int flags = 0);
    bool begin(const std::string& name, bool* close, int flags = 0);
    bool begin(const wxString& name, bool* close, int flags = 0);
    void end();

    bool button(const wxString &label, const wxString& tooltip = {});
    bool bbl_button(const wxString &label, const wxString& tooltip = {});
    bool button(const wxString& label, float width, float height);
    bool button(const wxString& label, const ImVec2 &size, bool enable); // default size = ImVec2(0.f, 0.f)
    bool radio_button(const wxString &label, bool active);
    bool input_double(const std::string &label, const double &value, const std::string &format = "%.3f");
    bool input_double(const wxString &label, const double &value, const std::string &format = "%.3f");
    bool input_vec3(const std::string &label, const Vec3d &value, float width, const std::string &format = "%.3f");
    bool checkbox(const wxString &label, bool &value);
    bool        bbl_checkbox(const wxString& label, bool& value, bool enabled = true, bool b_dark_mode = false);
    bool bbl_radio_button(const char *label, bool active);
    bool bbl_sliderin(const char *label, int *v, int v_min, int v_max, const char *format = "%d", ImGuiSliderFlags flags = 0);
    static void text(const char *label);
    static void text(const std::string &label);
    static void text(const wxString &label);
    void warning_text(const char *all_text);
    void warning_text(const wxString &all_text);
    static void text_colored(const ImVec4& color, const char* label);
    static void text_colored(const ImVec4& color, const std::string& label);
    static void text_colored(const ImVec4& color, const wxString& label);
    void        error_text_wrapped(const char* text, float wrap_width);
    void        error_text_wrapped(const wxString& text, float wrap_width);
    void text_wrapped(const char *label, float wrap_width);
    void text_wrapped(const std::string &label, float wrap_width);
    void text_wrapped(const wxString &label, float wrap_width);
    void tooltip(const char *label, float wrap_width);
    void tooltip(const std::string &label, float wrap_width);
    void tooltip(const wxString &label, float wrap_width);


    // Float sliders: Manually inserted values aren't clamped by ImGui.Using this wrapper function does (when clamp==true).
#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    ImVec2 get_slider_icon_size() const;
    bool slider_float(const char* label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {}, bool show_edit_btn = true);
    bool slider_float(const std::string& label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {}, bool show_edit_btn = true);
    bool slider_float(const wxString& label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {}, bool show_edit_btn = true);
#else
    bool slider_float(const char* label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true);
    bool slider_float(const std::string& label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true);
    bool slider_float(const wxString& label, float* v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f,  bool clamp = true);
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    bool image_button(ImTextureID user_texture_id, const ImVec2& size, const ImVec2& uv0 = ImVec2(0.0, 0.0), const ImVec2& uv1 = ImVec2(1.0, 1.0), int frame_padding = -1, const ImVec4& bg_col = ImVec4(0.0, 0.0, 0.0, 0.0), const ImVec4& tint_col = ImVec4(1.0, 1.0, 1.0, 1.0), ImGuiButtonFlags flags = 0);
    bool image_button(const wchar_t icon, const wxString& tooltip = L"");

    // Use selection = -1 to not mark any option as selected
    bool combo(const std::string& label, const std::vector<std::string>& options, int& selection, ImGuiComboFlags flags = 0, float label_width = 0.0f, float item_width = 0.0f);
    bool combo(const wxString& label, const std::vector<std::string>& options, int& selection, ImGuiComboFlags flags = 0, float label_width = 0.0f, float item_width = 0.0f);
    bool undo_redo_list(const ImVec2& size, const bool is_undo, bool (*items_getter)(const bool, int, const char**), int& hovered, int& selected, int& mouse_wheel);
    void search_list(const ImVec2& size, bool (*items_getter)(int, const char** label, const char** tooltip), char* search_str,
                     Search::OptionViewParameters &view_params,
                     int &                         selected,
                     bool &                        edited,
                     int &                         mouse_wheel,
                     bool                          is_localized);
    void bold_text(const std::string &str);
    static constexpr float preview_heading_scale = 16.0f / 15.0f;
    void draw_preview_heading(const std::string& text, ImVec2 left_center, float width, ImU32 color, bool centered = false);
    void title(const std::string& str);
    void title(const std::string &str, bool suppress_seperator);

    // set font
    const std::vector<std::string> get_fonts_names() const { return m_fonts_names; }
    bool push_bold_font();
    bool pop_bold_font();
    bool push_bold_font_24();
    bool pop_bold_font_24();
    bool push_font_by_name(std::string font_name);
    bool pop_font_by_name(std::string font_name);
    void load_fonts_texture();
    void destroy_fonts_texture();

    void disabled_begin(bool disabled);
    void disabled_end();

    bool want_mouse() const;
    bool want_keyboard() const;
    bool want_text_input() const;
    bool want_any_input() const;

    // Optional inputs are used for set up value inside of an optional, with default value
    // 
    // Extended function ImGui::InputInt to work with std::optional<int>, when value == def_val optional is released.
    static bool input_optional_int(const char *label, std::optional<int>& v, int step=1, int step_fast=100, ImGuiInputTextFlags flags=0, int def_val = 0);    
    // Extended function ImGui::InputFloat to work with std::optional<float> value near def_val cause release of optional
    static bool input_optional_float(const char* label, std::optional<float> &v, float step = 0.0f, float step_fast = 0.0f, const char* format = "%.3f", ImGuiInputTextFlags flags = 0, float def_val = .0f);
    // Extended function ImGui::DragFloat to work with std::optional<float> value near def_val cause release of optional
    static bool drag_optional_float(const char* label, std::optional<float> &v, float v_speed, float v_min, float v_max, const char* format, float power, float def_val = .0f);
    // Extended function ImGuiWrapper::slider_float to work with std::optional<float> value near def_val cause release of optional
    bool slider_optional_float(const char* label, std::optional<float> &v, float v_min, float v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {}, bool show_edit_btn = true, float def_val = .0f);
    // Extended function ImGuiWrapper::slider_float to work with std::optional<int>, when value == def_val than optional release its value
    bool slider_optional_int(const char* label, std::optional<int> &v, int v_min, int v_max, const char* format = "%.3f", float power = 1.0f, bool clamp = true, const wxString& tooltip = {}, bool show_edit_btn = true, int def_val = 0);

    /// <summary>
    /// Change position of imgui window
    /// </summary>
    /// <param name="window_name">ImGui identifier of window</param>
    /// <param name="output_window_offset">[output] optional </param>
    /// <param name="try_to_fix">When True Only move to be full visible otherwise reset position</param>
    /// <returns>New offset of window for function ImGui::SetNextWindowPos</returns>
    static std::optional<ImVec2> change_window_position(const char *window_name, bool try_to_fix);

    /// <summary>
    /// Use ImGui internals to unactivate (lose focus) in input.
    /// When input is activ it can't change value by application.
    /// </summary>
    static void left_inputs();

    /// <summary>
    /// Truncate text by ImGui draw function to specific width
    /// NOTE 1: ImGui must be initialized
    /// NOTE 2: Calculation for actual acive imgui font
    /// </summary>
    /// <param name="text">Text to be truncated</param>
    /// <param name="width">Maximal width before truncate</param>
    /// <param name="tail">String puted on end of text to be visible truncation</param>
    /// <returns>Truncated text</returns>
    static std::string trunc(const std::string &text,
                             float              width,
                             const char        *tail = " ..");

    /// <summary>
    /// Escape ## in data by add space between hashes
    /// Needed when user written text is visualized by ImGui.
    /// </summary>
    /// <param name="text">In/Out text to be escaped</param>
    static void escape_double_hash(std::string &text);

    /// <summary>
    /// Suggest loacation of dialog window,
    /// dependent on actual visible thing on platter
    /// like Gizmo menu size, notifications, ...
    /// To be near of polygon interest and not over it.
    /// And also not out of visible area.
    /// </summary>
    /// <param name="dialog_size">Define width and height of diaog window</param>
    /// <param name="interest">Area of interest. Result should be close to it</param>
    /// <param name="canvas_size">Available space a.k.a GLCanvas3D::get_current_canvas3D()</param>
    /// <returns>Suggestion for dialog offest</returns>
    static ImVec2 suggest_location(const ImVec2          &dialog_size,
                                   const Slic3r::Polygon &interest,
                                   const ImVec2          &canvas_size);

    /// <summary>
    /// Visualization of polygon
    /// </summary>
    /// <param name="polygon">Define what to draw</param>
    /// <param name="draw_list">Define where to draw it</param>
    /// <param name="color">Color of polygon</param>
    /// <param name="thickness">Width of polygon line</param>
    static void draw(const Polygon &polygon,
                     ImDrawList *   draw_list = ImGui::GetOverlayDrawList(),
                     ImU32 color     = ImGui::GetColorU32(COL_ORANGE_LIGHT),
                     float thickness = 3.f);

    /// <summary>
    /// Draw symbol of cross hair
    /// </summary>
    /// <param name="position">Center of cross hair</param>
    /// <param name="radius">Circle radius</param>
    /// <param name="color">Color of symbol</param>
    /// <param name="num_segments">Precission of circle</param>
    /// <param name="thickness">Thickness of Line in symbol</param>
    static void draw_cross_hair(const ImVec2 &position,
                                float         radius       = 16.f,
                                ImU32         color        = ImGui::GetColorU32(ImVec4(1.f, 1.f, 1.f, .75f)),
                                int           num_segments = 0,
                                float         thickness    = 4.f);

    /// <summary>
    /// Check that font ranges contain all chars in string
    /// (rendered Unicodes are stored in GlyphRanges)
    /// </summary>
    /// <param name="font">Contain glyph ranges</param>
    /// <param name="text">Vector of character to check</param>
    /// <returns>True when all glyphs from text are in font ranges</returns>
    static bool contain_all_glyphs(const ImFont *font, const std::string &text);
    static bool is_chars_in_ranges(const ImWchar *ranges, const char *chars_ptr);
    static bool is_char_in_ranges(const ImWchar *ranges, unsigned int letter);

    bool requires_extra_frame() const { return m_requires_extra_frame; }
    void set_requires_extra_frame() { m_requires_extra_frame = true; }
    void reset_requires_extra_frame() { m_requires_extra_frame = false; }

    void disable_background_fadeout_animation();

    static ImU32 to_ImU32(const ColorRGBA& color);
    static ImVec4 to_ImVec4(const ColorRGBA& color);
    static ImVec4 to_ImVec4(const ColorRGB &color);
    static ColorRGBA from_ImU32(const ImU32& color);
    static ColorRGBA from_ImVec4(const ImVec4& color);

    ImFontAtlasCustomRect* GetTextureCustomRect(const wchar_t& tex_id);

    static const ImVec4 COL_GREY_DARK;
    static const ImVec4 COL_GREY_LIGHT;
    static const ImVec4 COL_ORANGE_DARK;
    static const ImVec4 COL_ORANGE_LIGHT;
    static const ImVec4 COL_WINDOW_BACKGROUND;
    static const ImVec4 COL_BUTTON_BACKGROUND;
    static const ImVec4 COL_BUTTON_HOVERED;
    static const ImVec4 COL_BUTTON_ACTIVE;

    //BBS add more colors
    static const ImVec4 COL_BLUE_LIGHT;
    static const ImVec4 COL_GREEN_LIGHT;
    static const ImVec4 COL_HOVER;
    static const ImVec4 COL_ACTIVE;
    static const ImVec4 COL_TITLE_BG;
    static const ImVec4 COL_TITLE_BG_DARK;
    static const ImVec4 COL_WINDOW_BG;
    static const ImVec4 COL_WINDOW_BG_DARK;
    static const ImVec4 COL_SEPARATOR;
    static const ImVec4 COL_SEPARATOR_DARK;
    static const ImVec4 COL_ORCA;
    static const ImVec4 COL_CREALITY;

    //BBS
    static void on_change_color_mode(bool is_dark);
    static void push_toolbar_style(const float scale);
    static float tool_popup_button_gap(float fallback);
    float clipping_slider_offset(const wxString& label, const wxString& reset) const;
    static bool paint_tool_button(const char* icon, const ImVec2& size, bool selected);
    ImFont* tool_popup_body_font(float scale) const;
    static void draw_scope_switch_capsule(ImDrawList& draw, const ImVec2& lo, const ImVec2& hi, ImU32 color);
    void draw_scope_switch_gradient(ImDrawList& draw, const ImVec2& lo, const ImVec2& hi,
                                    ScopeSwitchThumbLayer layer) const;

    static void draw_panel_button_feedback(float scale, bool dark);
    static void draw_panel_input(ImDrawList* draw, ImVec2 lo, ImVec2 hi, float scale, bool is_dark,
                                 bool focused, bool pressed, bool disabled);
    struct PanelSelectorState {
        bool hovered;
        bool pressed;
        bool popup_open;
        bool disabled;
    };

    static void draw_panel_selector(ImDrawList* draw, const ImVec2& lo, const ImVec2& hi, float scale,
                                    bool is_dark, const char* preview, const PanelSelectorState& state);
    static bool begin_panel_combo(const char* id, const char* preview, float width, float scale,
                                  bool is_dark, bool enabled, ImGuiComboFlags height_flags);
    static bool begin_combo_list_popup(const char* id);

    class ComboListStyle
    {
    public:
        ComboListStyle(float scale, bool dark);
        ~ComboListStyle();
        ComboListStyle(const ComboListStyle&) = delete;
        ComboListStyle& operator=(const ComboListStyle&) = delete;
    };

    class ToolPopupStyle
    {
    public:
        explicit ToolPopupStyle(float scale, bool dark);
        ~ToolPopupStyle();
        ToolPopupStyle(const ToolPopupStyle&) = delete;
        ToolPopupStyle& operator=(const ToolPopupStyle&) = delete;

    private:
        ImFont* m_previous_title_font;
        ImFont* m_previous_body_font;
        bool m_font_pushed = false;
    };
    static void pop_toolbar_style();
    static void push_menu_style(const float scale);
    static void pop_menu_style();
    static void push_common_window_style(const float scale);
    static void pop_common_window_style();
    static void push_confirm_button_style();
    static void pop_confirm_button_style();
    static void push_cancel_button_style();
    static void pop_cancel_button_style();
    static void push_button_disable_style();
    static void pop_button_disable_style();
    static void push_combo_style(const float scale);
    static void pop_combo_style();
    static void push_radio_style();
    static void pop_radio_style();

    //BBS
    static int TOOLBAR_WINDOW_FLAGS;

private:
    void init_font(bool compress, bool use_tool_popup_fonts = true);
    ImFont* m_tool_popup_font = nullptr;
    ImFont* m_tool_popup_bold_font = nullptr;
    void init_font_all(bool compress);
    void init_input();
    void init_style();
    void render_draw_data(ImDrawData *draw_data);
    bool display_initialized() const;
    void destroy_font();
    std::vector<unsigned char> load_svg(const std::string& bitmap_name, unsigned target_width, unsigned target_height, unsigned *outwidth, unsigned *outheight);

    static const char* clipboard_get(void* user_data);
    static void clipboard_set(void* user_data, const char* text);

    LastSliderStatus m_last_slider_status;
    ImFont* default_font = nullptr;
    ImFont* bold_font = nullptr;
    ImFont* bold_font_24 = nullptr;
    std::map<std::string, ImFont*> im_fonts_map;
    std::vector<std::string> m_fonts_names;

 private:
    bool   m_is_dragging{false};
    ImVec2 m_last_drag_pos;
    ImVec2 m_window_pos;
    int    m_flag;
    float  m_pivot_x;
    float  m_pivot_y;
    bool m_is_drag_initialized {false};
};

class IMTexture
{
public:
    static bool load_from_png_file(const std::string& filename, unsigned width, unsigned height, ImTextureID& texture_id);
    // load svg file to thumbnail data, specific width, height is thumbnailData width, height
    static bool load_from_svg_file(const std::string& filename, unsigned width, unsigned height, ImTextureID &texture_id);
    static void release_texture(ImTextureID& texture_id);

    // Variant for object-list selected-state icons:
    // recolor green-ish pixels to monochrome (white for dark mode, black for light mode).
    static bool load_from_svg_file_recolor_green(const std::string& filename, unsigned width, unsigned height, ImTextureID& texture_id, bool to_white);

};


} // namespace GUI
} // namespace Slic3r

#endif // slic3r_ImGuiWrapper_hpp_

