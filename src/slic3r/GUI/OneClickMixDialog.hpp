#ifndef slic3r_OneClickMixDialog_hpp_
#define slic3r_OneClickMixDialog_hpp_

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <wx/colour.h>
#include <wx/image.h>

#include "GUI_Utils.hpp"

class Button;
class ComboBox;
class wxPanel;
class wxStaticText;

namespace Slic3r {
namespace GUI {

class TexturePreviewCanvas;
class OneClickMixCatalog;

enum class OneClickMixMode {
    Smart,
    CMYW,
    CMYK,
    RYBK,
    RYBW,
    DoubleWallCMYW
};

struct OneClickMixRecipe {
    std::array<std::size_t, 3> source_color{{0, 0, 0}};
    std::array<std::size_t, 3> predicted_color{{0, 0, 0}};
    std::vector<unsigned int>  components; // 1-based material configuration slots
    std::vector<int>           ratios;     // percentages, sum = 100
    double                     delta_e2000{0.0};
    bool                       double_wall{false};
    std::vector<unsigned int>  inner_components;
    std::vector<int>           inner_ratios;
    std::array<std::size_t, 3> outer_color{{0, 0, 0}};
    std::array<std::size_t, 3> inner_color{{0, 0, 0}};
};

struct OneClickMixConfiguredMaterial {
    std::uint64_t id{0};
    std::string   library_id;
    std::string   material;
    std::string   color_name;
    std::string   official_hex;
};

struct OneClickMixResult {
    OneClickMixMode       mode{OneClickMixMode::Smart};
    int                   plate_index{0};
    std::array<int, 4>    filament_indices{{-1, -1, -1, -1}};
    std::vector<OneClickMixConfiguredMaterial> configured_materials;
    std::vector<OneClickMixRecipe> recipes;
};

struct OneClickMixPlatePreview {
    std::vector<std::array<float, 3>>       vertices;
    std::vector<std::array<int, 3>>         indices;
    std::vector<std::array<std::size_t, 3>> face_colors;
};

// Modal configuration and preview used by the Mixed Filaments header's
// one-click entry. The dialog deliberately owns no project data: the caller
// supplies the current physical-filament palette and consumes the selection.
class OneClickMixDialog : public DPIDialog
{
public:
    OneClickMixDialog(wxWindow* parent,
                      const std::vector<std::string>& physical_colors,
                      const std::vector<std::string>& filament_names,
                      const std::vector<std::string>& filament_types,
                      const std::vector<std::string>& filament_ids,
                      const std::vector<wxString>& plate_names,
                      const std::vector<OneClickMixPlatePreview>& plate_previews,
                      int current_plate_index = 0);
    ~OneClickMixDialog() override;

    OneClickMixResult get_result() const;

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    enum class FilamentSource { Original, Translucent };

    void build_ui();
    wxBoxSizer* create_mode_section(wxWindow* parent);
    wxBoxSizer* create_preview_section(wxWindow* parent);
    wxBoxSizer* create_filament_section(wxWindow* parent);
    wxBoxSizer* create_target_section(wxWindow* parent);
    wxBoxSizer* create_button_bar(wxWindow* parent);

    void select_filament_source(FilamentSource source);
    void select_mode(OneClickMixMode mode);
    void select_plate(int index);
    void rebuild_mode_previews();
    void rebuild_filament_selectors();
    void recompute_match();
    void refresh_preview();
    void refresh_target_colors();
    void refresh_filament_label_colors();
    void update_filament_source_tabs();
    void update_mode_buttons();
    void capture_mode_preview_if_needed();
    void refresh_mode_preview_bitmaps();
    bool selected_filaments_match_current() const;
    bool is_matching_mode_available(OneClickMixMode mode) const;

    std::array<wxColour, 4> base_colors_for_mode() const;
    std::array<wxColour, 4> selected_filament_colors() const;
    std::array<wxString, 4> base_labels_for_mode() const;
    std::array<int, 4> nearest_filament_indices(const std::array<wxColour, 4>& bases) const;

    std::vector<wxColour>             m_physical_colors;
    std::vector<std::string>          m_filament_names;
    std::vector<std::string>          m_filament_types;
    std::vector<wxString>             m_plate_names;
    std::vector<OneClickMixPlatePreview> m_plate_previews;
    FilamentSource                    m_filament_source{FilamentSource::Original};
    OneClickMixMode                   m_mode{OneClickMixMode::Smart};
    std::array<OneClickMixMode, 2>     m_source_modes{{OneClickMixMode::Smart, OneClickMixMode::CMYW}};
    std::vector<OneClickMixRecipe>    m_recipes;
    bool                              m_updating_selectors{false};
    bool                              m_smart_selection_customized{false};
    std::string                       m_catalog_library_id;
    std::vector<std::uint64_t>        m_catalog_option_ids;
    std::unique_ptr<OneClickMixCatalog> m_catalog;

    std::array<Button*, 2>            m_filament_source_tabs{};
    std::array<Button*, 6>            m_mode_buttons{};
    std::array<wxImage, 6>             m_mode_preview_images;
    std::array<wxStaticText*, 4>      m_filament_labels{{nullptr, nullptr, nullptr, nullptr}};
    std::array<ComboBox*, 4>          m_filament_combos{{nullptr, nullptr, nullptr, nullptr}};
    wxStaticText*                     m_filament_source_status{nullptr};
    Button*                          m_confirm_button{nullptr};
    ComboBox*                         m_plate_choice{nullptr};
    TexturePreviewCanvas*             m_original_preview{nullptr};
    TexturePreviewCanvas*             m_mixed_preview{nullptr};
    wxPanel*                          m_target_panel{nullptr};
    wxStaticText*                     m_target_count{nullptr};
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_OneClickMixDialog_hpp_
