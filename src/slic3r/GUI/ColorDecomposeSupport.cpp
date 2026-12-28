#include "ColorDecomposeSupport.hpp"
#include "MixedFilamentDialog.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "cr_km_recipe.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace Slic3r { namespace GUI {

const std::array<DecomposeDoubleWallBaseSpec, 4>& decompose_double_wall_base_specs(
    ColorDecomposeRecipeMode mode)
{
    // Seed colours and TD values are owned by libslic3r (ColorDecomposeRecipe)
    // so the same data drives prediction here and the mixed-filament display
    // colour.
    return double_wall_base_specs(mode);
}

std::string decompose_normalize_color_hex(std::string color)
{
    if (color.size() >= 7)
        color = color.substr(0, 7);
    std::transform(color.begin(), color.end(), color.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return color;
}

std::string decompose_material_type(DecomposeMode mode)
{
    if (mode == DecomposeMode::MaterialList)
        return {};
    if (mode == DecomposeMode::TranslucentCMYW || mode == DecomposeMode::DoubleWallTranslucentCMYW)
        return kDecomposeHyperPlaTranslucentType;
    return kDecomposeHyperPlaType;
}

const char* decompose_base_color_en(DecomposeBaseColor color)
{
    switch (color) {
    case DecomposeBaseColor::Cyan:    return "Cyan";
    case DecomposeBaseColor::Magenta: return "Magenta";
    case DecomposeBaseColor::Yellow:  return "Yellow";
    case DecomposeBaseColor::White:   return "White";
    case DecomposeBaseColor::Red:     return "Red";
    case DecomposeBaseColor::Green:   return "Green";
    case DecomposeBaseColor::Blue:    return "Blue";
    default:                          return "";
    }
}

wxString decompose_base_color_display(DecomposeBaseColor color)
{
    switch (color) {
    case DecomposeBaseColor::Cyan:    return _L("Cyan");
    case DecomposeBaseColor::Magenta: return _L("Magenta");
    case DecomposeBaseColor::Yellow:  return _L("Yellow");
    case DecomposeBaseColor::White:   return _L("White");
    case DecomposeBaseColor::Red:     return _L("Red");
    case DecomposeBaseColor::Green:   return _L("Green");
    case DecomposeBaseColor::Blue:    return _L("Blue");
    default:                          return wxString();
    }
}

std::string decompose_basic_filament_id(const std::string& basic_type)
{
    // C3D does not have Bambu's official preset system. Return a synthetic id
    // that is non-empty so callers can use it as a stable key when matching
    // existing project filaments.
    if (basic_type == kDecomposePetgBasicType)
        return "PETG_BASIC";
    if (basic_type == kDecomposeHyperPlaTranslucentType)
        return "PLA_TRANSLUCENT";
    return "PLA_BASIC";
}

DecomposeOfficialComponent lookup_decompose_official_component(
    const std::string& basic_type,
    DecomposeMode mode,
    DecomposeBaseColor base_color,
    const wxColour& fallback)
{
    DecomposeOfficialComponent result;
    result.base_color  = base_color;
    result.filament_id = decompose_basic_filament_id(basic_type);

    // Prefer the spectral HEX from base_color_spectra.json so the
    // UI swatch matches what the K-M engine treats as "100% of this base".
    // The closed-source library returns "#000000" only on resource failure;
    // in that case fall back to the caller's hard-coded RGB.
    const char* en_name = decompose_base_color_en(base_color);
    if (en_name && *en_name &&
        (mode == DecomposeMode::TranslucentCMYW || mode == DecomposeMode::DoubleWallTranslucentCMYW)) {
        const auto base = lookup_standard_base(
            ColorDecomposeRecipeMode::TranslucentCMYW, basic_type, en_name);
        if (base.valid && !base.components.empty()) {
            result.color_hex = decompose_normalize_color_hex(base.components.front().color_hex);
            return result;
        }
    } else if (en_name && *en_name) {
        const int abi_mode = (mode == DecomposeMode::RYBW || mode == DecomposeMode::DoubleWallRYBW)
            ? C3D_RECIPE_MODE_RYBW
            : C3D_RECIPE_MODE_CMYW;
        const char* official = cr_close_get_base_official_hex(
            abi_mode, basic_type.c_str(), en_name);
        if (official && *official && std::strcmp(official, "#000000") != 0) {
            result.color_hex = BaseColorSpectra::display_color_hex(
                decompose_normalize_color_hex(std::string(official)), basic_type);
            return result;
        }
    }
    result.color_hex = decompose_normalize_color_hex(
        fallback.GetAsString(wxC2S_HTML_SYNTAX).ToStdString());
    return result;
}

std::string find_decompose_standard_preset_name(size_t /*source_config_idx*/, const std::string& /*basic_type*/)
{
    // C3D does not ship Bambu's official presets; this lookup is a no-op
    // until a custom preset naming convention is introduced.
    return {};
}

std::string resolve_translucent_filament_preset_name()
{
    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return {};
    const auto active_printer = bundle->printers.get_edited_preset_with_vendor_profile();
    const auto usable = [&](const Preset& preset) {
        std::string family = preset.name.substr(0, preset.name.find('@'));
        while (!family.empty() && std::isspace(static_cast<unsigned char>(family.back())))
            family.pop_back();
        return (family == kDecomposeHyperPlaTranslucentType || family == COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL) &&
               preset.is_visible && is_compatible_with_printer(
                   bundle->filaments.get_preset_with_vendor_profile(preset), active_printer);
    };
    for (const std::string& name : bundle->filament_presets) {
        const Preset* preset = bundle->filaments.find_preset(name, false);
        if (preset && usable(*preset))
            return name;
    }
    if (const auto* defaults = bundle->printers.get_edited_preset().config.option<ConfigOptionStrings>(
            "default_filament_profile")) {
        for (const std::string& name : defaults->values) {
            const Preset* preset = bundle->filaments.find_preset(name, false);
            if (preset && usable(*preset))
                return name;
        }
    }
    const auto& selected = bundle->filaments.get_selected_preset();
    if (usable(selected))
        return selected.name;
    for (const Preset& preset : bundle->filaments.get_presets())
        if (usable(preset))
            return preset.name;
    return {};
}

std::string official_basic_type_from_preset_name(const std::string& preset_name)
{
    if (preset_name.find(std::string(kDecomposeBambuPresetPrefix) + kDecomposePlaBasicType) != std::string::npos)
        return kDecomposePlaBasicType;
    if (preset_name.find(std::string(kDecomposeBambuPresetPrefix) + kDecomposePetgBasicType) != std::string::npos)
        return kDecomposePetgBasicType;
    return {};
}

std::string filament_type_for_color_decompose(Preset* preset)
{
    if (!preset)
        return kDecomposePlaShortType;

    std::string display_type;
    std::string ft = preset->config.get_filament_type(display_type);
    const std::string basic = official_basic_type_from_preset_name(preset->name);
    if (!basic.empty())
        return basic;

    // Creality presets store the generic polymer (e.g. PLA) in filament_type.
    // Use the family before the printer suffix consistently when collecting
    // candidates and when resolving newly created physical filaments.
    if (!ft.empty() && !preset->name.empty()) {
        std::string family = preset->name.substr(0, preset->name.find('@'));
        while (!family.empty() && std::isspace(static_cast<unsigned char>(family.back())))
            family.pop_back();
        if (!family.empty())
            return family;
    }
    return ft.empty() ? kDecomposePlaShortType : ft;
}

int find_existing_decompose_component(
    const DecomposeOfficialComponent& component,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    const std::vector<size_t>& physical_config_indices,
    size_t source_config_idx,
    const std::string& required_type)
{
    const size_t num_physical = physical_colors.size();
    for (size_t i = 0; i < num_physical && i < physical_config_indices.size(); ++i) {
        const size_t config_idx = physical_config_indices[i];
        if (config_idx == source_config_idx)
            continue;
        // CMYW/RYBW requires the existing physical to match BOTH color AND
        // material type (Hyper PLA). A Generic PLA slot with the same color
        // does NOT count as a reusable base color — the user explicitly
        // requested Hyper PLA decomposition, so only Hyper PLA physicals
        // qualify. When required_type is empty (MaterialList mode) we skip
        // the type check and only match by color.
        if (!required_type.empty()) {
            if (i >= physical_types.size() || physical_types[i] != required_type)
                continue;
        }
        const std::string material = !required_type.empty() ? required_type :
            (i < physical_types.size() ? physical_types[i] : std::string());
        const std::string slot_color = decompose_normalize_color_hex(
            BaseColorSpectra::display_color_hex(physical_colors[i], material));
        const std::string component_color = decompose_normalize_color_hex(
            BaseColorSpectra::display_color_hex(component.color_hex, material));
        if (slot_color == component_color)
            return static_cast<int>(i + 1);  // Return 1-based physical slot index, not config index
    }
    return -1;
}

bool prepare_decompose_mixed_result(
    const ColorDecomposeResult& result,
    size_t /*source_config_idx*/,
    size_t /*source_physical_idx*/,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    const std::vector<size_t>& physical_config_indices,
    MixedFilamentResult& out_result,
    std::vector<DecomposeMissingComponent>& missing)
{
    out_result = MixedFilamentResult{};
    missing.clear();
    if (result.components.empty())
        return false;

    const std::string required_type = decompose_material_type(result.mode);
    const bool standard_mode = !required_type.empty();

    // A one-component result resolves to a physical slot. The caller skips
    // mixed-filament creation when fewer than two components remain.
    for (size_t i = 0; i < result.components.size(); ++i) {
        const DecomposeComponent& comp = result.components[i];
        out_result.ratios.push_back(comp.ratio);
        if (!standard_mode) {
            if (comp.filament_index <= 0)
                return false;
            const size_t physical_idx = static_cast<size_t>(comp.filament_index - 1);
            if (physical_idx >= physical_config_indices.size())
                return false;
            out_result.components.push_back(static_cast<unsigned int>(physical_idx + 1));  // 1-based physical slot index
            continue;
        }

        if (comp.base_color == DecomposeBaseColor::None)
            return false;
        DecomposeOfficialComponent official_component =
            lookup_decompose_official_component(required_type, result.mode, comp.base_color, comp.colour);
        int existing_idx = find_existing_decompose_component(official_component, physical_colors,
                                                             physical_types,
                                                             physical_config_indices, size_t(-1),
                                                             required_type);
        if (existing_idx > 0) {
            out_result.components.push_back(static_cast<unsigned int>(existing_idx));
            continue;
        }

        DecomposeMissingComponent missing_comp;
        missing_comp.component_idx = out_result.components.size();
        missing_comp.official_component = official_component;
        // Include material type in display name for clarity (e.g., "Yellow Hyper PLA")
        missing_comp.display_name = decompose_base_color_display(comp.base_color) +
            (required_type.empty() ? wxString() : wxString(" ") + wxString::FromUTF8(required_type));
        missing.push_back(std::move(missing_comp));
        out_result.components.push_back(0);
    }

    // Keep physical references and ratios aligned, including pure base colors.
    return out_result.components.size() == out_result.ratios.size();
}

size_t count_decompose_new_physical_filaments(
    const ColorDecomposeResult& result,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    size_t /*source_physical_idx*/,
    const std::vector<size_t>* physical_config_indices)
{
    // MaterialList 模式：不检查、不增加。用户列表里的耗材已足够拆解用。
    if (result.mode == DecomposeMode::MaterialList)
        return 0;

    std::vector<size_t> fallback_indices;
    const std::vector<size_t>* indices = physical_config_indices;
    if (!indices) {
        fallback_indices.resize(physical_colors.size());
        for (size_t i = 0; i < fallback_indices.size(); ++i)
            fallback_indices[i] = i;
        indices = &fallback_indices;
    }

    // CMYW/RYBW requires Hyper PLA physicals; same color in Generic PLA
    // does NOT count as reusable. 单色 (components.size() == 1) 也会走这里：
    // 例如目标色本身是一个标准 base color (如纯 Cyan/Magenta/Yellow 等) 时
    // try_build_single_base_result 会返回 1 个 component (filament_index == -1)，
    // 如果该 base color 不在用户的 Hyper PLA 物理列表里，依然计入 missing。
    const std::string required_type = decompose_material_type(result.mode);

    size_t missing_count = 0;
    std::set<std::string> counted_missing;
    auto count_components = [&](const std::vector<DecomposeComponent>& components) {
        for (const DecomposeComponent& comp : components) {
            if (comp.base_color == DecomposeBaseColor::None)
                continue;
            DecomposeOfficialComponent official_component =
                lookup_decompose_official_component(required_type, result.mode, comp.base_color, comp.colour);
            int existing_idx = find_existing_decompose_component(official_component, physical_colors,
                                                                 physical_types, *indices, size_t(-1),
                                                                 required_type);
            if (existing_idx <= 0 && counted_missing.insert(official_component.color_hex).second)
                ++missing_count;
        }
    };
    count_components(result.components);
    count_components(result.inner_wall_components);
    return missing_count;
}

bool confirm_create_decompose_missing_components(wxWindow* parent, const std::vector<DecomposeMissingComponent>& missing)
{
    if (missing.empty())
        return true;

    static const char* config_key = "not_show_color_decompose_missing_component_tip";
    if (wxGetApp().app_config->get(config_key) == "1") {
        return true;
    }

    wxString missing_text;
    for (size_t i = 0; i < missing.size(); ++i) {
        if (i > 0)
            missing_text += _L(", ");
        missing_text += missing[i].display_name;
    }

    wxString message = _L("The current filament list does not contain ") + missing_text +
        _L(". A project filament required by the mixed filament will be created automatically after decomposition.");

    MessageDialog dlg(parent, message, _L("Tip"), wxOK | wxCANCEL | wxICON_INFORMATION);
    dlg.show_dsa_button();
    int res = dlg.ShowModal();
    if (res == wxID_OK && dlg.get_checkbox_state())
        wxGetApp().app_config->set(config_key, "1");
    return res == wxID_OK;
}

}} // namespace Slic3r::GUI
