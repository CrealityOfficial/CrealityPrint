#ifndef slic3r_OG_CustomCtrl_hpp_
#define slic3r_OG_CustomCtrl_hpp_

#include <wx/stattext.h>
#include <wx/bitmap.h>
#include <wx/region.h>
#include <wx/settings.h>

#include <map>
#include <functional>

#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "OptionsGroup.hpp"
#include "I18N.hpp"

// Translate the ifdef 
#ifdef __WXOSX__
    #define wxOSX true
#else
    #define wxOSX false
#endif

namespace Test { struct NozzleMirrorProbe; }

namespace Slic3r { namespace GUI {

//  Static text shown among the options.
class OG_CustomCtrl :public wxPanel
{
    friend struct ::Test::NozzleMirrorProbe;
    wxFont  m_font;
    int     m_v_gap;
    int     m_v_gap2;
    int     m_h_gap;
    int     m_em_unit;

    wxSize  m_bmp_mode_sz;
    wxSize  m_bmp_blinking_sz;
    wxPoint m_reset_hover_pos{wxDefaultPosition};
    void update_reset_hover(const wxPoint& pos);

    int     m_max_win_width{0};
    bool    m_header_actions{false};
    enum class HeaderAction { Idle, Edit, Reset };
    HeaderAction m_header_hover{HeaderAction::Idle};
    HeaderAction m_header_press{HeaderAction::Idle};
    void update_header_hover(const wxPoint& pos);
    void clear_header_interaction();
    void activate_at(wxMouseEvent& event);
    wxSize  layout_size(int width, int height) const;
    bool    m_is_valid{ true };
    bool    m_nozzle_mirror_enabled{false};
    bool    m_nozzle_mirror_refresh_pending{false};
    double  m_primary_nozzle_diameter{0.};
    bool refresh_nozzle_mirror_context();

    bool is_active() const { return m_is_valid && opt_group != nullptr && opt_group->custom_ctrl == this; }

    void trace_state(const char* event) const noexcept;
    void    update_layout_metrics();
    wxCoord calculate_line_height(const Line& line);

    struct FieldLayout {
        int label_x;
        int label_width;
        int buttons_x;
        int panel_x;
    };
    FieldLayout get_field_layout(const Line& line);
    bool uses_leading_action_layout(const Line& line);

    struct CtrlLine {
        wxCoord           width{ wxDefaultCoord };
        wxCoord           height{ wxDefaultCoord };
        OG_CustomCtrl*    ctrl    { nullptr };
        const Line&       og_line;

        bool draw_just_act_buttons  { false };
        bool draw_mode_bitmap       { true };
        bool is_visible             { true };
        bool is_focused             { false };
        bool has_right_widget_binding { false };
        bool showing_auto { false };
        wxRect rect_auto_input;
        wxCoord nozzle_mirror_base_height{0};
        bool nozzle_mirror_expanded{false};
        wxRect rect_nozzle_mirror;
        std::vector<wxRect> rects_nozzle_mirror_values;
        wxCoord control_height() const { return og_line.nozzle_diameter_mirror ? nozzle_mirror_base_height : height; }
        void update_nozzle_mirror_height();
        void render_nozzle_mirrors(wxDC& dc, wxCoord h_pos, wxCoord v_pos, Field* field);

        CtrlLine(   wxCoord         height,
                    OG_CustomCtrl*  ctrl,
                    const Line&     og_line,
                    bool            draw_just_act_buttons = false,
                    bool            draw_mode_bitmap = true);
        ~CtrlLine() { ctrl = nullptr; }

        int     get_max_win_width();
        void    correct_items_positions();
        void    msw_rescale();
        void    update_visibility(ConfigOptionMode mode);

        void render_separator(wxDC& dc, wxCoord v_pos);

        void    render(wxDC& dc, wxCoord h_pos, wxCoord v_pos);
        wxCoord draw_text      (wxDC& dc, wxPoint pos, const wxString& text, const wxColour* color, int width, bool is_main = false, wxRect* text_rect = nullptr);
        wxPoint draw_blinking_bmp(wxDC& dc, wxPoint pos, bool is_blinking);
        wxPoint draw_act_bmps(wxDC& dc, wxPoint pos, Field& field, size_t rect_id = 0, bool skip_vertical_adjust = false);
        wxCoord draw_edit_bmp(wxDC& dc, wxPoint pos, const wxBitmap& bmp_edit);
        bool    is_separator() const { return og_line.is_separator(); }
        void    ensure_rects_size(size_t size);
        void    update_multi_variant_height();
        void on_ctrl_widget_enter(wxMouseEvent& event);
        void on_ctrl_widget_leave(wxMouseEvent& event);

        std::vector<wxRect> rects_undo_icon;
        std::vector<wxRect> rects_undo_to_sys_icon;
        std::vector<wxRect> rects_edit_icon;
        wxRect              rect_label;
        std::vector<wxRect> rects_option_label;
        int focused_option = -1;
    };

    int label_column_start() const;
    int label_column_width(const Line& line) const;
    wxCoord include_multi_variant_width(const CtrlLine& line, wxCoord width);

    std::vector<CtrlLine> ctrl_lines;
    wxRegion m_exposed_field_area;

public:
    OG_CustomCtrl(  wxWindow* parent,
                    OptionsGroup* og,
                    const wxPoint& pos = wxDefaultPosition,
                    const wxSize& size = wxDefaultSize,
                    const wxValidator& val = wxDefaultValidator,
                    const wxString& name = wxEmptyString);
    ~OG_CustomCtrl();

    void    OnPaint(wxPaintEvent&);
    void    refresh_exposed_field_area(const wxRegion& exposed);
    void    OnMotion(wxMouseEvent& event);
    void    OnLeftDown(wxMouseEvent& event);
    void    OnLeaveWin(wxMouseEvent& event);

    void    init_ctrl_lines();
    void    use_header_layout();
    void    update_header_action_visibility();
    bool    update_visibility(ConfigOptionMode mode);
    void    correct_window_position(wxWindow* win, const Line& line, Field* field = nullptr);
    void    correct_widgets_position(wxSizer* widget, const Line& line, Field* field = nullptr);
    void    init_max_win_width();
    void    set_max_win_width(int max_win_width);
    int     get_max_win_width() { return m_max_win_width; }

    //BBS
    int    get_title_width() const;
    // BBS
    void fixup_items_positions();

    void    msw_rescale();
    void    sys_color_changed();

    wxPoint get_pos(const Line& line, Field* field = nullptr);
    int     get_height(const Line& line);

    void    update_line_height_for_field(const t_config_option_key& opt_id, bool refresh = true);
    void    recalculate_and_refresh();
    void    refresh_nozzle_mirror_values(const t_config_option_key& opt_id = {});

    wxPoint get_client_rect_point(const wxPoint& pos);
    void set_ctrl_widget_tooltip_binding(CtrlLine& line);

    void on_destroyed();
    void on_ctrl_widget_enter(wxMouseEvent& event);
    void on_ctrl_widget_leave(wxMouseEvent& event);

    OptionsGroup*  opt_group;

};

}}

#endif /* slic3r_OG_CustomCtrl_hpp_ */
