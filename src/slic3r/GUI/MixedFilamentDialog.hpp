#ifndef slic3r_MixedFilamentDialog_hpp_
#define slic3r_MixedFilamentDialog_hpp_

#include <array>
#include "Widgets/StyledDialog.hpp"
#include <functional>
#include <string>
#include <vector>
#include <wx/bitmap.h>
#include <wx/panel.h>
#include <wx/tglbtn.h>
#include <wx/stattext.h>

#include "GUI_Utils.hpp"
#include "libslic3r/MixedFilament.hpp"

class Button;
class CheckBox;
class ComboBox;
class wxScrolledWindow;
class wxWrapSizer;
class wxTextCtrl;

namespace Slic3r {
namespace GUI {

class GradientCurveEditor;
class RatioLabelPanel;

struct MixedFilamentResult {
    std::vector<unsigned int> components;   // 1-based physical filament indices
    std::vector<int>          ratios;       // percentages, sum = 100
    bool gradient_enabled  = false;
    int  gradient_direction = 0;            // 0 = A→B, 1 = B→A  (only for 2-color)
    std::vector<unsigned int> inner_wall_filaments; // one shared recipe for all inner walls; 0 = follow mixed, 1..N = physical, N+1.. = other mixed
    // Photoshop-style custom curve. Type matches MixedFilament::gradient_curve
    // so the value can be assigned directly to / from a MixedFilament row
    // without per-call .points shimming. Empty -> use linear fallback.
    GradientCurve gradient_curve;
    // Per-part gradient: when true, the gradient is evaluated independently
    // for every distinct part of the model so a tall object and a short one
    // get their own full A->B ramp. Only meaningful for 2-color mixes.
    bool per_part_gradient = false;
    bool internal = false; // Hidden inner-wall helper when appended as part of a recipe transaction.
};

class MixedFilamentDialog : public StyledDialog
{
public:
    MixedFilamentDialog(wxWindow* parent,
                        const std::vector<std::string>& physical_colors,
                        const std::vector<std::string>& physical_names,
                        const std::vector<std::string>& physical_types = {},
                        size_t inner_wall_count = 1,
                        const std::vector<std::string>& mixed_names = {},
                        const std::vector<std::string>& mixed_colors = {},
                        const std::vector<unsigned int>& mixed_virtual_ids = {},
                        unsigned int exclude_mixed_id = 0,
                        bool inner_wall_mix_mode = false,
                        // Private inner mixtures use M1, M2, ... in owner list
                        // order; public mixtures keep their numeric filament ID.
                        const std::vector<unsigned int>& mixed_inner_mix_ordinals = {},
                        unsigned int stored_inner_mix_count = 0,
                        bool double_wall_mode = false);

    MixedFilamentDialog(wxWindow* parent,
                        const MixedFilamentResult& existing,
                        const std::vector<std::string>& physical_colors,
                        const std::vector<std::string>& physical_names,
                        const std::vector<std::string>& physical_types = {},
                        size_t inner_wall_count = 1,
                        const std::vector<std::string>& mixed_names = {},
                        const std::vector<std::string>& mixed_colors = {},
                        const std::vector<unsigned int>& mixed_virtual_ids = {},
                        unsigned int exclude_mixed_id = 0,
                        bool inner_wall_mix_mode = false,
                        const std::vector<unsigned int>& mixed_inner_mix_ordinals = {},
                        unsigned int stored_inner_mix_count = 0,
                        bool double_wall_mode = false);

    bool Show(bool show = true) override;

    MixedFilamentResult get_result() const;
    // The inner wall of a solid outer wall may be a mixed colour that does not
    // exist as a filament row yet. The builder receives the mix chosen inside
    // the dialog and returns the virtual filament ID it was stored under (0 on
    // failure); it is only called when the dialog is confirmed.
    using InnerMixBuilder = std::function<unsigned int(const std::vector<unsigned int>& components,
                                                       const std::vector<int>& ratios,
                                                       std::string& display_color)>;
    // Recommendations may create an ordinary mixture when the parent is confirmed.
    void set_inner_mix_builder(InnerMixBuilder builder)
    {
        m_inner_mix_builder = std::move(builder);
        rebuild_inner_wall_combos();
        refresh_inner_wall_actions();
    }

    // Existing mixtures are loaded into a draft. Their shared filament row is
    // updated in place only after this parent dialog is confirmed.
    using InnerMixUpdater = std::function<bool(unsigned int source_id,
                                               const std::vector<unsigned int>& components,
                                               const std::vector<int>& ratios,
                                               std::string& display_color)>;
    void set_inner_mix_updater(InnerMixUpdater updater)
    {
        m_inner_mix_updater = std::move(updater);
        refresh_inner_wall_actions();
    }

    // Loading a mixture never mutates the manager.
    using InnerMixLoader = std::function<bool(unsigned int filament_id, MixedFilamentResult& result)>;
    void set_inner_mix_loader(InnerMixLoader loader)
    {
        m_inner_mix_loader = std::move(loader);
        refresh_inner_wall_actions();
        update_preview();
    }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void build_ui();
    wxBoxSizer* create_preview_panel(wxWindow* parent);
    wxBoxSizer* create_material_selection(wxWindow* parent);
    void rebuild_material_rows();
    wxBoxSizer* create_ratio_slider(wxWindow* parent);
    wxBoxSizer* create_triangle_picker(wxWindow* parent);
    wxBoxSizer* create_gradient_section(wxWindow* parent);
    wxBoxSizer* create_inner_wall_selection(wxWindow* parent);
    // The explicit two-wall mode owns a single physical outer filament and
    // separate inner-wall choices; ordinary mixing is a separate dialog entry.
    void rebuild_inner_wall_combos();
    void refresh_inner_wall_selection();
    // Edits the selected mixture as a draft, retaining its stored identity.
    void on_edit_inner_mix(size_t wall_idx);
    void refresh_inner_wall_actions();
    bool commit_pending_inner_mixes();
    std::string pending_inner_mix_color(unsigned int filament_id) const;
    unsigned int inner_mix_ordinal(unsigned int filament_id) const;
    wxString filament_number(unsigned int filament_id) const;
    bool outer_wall_is_single_filament() const;
    bool inner_wall_requires_distinct_color() const;
    bool inner_wall_selection_visible() const;
    std::string inner_wall_composite_preview() const;
    wxBoxSizer* create_recommendation_grid(wxWindow* parent);
    wxBoxSizer* create_button_panel(wxWindow* parent);

    void on_filament_changed();
    void on_ratio_changed(int new_ratio_a);
    void on_gradient_toggled();
    void on_gradient_direction_changed();
    void on_gradient_curve_changed();
    void on_per_part_gradient_toggled();
    void on_add_material();
    void on_remove_material();
    void on_double_wall_recommendation_clicked(unsigned int outer_filament,
                                               const std::vector<unsigned int>& inner_components,
                                               const std::vector<int>& inner_ratios);
    bool inner_mix_matches(unsigned int filament_id, const std::vector<unsigned int>& components,
                           const std::vector<int>& ratios) const;
    void on_recommendation_clicked(unsigned int comp_a, unsigned int comp_b);
    void on_recommendation_clicked_triple(unsigned int a, unsigned int b, unsigned int c);
    void apply_manual_ratio(size_t idx, int value);
    void apply_dragged_triangle_ratio(int r0, int r1, int r2);
    void refresh_ratio_labels();
    void sync_triangle_weights_from_ratios();
    void start_ratio_editor(size_t idx, wxWindow* anchor, const wxRect& anchor_rect);
    void commit_ratio_editor(bool apply);
    void commit_ratio_editor_from_background(wxMouseEvent& e);
    void update_preview();
    void update_ok_button_state();
    void update_gradient_direction_items();
    void update_component_count_ui();
    // Picks dialog (width, height) based on current state so the gradient curve
    // editor and the recommendation list stay visible at the same time.
    wxSize compute_dialog_size() const;
    // Applies compute_dialog_size() while keeping the dialog centered.
    void apply_dialog_size();
    void rebuild_all_combos();
    void rebuild_recommendation_items();
    int recommendation_view_height() const;
    void layout_recommendations();
    void refresh_curve_editor_colors();
    void paint_warning_panel(wxPaintEvent& evt);

    wxBitmap make_swatch_bitmap(size_t idx);
    wxBitmap make_swatch_bitmap(const std::string& hex_color, const wxString& label);

    // Helpers for component/ratio access
    size_t          num_components() const { return m_result.components.size(); }
    unsigned int    comp(size_t i) const { return (i < m_result.components.size()) ? m_result.components[i] : 1; }
    int             ratio(size_t i) const { return (i < m_result.ratios.size()) ? m_result.ratios[i] : 0; }
    wxColour        comp_colour(size_t i) const;

    // The inner editor replaces this view while retaining its modal draft.
    MixedFilamentDialog*        m_replaced_dialog{nullptr};
    MixedFilamentResult         m_result;
    bool                        m_double_wall_enabled{false};
    std::vector<std::string>    m_physical_colors;
    std::vector<std::string>    m_physical_names;
    std::vector<std::string>    m_physical_types;
    wxString                    m_warning_msg;
    // One shared inner-wall selector; the nested mix builder has no wall selectors.
    size_t                      m_inner_wall_count{1};
    // Inner walls this row already carried when the dialog opened. They may stay
    // unchanged even when they equal the outer colour, because that is what the
    // row already prints; only a newly chosen inner wall has to differ.
    std::vector<unsigned int>   m_stored_inner_walls;

    // Available mixed filaments for inner wall selection
    std::vector<std::string>    m_mixed_names;
    std::vector<std::string>    m_mixed_colors;
    std::vector<unsigned int>   m_mixed_virtual_ids;   // virtual filament IDs of available mixed filaments
    std::vector<unsigned int>   m_mixed_inner_mix_ordinals; // 0 = public numeric ID, >0 = private M-number
    unsigned int                m_exclude_mixed_id{0}; // virtual ID to exclude (current filament in edit mode)

    // Combo item index -> 1-based physical filament index (per combo)
    std::vector<std::vector<unsigned int>> m_combo_to_physical;

    // UI controls
    wxPanel*                    m_preview_canvas{nullptr};
    wxPanel*                    m_summary_panel{nullptr};
    std::vector<ComboBox*>      m_combo_filaments;
    wxBoxSizer*                 m_material_rows_sizer{nullptr};
    wxPanel*                    m_ratio_bar{nullptr};
    wxPanel*                    m_triangle_panel{nullptr};
    RatioLabelPanel*            m_label_ratio_a{nullptr};
    RatioLabelPanel*            m_label_ratio_b{nullptr};
    wxStaticText*               m_material_selection_label{nullptr};
    wxWindow*                   m_recommendation_panel{nullptr};
    CheckBox*                   m_chk_gradient{nullptr};
    wxStaticText*               m_label_gradient{nullptr};
    ComboBox*                   m_combo_gradient_dir{nullptr};
    // A mixed colour assembled inside the dialog for one inner wall. It has no
    // committed filament ID until confirmation. Existing mixtures retain their
    // source ID on commit; all drafts use temporary IDs inside this dialog.
    struct PendingInnerMix {
        std::vector<unsigned int> components;
        std::vector<int>          ratios;
        std::string               color;
        std::string               label;
        unsigned int              source_id{0};
    };
    std::vector<ComboBox*>      m_combo_inner_walls;
    std::vector<Button*>        m_btn_edit_inner_mix;
    // Per inner wall: combo item index -> filament ID (1..N physical, N+1.. mixed).
    std::vector<std::vector<unsigned int>> m_inner_wall_item_ids;
    std::vector<PendingInnerMix> m_pending_inner_mixes;
    InnerMixBuilder             m_inner_mix_builder;
    InnerMixUpdater             m_inner_mix_updater;
    InnerMixLoader              m_inner_mix_loader;
    // The dialog only builds the mix of an inner wall: no inner-wall selection,
    // no gradient, and at least two different filaments are required.
    bool                        m_inner_wall_mix_mode{false};
    wxBoxSizer*                 m_inner_wall_sizer{nullptr};
    bool                        m_inner_wall_shown{false};
    wxBoxSizer*                 m_gradient_sizer{nullptr};
    GradientCurveEditor*        m_curve_editor{nullptr};
    wxBoxSizer*                 m_curve_sizer{nullptr};
    CheckBox*                   m_chk_per_part_gradient{nullptr};
    wxStaticText*               m_label_per_part_gradient{nullptr};
    wxBoxSizer*                 m_per_part_gradient_sizer{nullptr};
    Button*                     m_btn_add_material{nullptr};
    Button*                     m_btn_remove_material{nullptr};
    Button*                     m_btn_ok{nullptr};
    Button*                     m_btn_cancel{nullptr};
    wxBoxSizer*                 m_warning_sizer{nullptr};
    wxPanel*                    m_warning_panel{nullptr};

    wxBoxSizer*                 m_ratio_sizer{nullptr};
    wxBoxSizer*                 m_triangle_sizer{nullptr};
    wxBoxSizer*                 m_right_sizer{nullptr};

    wxWindow*                   m_upper_panel{nullptr};
    wxScrolledWindow*           m_recommendation_scroll{nullptr};
    wxWrapSizer*                m_recommendation_grid{nullptr};
    wxStaticText*               m_recommendation_hint{nullptr};

    wxPanel*                    m_ratio_editor_panel{nullptr};
    wxTextCtrl*                 m_ratio_editor{nullptr};
    wxWindow*                   m_ratio_editor_anchor{nullptr};
    size_t                      m_ratio_editor_idx{0};
    bool                        m_ratio_editor_committing{false};
    std::array<RatioLabelPanel*, 3> m_triangle_ratio_labels{nullptr, nullptr, nullptr};

    // Drag state
    bool   m_dragging{false};
    // Triangle picker drag point (barycentric weights)
    double m_tri_wx{0.333}, m_tri_wy{0.333}, m_tri_wz{0.334};

    // Cached triangle color bitmap (invalidated when colors or size change)
    wxBitmap m_tri_cache_bmp;
    wxColour m_tri_cache_c0, m_tri_cache_c1, m_tri_cache_c2;
    wxSize   m_tri_cache_size;
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_MixedFilamentDialog_hpp_
