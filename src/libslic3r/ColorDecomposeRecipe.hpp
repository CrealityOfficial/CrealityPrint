#ifndef SLIC3R_COLOR_DECOMPOSE_RECIPE_HPP
#define SLIC3R_COLOR_DECOMPOSE_RECIPE_HPP

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "ColorDecomposeKM.hpp"

namespace Slic3r {

enum class ColorDecomposeRecipeMode {
    MaterialList,
    CMYW,
    RYBW,
    TranslucentCMYW
};

inline constexpr const char* COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL = "Hyper PLA Translucent";

struct ColorDecomposeRgb {
    unsigned char r{0};
    unsigned char g{0};
    unsigned char b{0};
};

struct ColorDecomposePhysicalFilament {
    std::string  color_hex;
    std::string  name;
    std::string  type;
    bool         is_mixed{false};
    unsigned int filament_index{0}; // 1-based physical filament index
    // Optional measured reflectance. The closed library resolves measured recipes
    // first, then this spectrum, then the polynomial fallback.
    std::optional<ReflectanceSpectrum> spectrum;
};

struct ColorDecomposeRecipeComponent {
    std::string  color_hex;
    std::string  base_color;
    int          ratio{0};
    unsigned int filament_index{0}; // 1-based for physical filaments, 0 for standard base colors
    // Optional K-M spectrum captured alongside the component, used by the
    // K-M path to mix and by the fallback path for diagnostics.
    std::optional<ReflectanceSpectrum> spectrum;
};

struct ColorDecomposeRecipeResult {
    bool valid{false};
    ColorDecomposeRecipeMode mode{ColorDecomposeRecipeMode::MaterialList};
    std::string matched_color_hex;
    std::vector<ColorDecomposeRecipeComponent> components;
};

struct DoubleWallColorRecommendation {
    unsigned int outer_filament{0}; // 1-based physical filament index
    std::vector<unsigned int> inner_components;
    std::vector<int> inner_ratios; // percentages, sum = 100
    std::string inner_color;
    std::string display_color;
};

// Recommend a solid outer wall around a two- or three-color inner mixture.
// Only the first 64 physical slots are considered; returned IDs retain their original slots.
// Missing/empty material types default to PLA and support types ending in -S
// are excluded. Color prediction uses the same spectrum/optical paths as the
// mixed-filament preview. Invalid/nonpositive thickness uses its default.
std::vector<DoubleWallColorRecommendation> recommend_double_wall_colors(
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    double outer_wall_thickness,
    size_t max_recommendations = 32);

std::string color_decompose_rgb_to_hex(const ColorDecomposeRgb& rgb);
bool color_decompose_hex_to_rgb(const std::string& hex, ColorDecomposeRgb& out);

ColorDecomposeRecipeResult recommend_from_physical_filaments(
    const ColorDecomposeRgb& target,
    const std::vector<ColorDecomposePhysicalFilament>& physical_filaments,
    const std::string& preferred_material_type);

// Match a target with two or three existing physical filaments. Candidates are
// grouped by exact material type; the target slot, the target RGB, mixed slots,
// duplicate colors and support materials ending in -S are excluded. All parts
// are at least 20%, on a 5% grid. Prediction follows the same measured-spectrum
// K-M / polynomial fallback as the mixed-filament preview; selection uses
// CIEDE2000 of the displayed RGB. Groups above 16 colors use all triples in a
// coarse search, then refine the best 64 triples. Pairs are always exhaustive.
// Returns invalid if no group has two colors.
ColorDecomposeRecipeResult recommend_mixed_filament_color(
    const ColorDecomposeRgb& target,
    const std::vector<ColorDecomposePhysicalFilament>& physical_filaments,
    unsigned int excluded_filament_id);

// K-M based lookup. Requires base_color_spectra.json to contain entries for
// the requested mode and material. CMYW, RYBW and TranslucentCMYW are supported
// when their base color spectra (Cyan/Magenta/Yellow/White or Red/Blue/
// Yellow/White) are present in base_color_spectra.json; otherwise the
// function returns an invalid result.
ColorDecomposeRecipeResult lookup_standard_recipe(
    const ColorDecomposeRgb& target,
    ColorDecomposeRecipeMode mode,
    const std::string& preferred_material_type);

// Resolve a pure standard base by identity, without a nearest-color search.
// Its display color follows the catalog even when it differs from the spectrum.
ColorDecomposeRecipeResult lookup_standard_base(
    ColorDecomposeRecipeMode mode, const std::string& material, const std::string& base_color);

// Color used for optical composition or another solving step. Pure results
// retain their spectrum even though their public swatch uses the catalog color.
std::string recipe_prediction_color_hex(const ColorDecomposeRecipeResult& recipe,
                                       const std::string& material = {});

// Returns true if base_color_spectra.json has at least one entry for the
// requested (mode, material, base_color) combination.
bool has_base_color_spectrum(ColorDecomposeRecipeMode mode,
                             const std::string& material,
                             const std::string& base_color);

// ---- Two-wall (double-wall) optical composition ----
//
// A two-wall recipe prints one base colour on the outer wall and a K-M mix on
// the inner wall. What the user perceives is the inner colour shining through
// the outer wall, modelled with Beer-Lambert transmittance
// exp(-(thickness * 0.8) / optical_distance) where the optical distance comes from the
// measured TD of the outer base colour. Shared by the decompose dialogs, the
// texture import dialog and the mixed-filament display colour so prediction
// and the final swatch stay identical.
//
// The optical functions below take the outer-wall thickness as an argument so
// they always follow the active print profile. This constant is only the
// fallback for callers without access to the profile, or when the profile
// expresses the outer-wall width as a percentage of the nozzle diameter.
constexpr double COLOR_DECOMPOSE_OUTER_WALL_THICKNESS = 0.3;

// The closed library owns the optical thickness correction and TD conversion.
double double_wall_transmittance_from_td(
    double td, double outer_wall_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS);

struct ColorDecomposeDoubleWallBaseSpec {
    const char* seed_hex;
    double      td;
    const char* display_hex;
    const char* base_color;
};

// Lightweight color formatting helpers shared by project/UI code.
namespace color_decompose_detail {

inline char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Case-insensitive hex comparison, used to match a physical filament colour
// against the measured two-wall base colours.
inline bool same_color_hex(const std::string& lhs, const std::string& rhs)
{
    if (lhs.size() != rhs.size() || lhs.empty())
        return false;
    for (size_t i = 0; i < lhs.size(); ++i) {
        if (ascii_lower(lhs[i]) != ascii_lower(rhs[i]))
            return false;
    }
    return true;
}

inline int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Accepts "#RRGGBB" and "RRGGBB".
inline bool parse_hex_color(const std::string& hex, ColorDecomposeRgb& out)
{
    const size_t offset = (!hex.empty() && hex.front() == '#') ? 1 : 0;
    if (hex.size() - offset != 6)
        return false;
    unsigned char channels[3] = {0, 0, 0};
    for (size_t i = 0; i < 3; ++i) {
        const int hi = hex_digit(hex[offset + i * 2]);
        const int lo = hex_digit(hex[offset + i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        channels[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    out.r = channels[0];
    out.g = channels[1];
    out.b = channels[2];
    return true;
}

inline std::string rgb_to_hex_string(const ColorDecomposeRgb& rgb)
{
    static const char digits[] = "0123456789ABCDEF";
    const unsigned char channels[3] = {rgb.r, rgb.g, rgb.b};
    std::string hex = "#______";
    for (size_t i = 0; i < 3; ++i) {
        hex[1 + i * 2]     = digits[channels[i] >> 4];
        hex[1 + i * 2 + 1] = digits[channels[i] & 0x0F];
    }
    return hex;
}

} // namespace color_decompose_detail

// Two-wall base colours (seed hex + TD) of the requested recipe family.
//
// Keep historical HEX-to-TD associations for existing projects. Display colors
// follow spectral HEX in base_color_spectra.json. Resolve pure bases by their
// explicit names, because searching a displayed or spectrum-derived RGB can
// select a mixed recipe instead of the intended pure base.
inline const std::array<ColorDecomposeDoubleWallBaseSpec, 4>& double_wall_base_specs(
    ColorDecomposeRecipeMode mode)
{
    static constexpr std::array<ColorDecomposeDoubleWallBaseSpec, 4> cmyw = {{
        {"#007EB5", 5.5, "#007AC1", "Cyan"}, {"#C04981", 5.5, "#984363", "Magenta"},
        {"#BCAF18", 9.5, "#EAD500", "Yellow"}, {"#D1D6D3", 9.0, "#E7E7DE", "White"}
    }};
    static constexpr std::array<ColorDecomposeDoubleWallBaseSpec, 4> rybw = {{
        {"#B8333C", 3.0, "#B8333C", "Red"}, {"#EAD500", 4.7, "#EAD500", "Yellow"},
        {"#007AC1", 1.5, "#007AC1", "Blue"}, {"#D8DBD7", 6.0, "#E7E7DE", "White"}
    }};
    // Measured spectra from HyperPlaTranslucent.xlsx converted to sRGB (D65/2deg).
    // These colors identify the separate translucent spectra: C/M TD = 6, yellow TD = 9, white TD = 14.
    static constexpr std::array<ColorDecomposeDoubleWallBaseSpec, 4> translucent_cmyw = {{
        {"#007DB0", 6.0, "#007DB0", "Cyan"}, {"#C54B85", 6.0, "#C54B85", "Magenta"},
        {"#BDAF14", 9.0, "#BDAF14", "Yellow"}, {"#CACEC9", 14.0, "#CACEC9", "White"}
    }};
    if (mode == ColorDecomposeRecipeMode::TranslucentCMYW)
        return translucent_cmyw;
    return mode == ColorDecomposeRecipeMode::RYBW ? rybw : cmyw;
}

// Closed-library optical operations, shared by matching and presentation.
double double_wall_transmittance(const std::string& outer_hex,
    double outer_wall_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS,
    const std::string& material = {});
double double_wall_default_transmittance(
    double outer_wall_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS);
double double_wall_display_transmittance(const std::string& outer_hex,
    double outer_wall_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS,
    const std::string& material = {});
std::string double_wall_composite_hex(const std::string& outer_hex,
    const std::string& inner_hex, double transmittance);
std::string double_wall_inverse_inner_hex(const std::string& target_hex,
    const std::string& outer_hex, double transmittance);

} // namespace Slic3r

#endif // SLIC3R_COLOR_DECOMPOSE_RECIPE_HPP
