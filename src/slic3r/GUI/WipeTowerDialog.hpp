#ifndef _WIPE_TOWER_DIALOG_H_
#define _WIPE_TOWER_DIALOG_H_

#include "Widgets/StyledDialog.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include <optional>
#include <wx/scrolwin.h>

#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/statbmp.h>
#include <wx/textctrl.h>
#include <wx/checkbox.h>
#include <wx/msgdlg.h>

#include "Plater.hpp"
#include "RammingChart.hpp"
class Button;
class Label;
class ComboBox;

struct WipingNozzleData {
    wxString           label;
    std::vector<double> matrix;
    std::optional<Slic3r::SharedFlushVolumes> shared;
    bool               merge_on_edit { false };
    std::vector<int>   min_flush_volumes;
    int                nozzle_volume { 0 };
};


class RammingPanel : public wxPanel {
public:
    RammingPanel(wxWindow* parent);
    RammingPanel(wxWindow* parent,const std::string& data);
    std::string get_parameters();

private:
    Chart* m_chart = nullptr;
    wxSpinCtrl* m_widget_volume = nullptr;
    wxSpinCtrl* m_widget_ramming_line_width_multiplicator = nullptr;
    wxSpinCtrl* m_widget_ramming_step_multiplicator = nullptr;
    wxSpinCtrlDouble* m_widget_time = nullptr;
    int m_ramming_step_multiplicator;
    int m_ramming_line_width_multiplicator;
      
    void line_parameters_changed();
};


class RammingDialog : public Slic3r::GUI::DialogWindow {
public:
    RammingDialog(wxWindow* parent,const std::string& parameters);    
    std::string get_parameters() { return m_output_data; }
private:
    RammingPanel* m_panel_ramming = nullptr;
    std::string m_output_data;
};

class WipingPanel : public wxPanel {
public:
    // BBS
    WipingPanel(wxWindow* parent, const WipingNozzleData& data, const std::vector<float>& extruders,
        const std::vector<std::string>& extruder_colours, unsigned int filament_count, Button* calc_button,
        double flush_multiplier);
    std::vector<double> read_matrix_values();
    bool was_recalculated() const { return m_recalculated; }
    std::vector<float> read_extruders_values();
    bool load_matrix(const std::vector<double>& matrix, const std::vector<int>& extra_flush_volume, int nozzle_volume);
    void toggle_advanced(bool user_action = false);
    void layout_matrix_rows(const std::vector<wxPanel*>& rows);
    void calc_flushing_volumes();
    void msw_rescale();
    wxBoxSizer* create_calc_btn_sizer(wxWindow* parent);

    double get_flush_multiplier()
    {
        if (m_flush_multiplier_ebox == nullptr)
            return 1.f;

        if (m_shared && m_flush_multiplier_ebox->GetValue() == wxString::Format("%.2f", m_initial_multiplier))
            return m_initial_multiplier;
        return wxAtof(m_flush_multiplier_ebox->GetValue());
    }

private:
    int column_width();
    void fill_in_matrix();
    bool advanced_matches_simple();
    int calc_flushing_volume(const wxColour& from, const wxColour& to,int min_flush_volume);
    void update_warning_texts();
    void update_reset_button();
    void on_set_sys_value();    
    std::vector<wxSpinCtrl*> m_old;
    std::vector<wxSpinCtrl*> m_new;
    std::vector<std::vector<wxTextCtrl*>> edit_boxes;
    std::vector<wxColour> m_colours;
    unsigned int m_number_of_extruders  = 0;
    bool m_advanced                     = false;
	wxPanel*	m_page_simple = nullptr;
	wxPanel*	m_page_advanced = nullptr;
    wxPanel* header_line_panel = nullptr;
    wxBoxSizer*	m_sizer = nullptr;
    wxBoxSizer* m_sizer_simple = nullptr;
    wxBoxSizer* m_sizer_advanced = nullptr;
    wxGridSizer* m_gridsizer_advanced = nullptr;
    wxButton* m_widget_button     = nullptr;
    Label* m_tip_message_label = nullptr;
    ScalableButton *m_btn_reset = nullptr;
    std::vector<wxStaticBitmap *> icon_list1;
    std::vector<wxStaticBitmap *> icon_list2;

    std::vector<int>       m_min_flush_volume;
    const int m_max_flush_volume;
    int                    m_type_flush_volume;

    wxTextCtrl* m_flush_multiplier_ebox = nullptr;
    wxStaticText* m_min_flush_label = nullptr;
    wxStaticText* m_type_flush_label      = nullptr;

    std::vector<double> m_matrix;
    std::optional<Slic3r::SharedFlushVolumes> m_shared;
    double m_initial_multiplier;
    bool m_recalculated { false };
    void refresh_shared_matrix();
};





class WipingDialog : public Slic3r::GUI::StyledDialog
{
public:
    WipingDialog(wxWindow* parent, const std::vector<WipingNozzleData>& nozzle_data,
        const std::vector<float>& extruders, const std::vector<std::string>& extruder_colours, double flush_multiplier);
    std::vector<double> get_matrix() const   { return m_output_matrix; }
    bool was_recalculated() const { return m_panel_wiping && m_panel_wiping->was_recalculated(); }
    std::vector<float> get_extruders() const { return m_output_extruders; }

    double get_flush_multiplier()
    {
        if (m_panel_wiping == nullptr)
            return 1.f;

        return m_panel_wiping->get_flush_multiplier();
    }

    void on_dpi_changed(const wxRect &suggested_rect) override;
   
private:
    bool commit_current_nozzle();
    bool switch_nozzle(size_t nozzle_id);

    WipingPanel*  m_panel_wiping  = nullptr;
    ComboBox*     m_nozzle_choice = nullptr;
    std::vector<WipingNozzleData> m_nozzle_data;
    size_t        m_current_nozzle_id { 0 };
    std::vector<double> m_output_matrix;
    std::vector<float> m_output_extruders;
    wxScrolledWindow* m_scroll = nullptr;
};

#endif  // _WIPE_TOWER_DIALOG_H_
