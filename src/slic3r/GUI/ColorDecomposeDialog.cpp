#include "ColorDecomposeDialog.hpp"
#include "Widgets/DialogRaster.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <numeric>
#include <set>
#include <wx/sizer.h>
#include <wx/dcclient.h>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/wupdlock.h>
#include "wx/graphics.h"

#include "I18N.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "DoubleWallConfig.hpp"
#include "format.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DropDown.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "wxExtensions.hpp"
#include "ColorDecomposeSupport.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/ColorDecomposeKM.hpp"

namespace Slic3r {
namespace GUI {

static const char* decompose_usage_mode(DecomposeMode mode)
{
    switch (mode) {
    case DecomposeMode::MaterialList:              return "material_list";
    case DecomposeMode::CMYW:
    case DecomposeMode::TranslucentCMYW:           return "cmyw";
    case DecomposeMode::RYBW:                      return "rybw";
    case DecomposeMode::DoubleWallCMYW:
    case DecomposeMode::DoubleWallTranslucentCMYW: return "double_wall_cmyw";
    case DecomposeMode::DoubleWallRYBW:            return "double_wall_rybw";
    }
    return nullptr;
}

static constexpr int filament_selector_height = 30;
static constexpr int dialog_width = 756;
static constexpr int dialog_height = 725;

static wxColour color_decompose_dialog_background()
{
    return wxGetApp().dark_mode() ? DialogStyle::Chrome() : DialogStyle::Sidebar();
}

static wxColour color_decompose_secondary_text()
{
    return wxColour(wxGetApp().dark_mode() ? "#B2BAC6" : "#686D79");
}

// Standard CMYW base colors
static const wxColour CMYW_CYAN(0, 255, 255);
static const wxColour CMYW_MAGENTA(255, 0, 255);
static const wxColour CMYW_YELLOW(255, 255, 0);
static const wxColour CMYW_WHITE(255, 255, 255);

// Standard RYBW base colors
static const wxColour RYBW_RED(255, 0, 0);
static const wxColour RYBW_YELLOW(255, 255, 0);
static const wxColour RYBW_BLUE(0, 0, 255);
static const wxColour RYBW_WHITE(255, 255, 255);

static size_t mode_index(DecomposeMode mode)
{
    return static_cast<size_t>(mode);
}

static bool is_double_wall_mode(DecomposeMode mode)
{
    return mode == DecomposeMode::DoubleWallCMYW || mode == DecomposeMode::DoubleWallRYBW ||
           mode == DecomposeMode::DoubleWallTranslucentCMYW;
}

static bool is_primary_mode_card(DecomposeMode mode)
{
    return mode == DecomposeMode::MaterialList || mode == DecomposeMode::CMYW ||
           mode == DecomposeMode::RYBW || mode == DecomposeMode::TranslucentCMYW;
}

static bool is_standard_double_wall_card(DecomposeMode mode)
{
    return mode == DecomposeMode::DoubleWallCMYW || mode == DecomposeMode::DoubleWallRYBW ||
           mode == DecomposeMode::DoubleWallTranslucentCMYW;
}

static ColorDecomposeRecipeMode recipe_mode_for(DecomposeMode mode)
{
    if (mode == DecomposeMode::TranslucentCMYW || mode == DecomposeMode::DoubleWallTranslucentCMYW)
        return ColorDecomposeRecipeMode::TranslucentCMYW;
    return mode == DecomposeMode::RYBW || mode == DecomposeMode::DoubleWallRYBW
        ? ColorDecomposeRecipeMode::RYBW : ColorDecomposeRecipeMode::CMYW;
}

static ColorDecomposeRgb wx_colour_to_recipe_rgb(const wxColour& color)
{
    return {
        static_cast<unsigned char>(color.Red()),
        static_cast<unsigned char>(color.Green()),
        static_cast<unsigned char>(color.Blue())
    };
}

static wxColour hex_to_wx_colour(const std::string& hex, const wxColour& fallback)
{
    wxColour color(hex);
    return color.IsOk() ? color : fallback;
}

static bool same_rgb(const wxColour& lhs, const wxColour& rhs)
{
    return lhs.Red() == rhs.Red() && lhs.Green() == rhs.Green() && lhs.Blue() == rhs.Blue();
}

static DecomposeBaseColor standard_base_color_from_key(const std::string& key)
{
    if (key == "Cyan")    return DecomposeBaseColor::Cyan;
    if (key == "Magenta") return DecomposeBaseColor::Magenta;
    if (key == "Yellow")  return DecomposeBaseColor::Yellow;
    if (key == "White")   return DecomposeBaseColor::White;
    if (key == "Red")     return DecomposeBaseColor::Red;
    if (key == "Green")   return DecomposeBaseColor::Green;
    if (key == "Blue")    return DecomposeBaseColor::Blue;
    return DecomposeBaseColor::None;
}

static wxColour pure_color_for_base(DecomposeBaseColor base)
{
    switch (base) {
    case DecomposeBaseColor::Cyan:    return CMYW_CYAN;
    case DecomposeBaseColor::Magenta: return CMYW_MAGENTA;
    case DecomposeBaseColor::Yellow:  return CMYW_YELLOW;
    case DecomposeBaseColor::White:   return CMYW_WHITE;
    case DecomposeBaseColor::Red:     return RYBW_RED;
    case DecomposeBaseColor::Blue:    return RYBW_BLUE;
    default:                          return *wxBLACK;
    }
}

static DecomposeBaseColor standard_base_color_for(DecomposeMode mode, const wxColour& color)
{
    if (mode == DecomposeMode::CMYW) {
        if (same_rgb(color, CMYW_CYAN))    return DecomposeBaseColor::Cyan;
        if (same_rgb(color, CMYW_MAGENTA)) return DecomposeBaseColor::Magenta;
        if (same_rgb(color, CMYW_YELLOW))  return DecomposeBaseColor::Yellow;
        if (same_rgb(color, CMYW_WHITE))   return DecomposeBaseColor::White;
    } else if (mode == DecomposeMode::RYBW) {
        if (same_rgb(color, RYBW_RED))     return DecomposeBaseColor::Red;
        if (same_rgb(color, RYBW_YELLOW))  return DecomposeBaseColor::Yellow;
        if (same_rgb(color, RYBW_BLUE))    return DecomposeBaseColor::Blue;
        if (same_rgb(color, RYBW_WHITE))   return DecomposeBaseColor::White;
    }
    return DecomposeBaseColor::None;
}

static ColorDecomposeResult to_dialog_result(const ColorDecomposeRecipeResult& recipe,
                                             const wxColour& fallback)
{
    ColorDecomposeResult result;
    result.mode = recipe.mode == ColorDecomposeRecipeMode::TranslucentCMYW
        ? DecomposeMode::TranslucentCMYW
        : (recipe.mode == ColorDecomposeRecipeMode::MaterialList ? DecomposeMode::MaterialList
           : (recipe.mode == ColorDecomposeRecipeMode::RYBW ? DecomposeMode::RYBW : DecomposeMode::CMYW));
    result.matched_color = hex_to_wx_colour(recipe.matched_color_hex, fallback);
    for (const auto& comp_recipe : recipe.components) {
        DecomposeComponent comp;
        comp.colour = hex_to_wx_colour(comp_recipe.color_hex, fallback);
        comp.ratio = comp_recipe.ratio;
        comp.filament_index = static_cast<int>(comp_recipe.filament_index);
        comp.base_color = standard_base_color_from_key(comp_recipe.base_color);
        if (comp.base_color == DecomposeBaseColor::None)
            comp.base_color = standard_base_color_for(result.mode, comp.colour);
        result.components.push_back(comp);
    }
    return result;
}

static wxPanel* create_h_divider(wxWindow* parent, int fixed_width = -1)
{
    const int h = parent->FromDIP(1);
    int w = fixed_width > 0 ? fixed_width : -1;
    auto* panel = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(w, h));
    panel->SetMinSize(wxSize(w, h));
    if (fixed_width > 0)
        panel->SetMaxSize(wxSize(fixed_width, h));
    panel->SetBackgroundColour(DialogStyle::Divider());
    return panel;
}

static wxStaticText* create_mode_group_label(wxWindow* parent, const wxString& text)
{
    auto* label = new wxStaticText(parent, wxID_ANY, text);
    label->SetFont(Label::Body_16);
    label->SetForegroundColour(color_decompose_secondary_text());
    return label;
}

static wxPanel* create_beta_badge(wxWindow* parent)
{
    const wxSize badge_size = parent->FromDIP(wxSize(42, 22));
    auto* badge = new wxPanel(parent, wxID_ANY, wxDefaultPosition, badge_size, wxBORDER_NONE);
    badge->SetMinSize(badge_size);
    badge->SetMaxSize(badge_size);
    badge->SetBackgroundStyle(wxBG_STYLE_PAINT);
    badge->Bind(wxEVT_PAINT, [badge](wxPaintEvent&) {
        const bool dark = wxGetApp().dark_mode();
        const wxColour parent_background = DialogStyle::Surface();
        const wxColour badge_background(dark ? "#4B3B24" : "#FFF3D6");

        wxAutoBufferedPaintDC dc(badge);
        dc.SetBackground(wxBrush(parent_background));
        dc.Clear();
        wxGCDC paint(dc);
        paint.SetPen(*wxTRANSPARENT_PEN);
        paint.SetBrush(wxBrush(badge_background));
        paint.DrawRoundedRectangle(badge->GetClientRect(), badge->FromDIP(4));
        paint.SetFont(Label::Body_12);
        paint.SetTextForeground(wxColour("#E9BB63"));
        const wxSize text_size = paint.GetTextExtent("Beta");
        const wxSize size = badge->GetClientSize();
        paint.DrawText("Beta", (size.x - text_size.x) / 2, (size.y - text_size.y) / 2);
    });
    return badge;
}

static void match_parent_bg(wxWindow* w, const wxColour& bg)
{
    w->SetBackgroundColour(bg);
}

// Extract base material type by removing common prefixes ("Hyper ", "Generic ")
// and suffixes (" Basic"). For example:
//   "Hyper PLA"     -> "PLA"
//   "Generic PLA"   -> "PLA"
//   "PLA Basic"     -> "PLA"
//   "PETG"          -> "PETG"
//   "Hyper PETG"    -> "PETG"
static std::string extract_base_type(const std::string& type)
{
    std::string result = type;
    // Remove common prefixes
    static const std::vector<std::string> prefixes = {"Hyper ", "Generic "};
    for (const auto& prefix : prefixes) {
        if (result.size() > prefix.size() && result.substr(0, prefix.size()) == prefix) {
            result = result.substr(prefix.size());
            break;
        }
    }
    // Remove " Basic" suffix
    static const std::string basic_suffix = " Basic";
    if (result.size() > basic_suffix.size() &&
        result.substr(result.size() - basic_suffix.size()) == basic_suffix) {
        result = result.substr(0, result.size() - basic_suffix.size());
    }
    return result;
}

static bool material_type_matches(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty())
        return false;
    // Direct match or Basic suffix match
    if (a == b || a == b + " Basic" || b == a + " Basic")
        return true;
    // Compare base types (e.g., "Hyper PLA" and "Generic PLA" both -> "PLA")
    return extract_base_type(a) == extract_base_type(b);
}

void ColorDecomposeDialog::resize_to_content()
{
    m_limit_warning_panel->InvalidateBestSize();
    m_content_panel->InvalidateBestSize();
    wxSize size = FromDIP(wxSize(dialog_width, dialog_height));
    size.IncTo(ClientToWindowSize(GetSizer()->GetMinSize()));
    if (GetSize() != size)
        SetSize(size);
    Layout();
}


ColorDecomposeDialog::ColorDecomposeDialog(wxWindow* parent,
                                           int filament_idx,
                                           const wxColour& target_color,
                                           const std::vector<std::string>& physical_colors,
                                           const std::vector<std::string>& filament_names,
                                           const std::vector<std::string>& filament_types,
                                           size_t current_filament_count,
                                           size_t max_filament_count,
                                           std::vector<size_t> physical_config_indices,
                                           bool allow_double_wall, size_t pending_physical)
    : StyledDialog(parent, wxID_ANY, _L("Decompose Color"), wxDefaultPosition,
                   wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_filament_idx(filament_idx)
    , m_target_color(target_color)
    , m_physical_colors(physical_colors)
    , m_filament_names(filament_names)
    , m_filament_types(filament_types)
    , m_current_filament_count(current_filament_count)
    , m_max_filament_count(max_filament_count)
    , m_pending_physical(pending_physical)
    , m_allow_double_wall(allow_double_wall)
    , m_physical_config_indices(std::move(physical_config_indices))
{
    for (const auto& t : m_filament_types) {
        if (std::find(m_project_types.begin(), m_project_types.end(), t) == m_project_types.end())
            m_project_types.push_back(t);
    }

    if (m_filament_idx >= 0 && static_cast<size_t>(m_filament_idx) < m_filament_types.size())
        m_preferred_type = m_filament_types[m_filament_idx];
    else if (!m_project_types.empty())
        m_preferred_type = m_project_types.front();

    build_ui();
    wxGetApp().UpdateDlgDarkUI(this);

    const wxColour dialog_background = color_decompose_dialog_background();
    const wxColour content_background = DialogStyle::Surface();
    auto apply_background = [](wxWindow* window, const wxColour& background) {
        if (!window)
            return;
        window->SetBackgroundColour(background);
        for (wxWindow* child : window->GetChildren()) {
            if (dynamic_cast<wxStaticText*>(child) || dynamic_cast<wxStaticBitmap*>(child) || dynamic_cast<::CheckBox*>(child))
                child->SetBackgroundColour(background);
        }
        window->Refresh();
    };
    apply_background(this, dialog_background);
    apply_background(m_content_panel, content_background);
    if (m_type_combo) {
        m_type_combo->SetBackgroundColour(content_background);
        m_type_combo->SetBackgroundColor(content_background);
    }
    apply_background(m_arb_column_panel, content_background);
    apply_background(m_card_cmyw ? m_card_cmyw->GetParent() : nullptr, content_background);
    apply_background(m_card_double_cmyw ? m_card_double_cmyw->GetParent() : nullptr, content_background);
    apply_background(m_card_material_list, content_background);
    apply_background(m_card_cmyw, content_background);
    apply_background(m_card_rybw, content_background);
    apply_background(m_card_translucent_cmyw, content_background);
    apply_background(m_card_double_cmyw, content_background);
    apply_background(m_card_double_rybw, content_background);
    apply_background(m_card_double_translucent_cmyw, content_background);
    apply_background(m_limit_warning_panel, content_background);
    m_btn_cancel->GetParent()->SetBackgroundColour(DialogStyle::Chrome());

    const wxColour primary_mode_label_color = color_decompose_secondary_text();
    if (m_arb_mode_label)
        m_arb_mode_label->SetForegroundColour(primary_mode_label_color);
    if (m_standard_mode_label)
        m_standard_mode_label->SetForegroundColour(primary_mode_label_color);
    if (m_double_mode_label)
        m_double_mode_label->SetForegroundColour(primary_mode_label_color);

    update_card_visibility();
    compute_decomposition();
    update_matched_color_display();
    update_ok_button_state();
    enforce_type_combo_height();
    resize_to_content();
    // The double-wall row is measured after its recipes are available. Center
    // using that final width so the added mode does not extend off the parent.
    CenterOnParent();
}

void ColorDecomposeDialog::enforce_type_combo_height()
{
    if (!m_type_combo)
        return;

    const int height = FromDIP(filament_selector_height);
    m_type_combo->SetMinSize(wxSize(-1, height));
    m_type_combo->SetMaxSize(wxSize(-1, height));

    wxSize size = m_type_combo->GetSize();
    if (size.y != height) {
        size.y = height;
        m_type_combo->SetSize(size);
    }
}

void ColorDecomposeDialog::on_dpi_changed(const wxRect& suggested_rect)
{
    (void)suggested_rect;
    enforce_type_combo_height();
    update_mode_card_contents();
    if (m_chk_replace_target)
        m_chk_replace_target->Rescale();
    RefreshDialogChrome();
}

ColorDecomposeResult ColorDecomposeDialog::get_result() const
{
    ColorDecomposeResult result = m_result;
    result.replace_target_on_model = m_chk_replace_target && m_chk_replace_target->IsEnabled() && m_chk_replace_target->GetValue();
    return result;
}

void ColorDecomposeDialog::build_ui()
{
    SetBackgroundColour(color_decompose_dialog_background());

    auto* main_sizer = new wxBoxSizer(wxVERTICAL);
    m_content_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    m_content_panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_content_panel->SetBackgroundColour(DialogStyle::Surface());
    m_content_panel->Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(m_content_panel);
        dc.SetBackground(wxBrush(GetBackgroundColour()));
        dc.Clear();

        const wxSize size = m_content_panel->GetClientSize();
        const int radius = FromDIP(8);
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(m_content_panel->GetBackgroundColour()));
            gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);
        } else {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(m_content_panel->GetBackgroundColour()));
            dc.DrawRoundedRectangle(0, 0, size.x, size.y, radius);
        }
    });

    auto* content_sizer = new wxBoxSizer(wxVERTICAL);
    const int selector_side_margin = FromDIP(16);
    const int selector_top_gap = FromDIP(16);
    const int target_section_side_margin = FromDIP(16);
    const int content_side_margin = FromDIP(16);
    const int target_section_top_gap = FromDIP(18);

    content_sizer->AddSpacer(selector_top_gap);
    content_sizer->Add(create_filament_selector(m_content_panel), 0, wxEXPAND | wxLEFT | wxRIGHT, selector_side_margin);
    content_sizer->AddSpacer(target_section_top_gap);
    content_sizer->Add(create_target_color_section(m_content_panel), 0, wxEXPAND | wxLEFT | wxRIGHT, target_section_side_margin);
    content_sizer->AddSpacer(FromDIP(20));
    content_sizer->Add(create_h_divider(m_content_panel), 0, wxEXPAND | wxLEFT | wxRIGHT, target_section_side_margin);
    content_sizer->AddSpacer(FromDIP(24));
    content_sizer->Add(create_mode_selection_section(m_content_panel), 0, wxEXPAND | wxLEFT | wxRIGHT, content_side_margin);
    content_sizer->AddSpacer(FromDIP(24));
    content_sizer->AddStretchSpacer();
    m_content_panel->SetSizer(content_sizer);

    main_sizer->AddSpacer(FromDIP(16));
    main_sizer->Add(m_content_panel, 1, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
    main_sizer->AddSpacer(FromDIP(16));
    // Texture import has no physical target slot; its mapping is applied by the caller.
    if (m_filament_idx >= 0) {
        auto* replacement = new wxBoxSizer(wxHORIZONTAL);
        m_chk_replace_target = new ::CheckBox(this);
        m_chk_replace_target->SetName("color_decompose.replace_target");
        m_chk_replace_target->SetValue(false);
        replacement->Add(m_chk_replace_target, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        auto* label = new wxStaticText(this, wxID_ANY,
            _L("Replace the target color on models with the mixing result"));
        label->SetFont(Label::Body_13);
        label->SetForegroundColour(DialogStyle::Text());
        label->Wrap(FromDIP(dialog_width - 64));
        label->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) {
            if (m_chk_replace_target->IsEnabled())
                m_chk_replace_target->SetValue(!m_chk_replace_target->GetValue());
        });
        replacement->Add(label, 1, wxALIGN_CENTER_VERTICAL);
        main_sizer->Add(replacement, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(24));
    }
    main_sizer->Add(create_button_panel(this), 0, wxEXPAND);
    SetDialogContentSizer(main_sizer, true);
    SetSize(FromDIP(wxSize(dialog_width, dialog_height)));
}

wxBoxSizer* ColorDecomposeDialog::create_filament_selector(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);

    m_type_combo = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                wxSize(-1, FromDIP(filament_selector_height)), 0, nullptr, wxCB_READONLY);
    m_type_combo->SetFont(Label::Body_13);
    m_type_combo->SetBackgroundColour(parent->GetBackgroundColour());
    m_type_combo->SetBackgroundColor(parent->GetBackgroundColour());

    m_combo_item_types.clear();

    int default_sel = -1;

    // --- Group 1: Project Filament List (project filament types support MaterialList) ---
    m_type_combo->AppendGroupHeader(_L("Project Filament List"));
    m_combo_item_types.push_back(std::string());

    // Add all project filament types (including Hyper PLA)
    for (size_t i = 0; i < m_project_types.size(); ++i) {
        const std::string& type = m_project_types[i];
        int idx = m_type_combo->Append(wxString::FromUTF8(type));
        m_combo_item_types.push_back(type);
        if (type == m_preferred_type && default_sel < 0)
            default_sel = idx;
    }

    // --- Group 2: Standard palettes, grouped by their actual filament family ---
    m_type_combo->AppendGroupHeader(_L("Standard Mode Recommendations"));
    m_combo_item_types.push_back(std::string());

    for (const char* type : {kDecomposeHyperPlaType, kDecomposeHyperPlaTranslucentType}) {
        int idx = m_type_combo->Append(wxString::FromUTF8(type));
        m_combo_item_types.push_back(type);
        if (m_preferred_type == type && default_sel < 0)
            default_sel = idx;
    }

    // Fallback: select first non-header item
    if (default_sel < 0) {
        for (int i = 0; i < static_cast<int>(m_combo_item_types.size()); ++i) {
            if (!m_combo_item_types[i].empty()) {
                default_sel = i;
                break;
            }
        }
    }

    if (default_sel >= 0) {
        m_type_combo->SetSelection(default_sel);
        m_last_valid_sel = default_sel;
    }

    m_type_combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) {
        evt.StopPropagation();
        int sel = m_type_combo->GetSelection();
        // Skip group headers (empty type string)
        if (sel < 0 || static_cast<size_t>(sel) >= m_combo_item_types.size()
            || m_combo_item_types[sel].empty()) {
            // Revert to last valid selection
            if (m_last_valid_sel >= 0 && m_last_valid_sel < static_cast<int>(m_combo_item_types.size())
                && !m_combo_item_types[m_last_valid_sel].empty()) {
                m_type_combo->SetSelection(m_last_valid_sel);
            }
            enforce_type_combo_height();
            m_content_panel->Layout();
            return;
        }

        wxWindowUpdateLocker update_locker(this);
        m_preferred_type = m_combo_item_types[sel];
        m_last_valid_sel = sel;
        update_card_visibility();
        compute_decomposition();
        update_matched_color_display();
        enforce_type_combo_height();
        Layout();
        m_content_panel->Layout();
        Refresh(false);
    });

    enforce_type_combo_height();
    sizer->Add(m_type_combo, 1, wxEXPAND);
    return sizer;
}

class ColorDecomposeSwatch final : public wxPanel
{
public:
    ColorDecomposeSwatch(wxWindow* parent, const wxColour& colour, int size)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(size, size)), m_colour(colour)
    {
        SetMinSize(wxSize(size, size));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &ColorDecomposeSwatch::OnPaint, this);
    }

    void SetColour(const wxColour& colour)
    {
        m_colour = colour;
        Refresh(false);
    }

private:
    void OnPaint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        wxRect fill = GetClientRect();
        dc.SetPen(*wxTRANSPARENT_PEN);

        // Keep white and low-contrast colours distinguishable from the card.
        constexpr double low_contrast = 16.0;
        if (StateColor::GetColorDifference(m_colour, *wxWHITE) < low_contrast ||
            StateColor::GetColorDifference(m_colour, GetParent()->GetBackgroundColour()) < low_contrast) {
            dc.SetBrush(wxBrush(wxColour(wxGetApp().dark_mode() ? "#7C8794" : "#9199A6")));
            dc.DrawRectangle(fill);
            fill.Deflate(FromDIP(1));
        }

        dc.SetBrush(wxBrush(m_colour));
        dc.DrawRectangle(fill);
    }

    wxColour m_colour;
};

wxBoxSizer* ColorDecomposeDialog::create_target_color_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);

    auto* label = new wxStaticText(parent, wxID_ANY, _L("Target Color"));
    label->SetFont(Label::Head_14);
    label->SetForegroundColour(DialogStyle::Text());
    sizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(19));

    auto* target_swatch = new ColorDecomposeSwatch(parent, m_target_color, FromDIP(32));
    sizer->Add(target_swatch, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));

    m_target_rgb_text = new wxStaticText(parent, wxID_ANY,
        wxString::Format(_L("RGB: %d, %d, %d"), m_target_color.Red(), m_target_color.Green(), m_target_color.Blue()));
    m_target_rgb_text->SetFont(Label::Body_13);
    m_target_rgb_text->SetForegroundColour(DialogStyle::Text());
    sizer->Add(m_target_rgb_text, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));

    auto* arrow_text = new wxStaticText(parent, wxID_ANY, wxString::FromUTF8("\xe2\x86\x92"));
    arrow_text->SetForegroundColour(DialogStyle::Text());
    sizer->Add(arrow_text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));

    m_matched_swatch = new ColorDecomposeSwatch(parent, m_target_color, FromDIP(32));
    sizer->Add(m_matched_swatch, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));

    m_matched_rgb_text = new wxStaticText(parent, wxID_ANY,
        wxString::Format(_L("RGB: %d, %d, %d"), m_target_color.Red(), m_target_color.Green(), m_target_color.Blue()));
    m_matched_rgb_text->SetFont(Label::Body_13);
    m_matched_rgb_text->SetForegroundColour(DialogStyle::Text());
    sizer->Add(m_matched_rgb_text, 1, wxALIGN_CENTER_VERTICAL);

    return sizer;
}

wxPanel* ColorDecomposeDialog::create_mode_card(wxWindow* parent, DecomposeMode mode,
                                                 const wxString& title)
{
    const bool primary_card = is_primary_mode_card(mode);
    const bool standard_double_card = is_standard_double_wall_card(mode);
    const int pad = FromDIP(12);
    const int title_top_pad = FromDIP(primary_card ? 18 : 12);
    const int title_side_pad = FromDIP(primary_card ? 18 : (standard_double_card ? 16 : 12));
    const int divider_side_pad = FromDIP(primary_card ? 18 : (standard_double_card ? 16 : 8));
    const int colors_left_pad = FromDIP(primary_card ? 43 : 12);
    const int colors_right_pad = FromDIP(primary_card ? 43 : 12);

    auto* card = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    card->SetBackgroundColour(DialogStyle::Surface());
    card->SetBackgroundStyle(wxBG_STYLE_PAINT);

    auto* card_sizer = new wxBoxSizer(wxVERTICAL);

    auto* title_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto* title_label = new wxStaticText(card, wxID_ANY, title);
    title_label->SetFont(Label::Body_14);
    title_label->SetForegroundColour(DialogStyle::Text());
    match_parent_bg(title_label, card->GetBackgroundColour());
    title_sizer->Add(title_label, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    auto* chk = new ::CheckBox(card);
    chk->SetValue(mode == m_selected_mode);
    match_parent_bg(chk, card->GetBackgroundColour());
    switch (mode) {
    case DecomposeMode::MaterialList: m_chk_material_list = chk; break;
    case DecomposeMode::CMYW:         m_chk_cmyw = chk; break;
    case DecomposeMode::RYBW:           m_chk_rybw = chk; break;
    case DecomposeMode::DoubleWallCMYW: m_chk_double_cmyw = chk; break;
    case DecomposeMode::DoubleWallRYBW: m_chk_double_rybw = chk; break;
    case DecomposeMode::DoubleWallTranslucentCMYW: m_chk_double_translucent_cmyw = chk; break;
    case DecomposeMode::TranslucentCMYW: m_chk_translucent_cmyw = chk; break;
    }
    chk->Bind(wxEVT_TOGGLEBUTTON, [this, mode](wxCommandEvent& e) {
        select_mode(mode);
        e.Skip();
    });
    title_sizer->Add(chk, 0, wxALIGN_CENTER_VERTICAL);

    card_sizer->AddSpacer(title_top_pad);
    card_sizer->Add(title_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT, title_side_pad);

    card_sizer->AddSpacer(FromDIP(8));
    card_sizer->Add(create_h_divider(card), 0, wxEXPAND | wxLEFT | wxRIGHT, divider_side_pad);

    auto* colors_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto* colors_row_sizer = new wxBoxSizer(wxHORIZONTAL);
    colors_row_sizer->AddSpacer(colors_left_pad);
    colors_row_sizer->Add(colors_sizer, 1, wxEXPAND);
    colors_row_sizer->AddSpacer(colors_right_pad);
    card_sizer->Add(colors_row_sizer, 0, wxEXPAND | wxTOP | wxBOTTOM, pad);

    // Two-wall cards describe two stacked walls rather than one row of mixture
    // components, so they get their own vertical area: one line per wall with
    // its role and the recipe it prints. Only one of the two areas is shown,
    // depending on whether the card represents a double-wall mode.
    auto* wall_rows_sizer = new wxBoxSizer(wxVERTICAL);
    card_sizer->Add(wall_rows_sizer, 0, wxEXPAND | wxTOP | wxBOTTOM, pad);
    card_sizer->Show(wall_rows_sizer, false);

    auto& controls = m_mode_cards[mode_index(mode)];
    controls.card = card;
    controls.components_sizer = colors_sizer;
    controls.components_container_sizer = colors_row_sizer;
    controls.wall_rows_sizer = wall_rows_sizer;

    card->SetSizer(card_sizer);
    wxSize card_size = FromDIP(wxSize(140, 122));
    if (is_primary_mode_card(mode))
        card_size = FromDIP(wxSize(214, 156));
    else if (is_standard_double_wall_card(mode))
        card_size = FromDIP(wxSize(330, 164));
    card->SetMinSize(card_size);
    card->SetMaxSize(card_size);
    card->SetSize(card_size);

    card->Bind(wxEVT_PAINT, [this, card, mode](wxPaintEvent&) {
        wxBufferedPaintDC dc(card);
        const wxSize sz = card->GetClientSize();
        const wxColour card_background = card->GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(card_background));
        dc.Clear();

        const bool selected = (m_selected_mode == mode);
        const wxColour border_col = selected ? wxColour("#1FCA63") : DialogStyle::Divider();
        const int border_width = FromDIP(selected ? 2 : 1);
        const int radius = FromDIP(is_primary_mode_card(mode) ? 6 : 8);
        const int inner_width = std::max(0, sz.x - 2 * border_width);
        const int inner_height = std::max(0, sz.y - 2 * border_width);
        const int inner_radius = std::max(0, radius - border_width);

        // Fill the border and its inner area as two concentric rounded rectangles.
        // This keeps all four edges at exactly the same thickness on every DPI.
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(border_col));
            gc->DrawRoundedRectangle(0, 0, sz.x, sz.y, radius);
            gc->SetBrush(wxBrush(card_background));
            gc->DrawRoundedRectangle(border_width, border_width,
                                     inner_width, inner_height, inner_radius);
        } else {
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(border_col));
            dc.DrawRoundedRectangle(0, 0, sz.x, sz.y, radius);
            dc.SetBrush(wxBrush(card_background));
            dc.DrawRoundedRectangle(border_width, border_width,
                                    inner_width, inner_height, inner_radius);
        }
    });

    std::function<void(wxWindow*)> bind_click;
    bind_click = [this, mode, chk, &bind_click](wxWindow* w) {
        if (w == chk || dynamic_cast<::CheckBox*>(w))
            return;
        w->Bind(wxEVT_LEFT_UP, [this, mode](wxMouseEvent&) {
            select_mode(mode);
        });
        w->SetCursor(wxCursor(wxCURSOR_HAND));
        for (auto* child : w->GetChildren())
            bind_click(child);
    };
    bind_click(card);

    return card;
}

wxBoxSizer* ColorDecomposeDialog::create_mode_selection_section(wxWindow* parent)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* section_label = new wxStaticText(parent, wxID_ANY, _L("Select Color Decomposition"));
    section_label->SetFont(Label::Head_14);
    section_label->SetForegroundColour(DialogStyle::Text());
    sizer->Add(section_label, 0, wxBOTTOM, FromDIP(20));

    auto* modes_sizer = new wxBoxSizer(wxHORIZONTAL);

    // --- Arbitrary mode column (wrapped in a panel so the whole column hides together) ---
    m_arb_column_panel = new wxPanel(parent, wxID_ANY);
    m_arb_column_panel->SetBackgroundColour(DialogStyle::Surface());
    auto* arb_col = new wxBoxSizer(wxVERTICAL);
    {
        m_arb_mode_label = create_mode_group_label(m_arb_column_panel, _L("Arbitrary Mode"));
        arb_col->Add(m_arb_mode_label, 0, wxBOTTOM, FromDIP(8));

        m_card_material_list = create_mode_card(m_arb_column_panel, DecomposeMode::MaterialList,
            _L("Material List"));
        arb_col->Add(m_card_material_list, 0, wxEXPAND);
    }
    m_arb_column_panel->SetSizer(arb_col);
    modes_sizer->Add(m_arb_column_panel, 0, wxEXPAND | wxRIGHT, FromDIP(16));

    // --- Standard mode column ---
    auto* standard_panel = new wxPanel(parent, wxID_ANY);
    standard_panel->SetBackgroundColour(DialogStyle::Surface());
    auto* std_col = new wxBoxSizer(wxVERTICAL);
    {
        m_standard_mode_label = create_mode_group_label(standard_panel, _L("Standard Mode"));
        std_col->Add(m_standard_mode_label, 0, wxBOTTOM, FromDIP(8));

        auto* cards_sizer = new wxBoxSizer(wxHORIZONTAL);

        m_card_cmyw = create_mode_card(standard_panel, DecomposeMode::CMYW, _L("CMYW"));
        cards_sizer->Add(m_card_cmyw, 0, wxRIGHT, FromDIP(16));

        m_card_rybw = create_mode_card(standard_panel, DecomposeMode::RYBW, _L("RYBW"));
        cards_sizer->Add(m_card_rybw, 0);

        m_card_translucent_cmyw = create_mode_card(standard_panel, DecomposeMode::TranslucentCMYW, _L("CMYW"));
        cards_sizer->Add(m_card_translucent_cmyw, 0);

        std_col->Add(cards_sizer, 0, wxEXPAND);
    }
    standard_panel->SetSizer(std_col);
    modes_sizer->Add(standard_panel, 0, wxEXPAND);
    sizer->Add(modes_sizer, 0, wxEXPAND);

    // The double-wall group starts a second row at the same left edge as
    // Arbitrary Mode, independent of whether the arbitrary card is available.
    auto* double_panel = new wxPanel(parent, wxID_ANY);
    double_panel->SetBackgroundColour(DialogStyle::Surface());
    auto* double_group = new wxBoxSizer(wxVERTICAL);
    auto* double_header = new wxBoxSizer(wxHORIZONTAL);
    m_double_mode_label = create_mode_group_label(double_panel, _L("Standard Double-wall Mode"));
    double_header->Add(m_double_mode_label, 0, wxALIGN_CENTER_VERTICAL);
    double_header->Add(create_beta_badge(double_panel), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    double_group->Add(double_header, 0, wxBOTTOM, FromDIP(12));

    auto* double_cards_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_card_double_cmyw = create_mode_card(double_panel, DecomposeMode::DoubleWallCMYW, _L("Two-wall CMYW"));
    double_cards_sizer->Add(m_card_double_cmyw, 0, wxEXPAND | wxRIGHT, FromDIP(16));
    m_card_double_rybw = create_mode_card(double_panel, DecomposeMode::DoubleWallRYBW, _L("Two-wall RYBW"));
    double_cards_sizer->Add(m_card_double_rybw, 0, wxEXPAND);
    m_card_double_translucent_cmyw = create_mode_card(
        double_panel, DecomposeMode::DoubleWallTranslucentCMYW, _L("Two-wall CMYW"));
    double_cards_sizer->Add(m_card_double_translucent_cmyw, 0, wxEXPAND);
    double_group->Add(double_cards_sizer, 0, wxEXPAND);
    double_panel->SetSizer(double_group);
    sizer->Add(double_panel, 0, wxEXPAND | wxTOP, FromDIP(20));

    m_no_card_hint = new wxStaticText(parent, wxID_ANY,
        _L("At least two filaments of the same material type are required for decomposition"));
    m_no_card_hint->SetFont(Label::Body_13);
    m_no_card_hint->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#909090")));
    m_no_card_hint->Wrap(FromDIP(400));
    m_no_card_hint->Hide();
    sizer->Add(m_no_card_hint, 0, wxTOP, FromDIP(8));

    m_limit_warning_panel = new wxPanel(parent, wxID_ANY);
    m_limit_warning_panel->SetBackgroundColour(DialogStyle::Surface());
    auto* warning_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto* warn_bmp = new wxStaticBitmap(m_limit_warning_panel, wxID_ANY,
        create_scaled_bitmap("obj_warning", m_limit_warning_panel, 16),
        wxDefaultPosition, wxSize(FromDIP(16), FromDIP(16)));
    m_limit_warning_text = new wxStaticText(m_limit_warning_panel, wxID_ANY, wxEmptyString);
    m_limit_warning_text->SetFont(Label::Body_13);
    m_limit_warning_text->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#D32F2F")));
    m_limit_warning_text->Wrap(FromDIP(400));
    warning_sizer->Add(warn_bmp, 0, wxALIGN_TOP | wxRIGHT, FromDIP(6));
    warning_sizer->Add(m_limit_warning_text, 1, wxEXPAND);
    m_limit_warning_panel->SetSizer(warning_sizer);
    m_limit_warning_panel->Hide();
    sizer->Add(m_limit_warning_panel, 0, wxEXPAND | wxTOP, FromDIP(8));

    return sizer;
}

wxPanel* ColorDecomposeDialog::create_button_panel(wxWindow* parent)
{
    auto* panel = new wxPanel(parent);
    DialogStyle::StyleFooter(*panel);

    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    const wxSize button_size = FromDIP(DialogStyle::action_size_dip());

    m_btn_cancel = new Button(panel, _L("Cancel"));
    DialogStyle::StyleAction(*m_btn_cancel);
    m_btn_cancel->SetMinSize(button_size);
    m_btn_cancel->SetPaddingSize(FromDIP(wxSize(10, 0)));
    m_btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

    m_btn_ok = new Button(panel, _L("OK"));
    DialogStyle::StyleAction(*m_btn_ok, true);
    m_btn_ok->SetMinSize(button_size);
    m_btn_ok->SetPaddingSize(FromDIP(wxSize(10, 0)));
    m_btn_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const bool translucent = m_preferred_type == kDecomposeHyperPlaTranslucentType;
        const char* mode = decompose_usage_mode(m_selected_mode);
        if (mode && (translucent || m_preferred_type == kDecomposeHyperPlaType))
            wxGetApp().track_usage_event("model_color_decompose_confirm",
                {{"type", translucent ? "hyper_pla_translucent" : "hyper_pla"}, {"mode", mode}});
        EndModal(wxID_OK);
    });

    sizer->AddStretchSpacer();
    sizer->Add(m_btn_cancel, 0, wxALIGN_CENTER_VERTICAL);
    sizer->AddSpacer(FromDIP(8));
    sizer->Add(m_btn_ok, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
    DialogStyle::SetFooterActions(*panel, sizer);

    return panel;
}

void ColorDecomposeDialog::select_mode(DecomposeMode mode)
{
    if (!m_allow_double_wall && is_double_wall_mode(mode))
        return;
    const DecomposeMode previous_mode = m_selected_mode;
    m_selected_mode = mode;
    m_result = m_mode_results[mode_index(mode)];
    update_card_styles(previous_mode);
    update_matched_color_display();
    update_ok_button_state();
}

void ColorDecomposeDialog::update_card_styles(DecomposeMode previous_mode)
{
    auto refresh_mode = [this](DecomposeMode card_mode) {
        wxPanel* card = nullptr;
        ::CheckBox* checkbox = nullptr;
        switch (card_mode) {
        case DecomposeMode::MaterialList:
            card = m_card_material_list;
            checkbox = m_chk_material_list;
            break;
        case DecomposeMode::CMYW:
            card = m_card_cmyw;
            checkbox = m_chk_cmyw;
            break;
        case DecomposeMode::RYBW:
            card = m_card_rybw;
            checkbox = m_chk_rybw;
            break;
        case DecomposeMode::DoubleWallCMYW:
            card = m_card_double_cmyw;
            checkbox = m_chk_double_cmyw;
            break;
        case DecomposeMode::DoubleWallRYBW:
            card = m_card_double_rybw;
            checkbox = m_chk_double_rybw;
            break;
        case DecomposeMode::DoubleWallTranslucentCMYW:
            card = m_card_double_translucent_cmyw;
            checkbox = m_chk_double_translucent_cmyw;
            break;
        case DecomposeMode::TranslucentCMYW:
            card = m_card_translucent_cmyw;
            checkbox = m_chk_translucent_cmyw;
            break;
        }

        const bool selected = (m_selected_mode == card_mode);
        if (checkbox && checkbox->GetValue() != selected)
            checkbox->SetValue(selected);
        if (card)
            card->Refresh(false);
    };

    refresh_mode(previous_mode);
    if (previous_mode != m_selected_mode)
        refresh_mode(m_selected_mode);
}

void ColorDecomposeDialog::update_card_visibility()
{
    // Count physical filaments of the same type (excluding the source filament)
    int same_type_count = 0;
    for (size_t i = 0; i < m_filament_types.size(); ++i) {
        if (static_cast<int>(i) == m_filament_idx)
            continue;
        if (material_type_matches(m_filament_types[i], m_preferred_type))
            ++same_type_count;
    }

    // MaterialList: requires at least 2 same-type filaments (excluding source)
    bool show_arb = (same_type_count >= 2);

    // Each standard palette belongs to its own physical filament family.
    const bool is_hyper_pla = (m_preferred_type == kDecomposeHyperPlaType);
    bool show_cmyw = is_hyper_pla;
    bool show_rybw = is_hyper_pla;
    const bool show_translucent = (m_preferred_type == kDecomposeHyperPlaTranslucentType);
    const bool show_double_cmyw = m_allow_double_wall && show_cmyw;
    const bool show_double_rybw = m_allow_double_wall && show_rybw;
    const bool show_double_translucent = m_allow_double_wall && show_translucent;

    if (m_arb_column_panel)   m_arb_column_panel->Show(show_arb);
    if (m_card_material_list) m_card_material_list->Show(show_arb);
    if (m_card_cmyw)          m_card_cmyw->Show(show_cmyw);
    if (m_card_rybw)          m_card_rybw->Show(show_rybw);
    if (m_card_double_cmyw)   m_card_double_cmyw->Show(show_double_cmyw);
    if (m_card_double_rybw)   m_card_double_rybw->Show(show_double_rybw);
    if (m_card_double_translucent_cmyw) m_card_double_translucent_cmyw->Show(show_double_translucent);
    if (m_card_translucent_cmyw) m_card_translucent_cmyw->Show(show_translucent);
    // Hide each standard group together with its heading.
    if (m_card_cmyw)         m_card_cmyw->GetParent()->Show(show_cmyw || show_rybw || show_translucent);
    if (m_card_double_cmyw)  m_card_double_cmyw->GetParent()->Show(show_double_cmyw || show_double_rybw || show_double_translucent);

    bool any_visible = show_arb || show_cmyw || show_rybw || show_translucent;
    if (m_no_card_hint)
        m_no_card_hint->Show(!any_visible);

    // Auto-select a visible mode when current selection becomes hidden
    if (any_visible) {
        bool cur_visible = false;
        if (m_selected_mode == DecomposeMode::MaterialList && show_arb)  cur_visible = true;
        if (m_selected_mode == DecomposeMode::CMYW && show_cmyw)         cur_visible = true;
        if (m_selected_mode == DecomposeMode::RYBW && show_rybw)         cur_visible = true;
        if (m_selected_mode == DecomposeMode::DoubleWallCMYW && show_double_cmyw) cur_visible = true;
        if (m_selected_mode == DecomposeMode::DoubleWallRYBW && show_double_rybw) cur_visible = true;
        if (m_selected_mode == DecomposeMode::DoubleWallTranslucentCMYW && show_double_translucent) cur_visible = true;
        if (m_selected_mode == DecomposeMode::TranslucentCMYW && show_translucent) cur_visible = true;
        if (!cur_visible) {
            if (show_arb)       select_mode(DecomposeMode::MaterialList);
            else if (show_cmyw) select_mode(DecomposeMode::CMYW);
            else if (show_translucent) select_mode(DecomposeMode::TranslucentCMYW);
            else                select_mode(DecomposeMode::RYBW);
        }
    }

    Layout();
    update_ok_button_state();
}

void ColorDecomposeDialog::update_filament_limit_warning()
{
    if (!m_limit_warning_panel || !m_limit_warning_text)
        return;

    size_t missing_new = 0;
    if (m_missing_calculator) {
        missing_new = m_missing_calculator(m_result);
    } else {
        const size_t source_physical_idx = m_filament_idx >= 0 ? static_cast<size_t>(m_filament_idx) : size_t(-1);
        const std::vector<size_t>* indices =
            m_physical_config_indices.empty() ? nullptr : &m_physical_config_indices;
        missing_new = count_decompose_new_physical_filaments(
            m_result, m_physical_colors, m_filament_types, source_physical_idx, indices);
    }
    // CMYW/RYBW 单色 (components.size() == 1) 不会创建 mixed filament，
    // 但仍可能需要新增 1 个 base color 物理耗材。RYBW 同理。计算 needed 时
    // 需考虑“新增物理耗材”而不只是“创建混色槽位”。
    const bool creates_mixed = m_result.components.size() >= 2 || is_double_wall_mode(m_result.mode);
    const bool creates_new_physical = missing_new > 0;
    bool same_double_wall_recipe = is_double_wall_mode(m_result.mode) &&
        m_result.components.size() == m_result.inner_wall_components.size();
    for (size_t i = 0; same_double_wall_recipe && i < m_result.components.size(); ++i) {
        same_double_wall_recipe = m_result.components[i].base_color == m_result.inner_wall_components[i].base_color &&
                                  m_result.components[i].ratio == m_result.inner_wall_components[i].ratio;
    }
    const size_t mixed_slots = is_double_wall_mode(m_result.mode)
        ? (same_double_wall_recipe ? 1 : (m_result.inner_wall_components.size() >= 2 ? 2 : 1))
        : (creates_mixed ? 1 : 0);
    // Reserve every mixed row required by the selected recipe.
    // +1 仅为“创建 mixed filament”预留槽位；纯单色场景不创建混色则不加。
    const size_t needed = m_current_filament_count + missing_new + mixed_slots;
    const bool physical_overflow = m_physical_colors.size() + m_pending_physical + missing_new > kMaxPhysicalFilaments;
    const bool blocked = (creates_mixed || creates_new_physical) &&
                         (physical_overflow || needed > m_max_filament_count);

    const bool was_shown = m_limit_warning_panel->IsShown();

    if (!blocked) {
        if (was_shown) {
            m_limit_warning_panel->Hide();
            resize_to_content();
            CenterOnParent();
        }
        return;
    }

    wxString mode_name;
    switch (m_selected_mode) {
    case DecomposeMode::CMYW:         mode_name = _L("CMYW"); break;
    case DecomposeMode::RYBW:         mode_name = _L("RYBW"); break;
    case DecomposeMode::MaterialList:    mode_name = _L("Material List"); break;
    case DecomposeMode::DoubleWallCMYW: mode_name = _L("Two-wall CMYW"); break;
    case DecomposeMode::DoubleWallRYBW: mode_name = _L("Two-wall RYBW"); break;
    case DecomposeMode::DoubleWallTranslucentCMYW: mode_name = "Hyper PLA-Translucent " + _L("Two-wall CMYW"); break;
    case DecomposeMode::TranslucentCMYW: mode_name = "Hyper PLA-Translucent CMYW"; break;
    }

    const wxString warning_text = format_wxstr(
        _L("The material list supports at most %1% colors. After %2% decomposition, the material count would exceed %1%. Please delete unused filaments on the main screen before decomposing."),
        physical_overflow ? kMaxPhysicalFilaments : m_max_filament_count, mode_name);

    // Show first so the panel is laid out and the text control gets its real
    // width, then wrap to that width so the paragraph fills the content area.
    m_limit_warning_panel->Show();
    Layout();
    const int avail = m_limit_warning_text->GetClientSize().x;
    m_limit_warning_text->SetLabel(warning_text);
    if (avail > FromDIP(50))
        m_limit_warning_text->Wrap(avail);

    resize_to_content();
    if (!was_shown)
        CenterOnParent();
}

void ColorDecomposeDialog::set_missing_physical_calculator(std::function<size_t(const ColorDecomposeResult&)> fn)
{
    m_missing_calculator = std::move(fn);
    update_ok_button_state();
}

void ColorDecomposeDialog::update_ok_button_state()
{
    if (!m_btn_ok) return;
    update_filament_limit_warning();
    bool any_card_visible = (m_card_material_list && m_card_material_list->IsShown())
                         || (m_card_cmyw && m_card_cmyw->IsShown())
                         || (m_card_rybw && m_card_rybw->IsShown())
                         || (m_card_double_cmyw && m_card_double_cmyw->IsShown())
                         || (m_card_double_rybw && m_card_double_rybw->IsShown())
                         || (m_card_double_translucent_cmyw && m_card_double_translucent_cmyw->IsShown())
                         || (m_card_translucent_cmyw && m_card_translucent_cmyw->IsShown());
    const bool blocked = m_limit_warning_panel && m_limit_warning_panel->IsShown();
    m_btn_ok->Enable(any_card_visible && !blocked && !m_result.components.empty());
    if (m_chk_replace_target)
        m_chk_replace_target->Enable(m_btn_ok->IsEnabled());
}

void ColorDecomposeDialog::update_mode_card_content(DecomposeMode mode)
{
    auto& controls = m_mode_cards[mode_index(mode)];
    auto* sizer = controls.components_sizer;
    auto* components_container = controls.components_container_sizer;
    auto* wall_rows = controls.wall_rows_sizer;
    auto* card = controls.card;
    if (!sizer || !components_container || !wall_rows || !card)
        return;

    sizer->Clear(true);
    wall_rows->Clear(true);
    const ColorDecomposeResult& result = m_mode_results[mode_index(mode)];
    // Every double-wall card keeps separate inner/outer recipe rows, including
    // equal wall colours, so the layout always describes what each wall prints.
    const bool show_wall_rows = is_double_wall_mode(mode);
    const int wall_side_pad = FromDIP(is_standard_double_wall_card(mode) ? 16 : 12);
    if (auto* card_sizer = card->GetSizer()) {
        card_sizer->Show(components_container, !show_wall_rows);
        card_sizer->Show(wall_rows, show_wall_rows);
    }

    const int plus_gap  = FromDIP(24);
    const wxFont& ratio_font = Label::Body_13;
    auto bind_select = [this, mode](wxWindow* w) {
        w->Bind(wxEVT_LEFT_UP, [this, mode](wxMouseEvent&) {
            select_mode(mode);
        });
        w->SetCursor(wxCursor(wxCURSOR_HAND));
    };

    if (show_wall_rows) {
        // 双墙是分层而不是混色：每行一层墙，直接列出该墙用到的基色及其比例，
        // 例如“内墙 [色块] 20% + [色块] 80%”。拆解时这些颜色可能还没成为
        // 物理耗材，所以这里不写槽位号，也不再出现“新建”占位。
        const bool standard_double_wall = is_standard_double_wall_card(mode);
        const int swatch_sz = FromDIP(standard_double_wall ? 22 : 20);
        const int role_to_swatch_gap = FromDIP(standard_double_wall ? 12 : 8);
        const int wall_row_gap = FromDIP(standard_double_wall ? 14 : 6);
        struct WallLine {
            wxString label;
            const std::vector<DecomposeComponent>* recipe;
        };
        const WallLine lines[2] = {
            {_L("Inner wall"), &result.inner_wall_components},
            {_L("Outer wall"), &result.components},
        };
        int role_width = 0;
        std::array<wxStaticText*, 2> roles{};
        if (standard_double_wall)
            role_width = FromDIP(72);
        for (size_t i = 0; i < 2; ++i) {
            auto* line = new wxBoxSizer(wxHORIZONTAL);

            auto* role = new wxStaticText(card, wxID_ANY, lines[i].label);
            role->SetFont(ratio_font);
            role->SetForegroundColour(DialogStyle::Text());
            match_parent_bg(role, card->GetBackgroundColour());
            bind_select(role);
            line->Add(role, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, role_to_swatch_gap);
            roles[i] = role;
            if (!standard_double_wall)
                role_width = std::max(role_width, role->GetBestSize().x);

            const std::vector<DecomposeComponent>& recipe = *lines[i].recipe;
            for (size_t c = 0; c < recipe.size(); ++c) {
                if (c > 0) {
                    // 同一层墙内的多个基色是混色关系，用 “+” 串起来。
                    auto* plus = new wxStaticText(card, wxID_ANY, "+");
                    plus->SetFont(ratio_font);
                    plus->SetForegroundColour(color_decompose_secondary_text());
                    match_parent_bg(plus, card->GetBackgroundColour());
                    bind_select(plus);
                    line->Add(plus, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(4));
                }
                auto* swatch = new ColorDecomposeSwatch(card, recipe[c].colour, swatch_sz);
                bind_select(swatch);
                line->Add(swatch, 0, wxALIGN_CENTER_VERTICAL);

                const wxString ratio = wxString::Format("%d%%", recipe[c].ratio);
                auto* ratio_text = new wxStaticText(card, wxID_ANY, ratio);
                ratio_text->SetFont(ratio_font);
                ratio_text->SetForegroundColour(color_decompose_secondary_text());
                match_parent_bg(ratio_text, card->GetBackgroundColour());
                bind_select(ratio_text);
                line->Add(ratio_text, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(4));
            }
            auto* line_container = new wxBoxSizer(wxHORIZONTAL);
            line_container->AddSpacer(wall_side_pad);
            line_container->Add(line, 1, wxEXPAND);
            line_container->AddSpacer(wall_side_pad);
            wall_rows->Add(line_container, 0, wxEXPAND | (i > 0 ? wxTOP : 0), wall_row_gap);
        }

        card->SetToolTip(wxString::Format(_L("Inner wall first, then the outer wall, each with the recipe it prints. "
                                              "Wall count: 2; outer-wall width: %.2f mm."),
                                          double_wall_outer_thickness()));

        // Measure the controls with their actual fonts. Do not clip longer
        // three/four-colour recipes or translated wall names to a fixed width.
        for (auto* role : roles) {
            role->SetMinSize(wxSize(role_width, -1));
            if (standard_double_wall)
                role->SetMaxSize(wxSize(role_width, -1));
        }
        const wxSize content_size = card->GetSizer()->CalcMin();
        const int card_w = standard_double_wall ? FromDIP(330)
                                                : std::max(content_size.x, FromDIP(200));
        const int card_h = standard_double_wall ? FromDIP(164)
                                                : std::max(content_size.y, FromDIP(136));
        const wxSize card_size(card_w, card_h);
        card->SetMinSize(card_size);
        card->SetMaxSize(card_size);
        card->SetSize(card_size);
        card->Layout();
        card->Refresh();
        return;
    }

    const bool primary_card = is_primary_mode_card(mode);
    const std::vector<DecomposeComponent>& components = result.components;
    const size_t count = components.size();
    if (count == 0) {
        card->Layout();
        card->Refresh();
        return;
    }

    const int swatch_sz = FromDIP(24);

    for (size_t i = 0; i < count; ++i) {
        auto* col = new wxBoxSizer(wxVERTICAL);
        auto* swatch = new ColorDecomposeSwatch(card, components[i].colour, swatch_sz);
        bind_select(swatch);
        col->Add(swatch, 0, wxALIGN_CENTER_HORIZONTAL);
        auto* ratio_text = new wxStaticText(card, wxID_ANY, wxString::Format("%d%%", components[i].ratio));
        ratio_text->SetFont(ratio_font);
        ratio_text->SetForegroundColour(DialogStyle::Text());
        match_parent_bg(ratio_text, card->GetBackgroundColour());
        bind_select(ratio_text);
        col->Add(ratio_text, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(primary_card ? 6 : 4));
        sizer->Add(col, 0, wxALIGN_TOP);

        if (i + 1 < count) {
            sizer->AddStretchSpacer();
            auto* plus_panel = new wxPanel(card, wxID_ANY, wxDefaultPosition, wxSize(plus_gap, swatch_sz));
            plus_panel->SetMinSize(wxSize(plus_gap, swatch_sz));
            plus_panel->SetMaxSize(wxSize(plus_gap, swatch_sz));
            plus_panel->SetBackgroundColour(card->GetBackgroundColour());
            auto* plus_sizer = new wxBoxSizer(wxVERTICAL);
            auto* plus_label = new wxStaticText(plus_panel, wxID_ANY, "+");
            plus_label->SetFont(Label::Body_13);
            plus_label->SetForegroundColour(DialogStyle::Text());
            match_parent_bg(plus_label, card->GetBackgroundColour());
            bind_select(plus_panel);
            bind_select(plus_label);
            plus_sizer->AddStretchSpacer();
            plus_sizer->Add(plus_label, 0, wxALIGN_CENTER_HORIZONTAL);
            plus_sizer->AddStretchSpacer();
            plus_panel->SetSizer(plus_sizer);
            sizer->Add(plus_panel, 0, wxALIGN_TOP);
            sizer->AddStretchSpacer();
        }
    }

    // Size the card so it tightly fits its content:
    //  - width: enough for swatches + plus + "NN%" labels (no extra padding)
    //  - height: enough for title + swatch + ratio label (no extra padding)
    // Both dimensions are bound by an upper limit to prevent the card from
    // stretching with the parent sizer.
    const int card_min_width = primary_card
        ? FromDIP(214)
        : FromDIP(140 + (count > 2 ? static_cast<int>(count - 2) * 36 : 0));
    const int card_max_width  = card_min_width;
    const int card_min_height = FromDIP(primary_card ? 156 : 122);
    const int card_max_height = card_min_height;
    card->SetMinSize(wxSize(card_min_width, card_min_height));
    card->SetMaxSize(wxSize(card_max_width, card_max_height));

    card->Layout();
    card->Refresh();
}

void ColorDecomposeDialog::update_mode_card_contents()
{
    update_mode_card_content(DecomposeMode::MaterialList);
    update_mode_card_content(DecomposeMode::CMYW);
    update_mode_card_content(DecomposeMode::RYBW);
    update_mode_card_content(DecomposeMode::DoubleWallCMYW);
    update_mode_card_content(DecomposeMode::DoubleWallRYBW);
    update_mode_card_content(DecomposeMode::DoubleWallTranslucentCMYW);
    update_mode_card_content(DecomposeMode::TranslucentCMYW);
    // Recipe changes can alter a group's best size after its cards were built.
    const std::array<wxWindow*, 3> groups{
        m_arb_column_panel, m_card_cmyw->GetParent(), m_card_double_cmyw->GetParent()};
    for (auto* group : groups)
        group->InvalidateBestSize();
    resize_to_content();
    // A group can keep the same overall width while its individual cards change.
    for (auto* group : groups)
        group->Layout();
}

void ColorDecomposeDialog::update_matched_color_display()
{
    if (!m_result.matched_color.IsOk())
        m_result.matched_color = m_target_color;

    if (m_matched_swatch)
        m_matched_swatch->SetColour(m_result.matched_color);
    if (m_matched_rgb_text) {
        m_matched_rgb_text->SetLabel(wxString::Format(_L("RGB: %d, %d, %d"),
            m_result.matched_color.Red(), m_result.matched_color.Green(), m_result.matched_color.Blue()));
    }
}

bool ColorDecomposeDialog::try_build_single_base_result(DecomposeMode mode, ColorDecomposeResult& out) const
{
    if (mode != DecomposeMode::CMYW && mode != DecomposeMode::RYBW && mode != DecomposeMode::TranslucentCMYW)
        return false;

    static const DecomposeBaseColor cmyw_bases[] = {
        DecomposeBaseColor::Cyan, DecomposeBaseColor::Magenta,
        DecomposeBaseColor::Yellow, DecomposeBaseColor::White
    };
    static const DecomposeBaseColor rybw_bases[] = {
        DecomposeBaseColor::Red, DecomposeBaseColor::Yellow,
        DecomposeBaseColor::Blue, DecomposeBaseColor::White
    };
    const DecomposeBaseColor* bases = (mode != DecomposeMode::RYBW) ? cmyw_bases : rybw_bases;
    const size_t base_count = (mode != DecomposeMode::RYBW)
        ? sizeof(cmyw_bases) / sizeof(cmyw_bases[0])
        : sizeof(rybw_bases) / sizeof(rybw_bases[0]);

    const std::string target_hex = decompose_normalize_color_hex(
        m_target_color.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());

    for (size_t i = 0; i < base_count; ++i) {
        const DecomposeBaseColor base = bases[i];
        DecomposeOfficialComponent official =
            lookup_decompose_official_component(m_preferred_type, mode, base, pure_color_for_base(base));
        if (decompose_normalize_color_hex(official.color_hex) != target_hex)
            continue;

        out = ColorDecomposeResult{};
        out.mode = mode;
        out.matched_color = hex_to_wx_colour(official.color_hex, m_target_color);
        DecomposeComponent comp;
        comp.colour = out.matched_color;
        comp.ratio = 100;
        comp.filament_index = -1;
        comp.base_color = base;
        out.components.push_back(comp);
        return true;
    }
    return false;
}

namespace {

// Share the D65 Lab conversion and CIEDE2000 metric with texture matching.
static LabColor rgb_to_lab(int r, int g, int b)
{
    return Slic3r::srgb_to_lab({static_cast<std::uint8_t>(r),
                              static_cast<std::uint8_t>(g),
                              static_cast<std::uint8_t>(b)});
}

// 把 wxColour 序列化为 "#RRGGBB"，供 blend_color / blend_color_multi 使用。
inline std::string wx_colour_to_mixer_hex(const wxColour& c)
{
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X",
                  static_cast<unsigned>(c.Red()),
                  static_cast<unsigned>(c.Green()),
                  static_cast<unsigned>(c.Blue()));
    return std::string(buf);
}

static wxColour double_wall_composite(const wxColour& outer, const wxColour& inner, double transmittance)
{
    // 与 libslic3r 混色耗材显示色共用同一套线性 sRGB 合成，避免预览与
    // 最终色块各用一份实现而出现偏差。
    const std::string composite = Slic3r::double_wall_composite_hex(
        outer.GetAsString(wxC2S_HTML_SYNTAX).ToStdString(),
        inner.GetAsString(wxC2S_HTML_SYNTAX).ToStdString(), transmittance);
    return composite.empty() ? wxColour() : wxColour(composite);
}

static wxColour double_wall_inverse_inner(const wxColour& target, const wxColour& outer, double transmittance)
{
    const std::string inner = double_wall_inverse_inner_hex(
        wx_colour_to_mixer_hex(target), wx_colour_to_mixer_hex(outer), transmittance);
    return inner.empty() ? wxColour() : wxColour(inner);
}

static ColorDecomposeResult build_double_wall_result(const wxColour& target,
                                                       DecomposeMode double_mode)
{
    const ColorDecomposeRecipeMode recipe_mode = recipe_mode_for(double_mode);
    const auto& specs = decompose_double_wall_base_specs(recipe_mode);

    struct OuterCandidate {
        DecomposeComponent component;
        wxColour color;
        double transmittance{0.0};
        bool pure_recipe_valid{false};
        std::optional<ReflectanceSpectrum> spectrum;
    };
    std::vector<OuterCandidate> outers;
    // 传入当前工艺的外墙线宽，共享预测函数再应用 0.8 倍光学厚度修正。
    const double outer_wall_thickness = double_wall_outer_thickness();
    for (const DecomposeDoubleWallBaseSpec& spec : specs) {
        std::string outer_hex = spec.display_hex;
        const ColorDecomposeRecipeResult pure_recipe =
            lookup_standard_base(recipe_mode, decompose_material_type(double_mode), spec.base_color);
        if (pure_recipe.valid)
            outer_hex = recipe_prediction_color_hex(pure_recipe, decompose_material_type(double_mode));

        DecomposeComponent component;
        const wxColour outer_color = hex_to_wx_colour(outer_hex, wxColour(spec.display_hex));
        component.colour = outer_color;
        component.ratio = 100;
        component.filament_index = -1;
        if (pure_recipe.valid && pure_recipe.components.size() == 1) {
            const ColorDecomposeResult converted = to_dialog_result(pure_recipe, outer_color);
            if (!converted.components.empty())
                component = converted.components.front();
        }
        outers.push_back({component, outer_color,
                          double_wall_display_transmittance(outer_hex, outer_wall_thickness),
                          pure_recipe.valid && pure_recipe.components.size() == 1,
                          pure_recipe.valid && pure_recipe.components.size() == 1
                              ? pure_recipe.components.front().spectrum : std::nullopt});
    }

    ColorDecomposeResult best;
    best.mode = double_mode;
    best.matched_color = target;
    double best_delta = std::numeric_limits<double>::max();
    const LabColor target_lab = rgb_to_lab(target.Red(), target.Green(), target.Blue());
    auto consider = [&](const std::vector<DecomposeComponent>& outer_components,
                        const std::vector<DecomposeComponent>& inner_components,
                        const wxColour&                        outer_color,
                        const wxColour&                        inner_color,
                        const wxColour&                        predicted,
                        const ReflectanceSpectrum*             pure_spectrum = nullptr) {
        if (outer_components.empty() || inner_components.empty() || !predicted.IsOk())
            return;
        const double delta = pure_spectrum
            ? pure_color_match_error({target.Red(), target.Green(), target.Blue()},
                                     {predicted.Red(), predicted.Green(), predicted.Blue()}, pure_spectrum)
            : Slic3r::delta_e2000(target_lab, rgb_to_lab(predicted.Red(), predicted.Green(), predicted.Blue()));
        if (delta >= best_delta)
            return;
        best_delta = delta;
        best.mode = double_mode;
        best.matched_color = predicted;
        best.components = outer_components;
        best.inner_wall_components = inner_components;
        // Keep per-wall predictions alongside the component recipes.
        best.outer_wall_color = outer_color;
        best.inner_wall_color = inner_color;
    };

    for (const OuterCandidate& outer : outers) {
        const wxColour inner_target = double_wall_inverse_inner(target, outer.color, outer.transmittance);
        const auto inner_recipe = lookup_standard_recipe(
            wx_colour_to_recipe_rgb(inner_target), recipe_mode, decompose_material_type(double_mode));
        if (inner_recipe.valid && inner_recipe.components.size() >= 2) {
            const ColorDecomposeResult inner = to_dialog_result(inner_recipe, inner_target);
            consider({outer.component}, inner.components, outer.color, inner.matched_color,
                     double_wall_composite(outer.color, inner.matched_color, outer.transmittance));
        }

        for (const OuterCandidate& inner : outers) {
            if (!inner.pure_recipe_valid)
                continue;
            // The same base in both walls uses shared pure ranking while
            // retaining its product swatch. Different bases keep optical scoring.
            const bool pure = outer.component.base_color == inner.component.base_color;
            const wxColour predicted = pure ? outer.component.colour
                : double_wall_composite(outer.color, inner.color, outer.transmittance);
            consider({outer.component}, {inner.component}, outer.color, inner.color, predicted,
                     pure && inner.spectrum ? &*inner.spectrum : nullptr);
        }
    }

    const auto same_recipe = lookup_standard_recipe(
        wx_colour_to_recipe_rgb(target), recipe_mode, decompose_material_type(double_mode));
    if (same_recipe.valid && same_recipe.components.size() >= 2) {
        const ColorDecomposeResult same = to_dialog_result(same_recipe, target);
        consider(same.components, same.components, same.matched_color, same.matched_color, same.matched_color);
    }
    return best;
}

// The library owns recipe prediction and scoring. Only component swatches and
// pure results use the physical product color in this dialog.
static void apply_decompose_display_colors(ColorDecomposeResult& result,
                                            const std::vector<std::string>& physical_colors)
{
    const auto update_components = [&](std::vector<DecomposeComponent>& components) {
        for (auto& component : components) {
            const int index = component.filament_index - 1;
            if (index >= 0 && size_t(index) < physical_colors.size())
                component.colour = hex_to_wx_colour(physical_colors[size_t(index)], component.colour);
        }
    };
    update_components(result.components);
    update_components(result.inner_wall_components);
    if (result.inner_wall_components.empty() && result.components.size() == 1)
        result.matched_color = result.components.front().colour;
}

} // namespace

void ColorDecomposeDialog::compute_decomposition()
{
    auto fallback_result = [this](DecomposeMode mode, const std::vector<DecomposeComponent>& components) {
        ColorDecomposeResult result;
        result.mode = mode;
        result.components = components;
        int total = 0;
        double r = 0.0, g = 0.0, b = 0.0;
        for (const auto& comp : result.components)
            total += comp.ratio;
        if (total <= 0)
            total = 100;
        for (const auto& comp : result.components) {
            const double w = static_cast<double>(comp.ratio) / total;
            r += comp.colour.Red() * w;
            g += comp.colour.Green() * w;
            b += comp.colour.Blue() * w;
        }
        result.matched_color = result.components.empty()
            ? m_target_color
            : wxColour(static_cast<unsigned char>(std::clamp(r, 0.0, 255.0)),
                       static_cast<unsigned char>(std::clamp(g, 0.0, 255.0)),
                       static_cast<unsigned char>(std::clamp(b, 0.0, 255.0)));
        return result;
    };

    std::vector<ColorDecomposePhysicalFilament> physical_filaments;
    physical_filaments.reserve(m_physical_colors.size());
    for (size_t i = 0; i < m_physical_colors.size(); ++i) {
        if (m_filament_idx >= 0 && i == static_cast<size_t>(m_filament_idx))
            continue;
        ColorDecomposePhysicalFilament filament;
        filament.color_hex = m_physical_colors[i];
        filament.name = i < m_filament_names.size() ? m_filament_names[i] : "";
        filament.type = i < m_filament_types.size() ? m_filament_types[i] : "";
        filament.filament_index = static_cast<unsigned int>(i + 1);
        physical_filaments.push_back(std::move(filament));
    }

    const ColorDecomposeRgb target_rgb = wx_colour_to_recipe_rgb(m_target_color);

    // UI compatibility filtering keeps project IDs; recipe search belongs to the library.
    physical_filaments.erase(std::remove_if(physical_filaments.begin(), physical_filaments.end(),
        [&](const ColorDecomposePhysicalFilament& filament) {
            return !m_preferred_type.empty() && !filament.type.empty() &&
                !material_type_matches(filament.type, m_preferred_type);
        }), physical_filaments.end());
    const auto material_recipe = recommend_from_physical_filaments(
        target_rgb, physical_filaments, m_preferred_type);
    m_mode_results[mode_index(DecomposeMode::MaterialList)] = material_recipe.valid
        ? to_dialog_result(material_recipe, m_target_color)
        : fallback_result(DecomposeMode::MaterialList, {});

    ColorDecomposeResult single_base;
    if (try_build_single_base_result(DecomposeMode::CMYW, single_base)) {
        m_mode_results[mode_index(DecomposeMode::CMYW)] = single_base;
    } else {
        auto cmyw_recipe = lookup_standard_recipe(target_rgb, ColorDecomposeRecipeMode::CMYW, m_preferred_type);
        // Default CMYW (Bambu style): Magenta + Yellow + White.
        // White is added as a "tint" to simulate CMY ink under-printing on paper.
        if (cmyw_recipe.valid) {
        } else {
        }
        m_mode_results[mode_index(DecomposeMode::CMYW)] = cmyw_recipe.valid
            ? to_dialog_result(cmyw_recipe, m_target_color)
            : fallback_result(DecomposeMode::CMYW, {
                {CMYW_MAGENTA, 20, -1, DecomposeBaseColor::Magenta},
                {CMYW_YELLOW,  60, -1, DecomposeBaseColor::Yellow},
                {CMYW_WHITE,   20, -1, DecomposeBaseColor::White}
            });
    }

    if (try_build_single_base_result(DecomposeMode::RYBW, single_base)) {
        m_mode_results[mode_index(DecomposeMode::RYBW)] = single_base;
    } else {
        auto rybw_recipe = lookup_standard_recipe(target_rgb, ColorDecomposeRecipeMode::RYBW, m_preferred_type);
        // Default RYBW (Bambu style): Red + Yellow, warm two-color mix.
        if (rybw_recipe.valid) {
        } else {
        }
        m_mode_results[mode_index(DecomposeMode::RYBW)] = rybw_recipe.valid
            ? to_dialog_result(rybw_recipe, m_target_color)
            : fallback_result(DecomposeMode::RYBW, {
                {RYBW_RED,    30, -1, DecomposeBaseColor::Red},
                {RYBW_YELLOW, 70, -1, DecomposeBaseColor::Yellow}
            });
    }

    if (try_build_single_base_result(DecomposeMode::TranslucentCMYW, single_base)) {
        m_mode_results[mode_index(DecomposeMode::TranslucentCMYW)] = single_base;
    } else {
        const auto recipe = lookup_standard_recipe(
            target_rgb, ColorDecomposeRecipeMode::TranslucentCMYW, kDecomposeHyperPlaTranslucentType);
        // Missing measured data must not silently produce an opaque recipe.
        m_mode_results[mode_index(DecomposeMode::TranslucentCMYW)] = recipe.valid
            ? to_dialog_result(recipe, m_target_color)
            : fallback_result(DecomposeMode::TranslucentCMYW, {});
    }

    if (m_allow_double_wall) {
        m_mode_results[mode_index(DecomposeMode::DoubleWallCMYW)] =
            build_double_wall_result(m_target_color, DecomposeMode::DoubleWallCMYW);
        m_mode_results[mode_index(DecomposeMode::DoubleWallRYBW)] =
            build_double_wall_result(m_target_color, DecomposeMode::DoubleWallRYBW);
        m_mode_results[mode_index(DecomposeMode::DoubleWallTranslucentCMYW)] =
            build_double_wall_result(m_target_color, DecomposeMode::DoubleWallTranslucentCMYW);
    }

    for (auto& result : m_mode_results)
        apply_decompose_display_colors(result, m_physical_colors);
    m_result = m_mode_results[mode_index(m_selected_mode)];
    update_mode_card_contents();
    update_ok_button_state();
}

} // namespace GUI
} // namespace Slic3r
