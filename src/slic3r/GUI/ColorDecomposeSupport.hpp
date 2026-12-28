#ifndef slic3r_GUI_ColorDecomposeSupport_hpp_
#define slic3r_GUI_ColorDecomposeSupport_hpp_

#include <array>
#include <string>
#include <vector>
#include <wx/string.h>
#include <wx/colour.h>
#include "ColorDecomposeDialog.hpp"

class wxWindow;

namespace Slic3r {
class Preset;
namespace GUI {

// ---- Constants ----

inline constexpr const char* kDecomposePlaBasicType     = "PLA Basic";
inline constexpr const char* kDecomposePetgBasicType    = "PETG Basic";
inline constexpr const char* kDecomposePlaShortType     = "PLA";
inline constexpr const char* kDecomposePetgShortType    = "PETG";
inline constexpr const char* kDecomposeHyperPlaType     = "Hyper PLA";
inline constexpr const char* kDecomposeHyperPlaTranslucentType = "Hyper PLA-Translucent";
inline constexpr const char* kHyperPlaTranslucentLibraryId = "hyper_pla_translucent";
inline constexpr const char* kDecomposeBambuPresetPrefix = "Bambu ";

// ---- Types ----

struct DecomposeOfficialComponent {
    DecomposeBaseColor base_color{DecomposeBaseColor::None};
    std::string        color_hex;
    std::string        filament_id;
};

struct DecomposeMissingComponent {
    size_t                     component_idx{0};
    DecomposeOfficialComponent official_component;
    std::string                preset_name;
    wxString                   display_name;
};

struct MixedFilamentResult;

// Shared by GLB import and the color-decomposition dialog; the seed colors and
// TD values live in libslic3r so the mixed-filament display color can be
// recomputed without going through the GUI. Keeping them in one place prevents
// double-wall prediction from silently falling back to the ordinary CMYW/RYBW
// card's base-color construction.
using DecomposeDoubleWallBaseSpec = ColorDecomposeDoubleWallBaseSpec;
const std::array<DecomposeDoubleWallBaseSpec, 4>& decompose_double_wall_base_specs(
    ColorDecomposeRecipeMode mode);

// ---- Functions ----

std::string decompose_normalize_color_hex(std::string color);

// The print-preset family is distinct from the internal spectrum catalog key.
// MaterialList has no fixed family; standard modes require their own preset.
std::string decompose_material_type(DecomposeMode mode);

const char* decompose_base_color_en(DecomposeBaseColor color);

wxString decompose_base_color_display(DecomposeBaseColor color);

std::string decompose_basic_filament_id(const std::string& basic_type);

// Resolve the official (JSON-defined) hex for a base color by reading
// base_color_spectra.json via the closed-source K-M library. Falls back to
// the supplied `fallback` colour only if the resource is unavailable.
// `mode` selects the recipe family (CMYW / RYBW); pass the same mode the
// caller intends to feed into the K-M engine so the swatch and the
// recipe stay aligned.
DecomposeOfficialComponent lookup_decompose_official_component(
    const std::string& basic_type,
    DecomposeMode mode,
    DecomposeBaseColor base_color,
    const wxColour& fallback);

std::string find_decompose_standard_preset_name(size_t source_config_idx, const std::string& basic_type);
std::string resolve_translucent_filament_preset_name();

// Returns "PLA Basic" / "PETG Basic" when preset_name names an official Bambu
// basic filament, else an empty string.
std::string official_basic_type_from_preset_name(const std::string& preset_name);

// Resolve the same material family for decomposition and physical-slot reuse:
// official Bambu Basic first, then the preset name before its printer suffix.
// Fall back to filament_type, or "PLA" for an empty/missing preset.
std::string filament_type_for_color_decompose(Preset* preset);

int find_existing_decompose_component(
    const DecomposeOfficialComponent& component,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    const std::vector<size_t>& physical_config_indices,
    size_t source_config_idx,
    const std::string& required_type);

bool prepare_decompose_mixed_result(
    const ColorDecomposeResult& result,
    size_t source_config_idx,
    size_t source_physical_idx,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    const std::vector<size_t>& physical_config_indices,
    MixedFilamentResult& out_result,
    std::vector<DecomposeMissingComponent>& missing);

// For standard modes: how many base colors are not reusable from physical list.
// MaterialList returns 0. When physical_config_indices is null, indices are 0..n-1.
size_t count_decompose_new_physical_filaments(
    const ColorDecomposeResult& result,
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    size_t source_physical_idx,
    const std::vector<size_t>* physical_config_indices);

bool confirm_create_decompose_missing_components(wxWindow* parent,
    const std::vector<DecomposeMissingComponent>& missing);

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_ColorDecomposeSupport_hpp_
