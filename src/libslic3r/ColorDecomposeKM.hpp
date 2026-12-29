#ifndef SLIC3R_COLOR_DECOMPOSE_KM_HPP
#define SLIC3R_COLOR_DECOMPOSE_KM_HPP

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {

// Reflectance spectrum in 360-780nm range, 10nm interval, 43 points.
// Values are in percentage (0-100). All operations stay in percent space
// internally and only convert to fractions at the K-M function.
constexpr int KM_SPECTRUM_POINTS = 43;
using ReflectanceSpectrum = std::array<double, KM_SPECTRUM_POINTS>;

// CIE 1931 2 degree standard observer color matching functions and D65 SPD
// are tabulated on 380-780nm grid, 10nm interval, 41 points. The mixing
// step interpolates the 43-point spectrum onto this 41-point grid.
constexpr int KM_CIE_POINTS = 41;

struct LabColor {
    double l{0.0};
    double a{0.0};
    double b{0.0};
};

struct XyzColor {
    double x{0.0};
    double y{0.0};
    double z{0.0};
};

// ----- K-M engine: core pigment mixing (matches color_mixer.py) -----

// K/S = (1 - R) ^ 2 / (2 R)  with R in [0, 1]
double km_function(double r_fraction);

// R = 1 + K/S - sqrt((K/S)^2 + 2 * K/S); result is in [0, 1]
double km_inverse(double ks);

// Mix N reflectance spectra by integer weights. The K/S value at every
// wavelength is the weighted average of the per-material K/S values:
//   (K/S)_mix(lambda) = sum_i (w_i / W) * (K/S)_i(lambda)
// Returns the resulting reflectance in percent (0-100).
ReflectanceSpectrum km_mix_spectra(const std::vector<ReflectanceSpectrum>& spectra,
                                  const std::vector<int>& weights);

// ----- Color space conversion (matches color_mixer.py) -----

// Convert a 43-point (360-780nm) spectrum to CIE XYZ (D65 / 2 degree).
// Returns Y in [0, 100] scale.
XyzColor reflectance_to_xyz(const ReflectanceSpectrum& spectrum);

// Convert CIE XYZ (D65 / 2 degree) to CIELAB.
LabColor xyz_to_lab(const XyzColor& xyz);

// Convert CIELAB to sRGB in [0, 255]. Out-of-gamut values are clamped.
struct SRgb {
    std::uint8_t r{0};
    std::uint8_t g{0};
    std::uint8_t b{0};
};
SRgb lab_to_srgb(const LabColor& lab);

// Hex helpers.
std::string rgb_to_hex(const SRgb& rgb);
bool        hex_to_rgb(const std::string& hex, SRgb& out);

// Convert sRGB to CIELAB (D65 / 2 degree). sRGB components are 0-255.
LabColor srgb_to_lab(const SRgb& rgb);

// CIE76 color difference (Euclidean distance in Lab).
double delta_e76(const LabColor& a, const LabColor& b);

// CIEDE2000 color difference with standard factors kL = kC = kH = 1.
// Shared by recipe selection and texture matching; accepts unclipped Lab values.
double delta_e2000(const LabColor& first, const LabColor& second);

// Closed-library ranking of a pure filament against its own RGB and, when
// available, its directly integrated measured spectrum. Display colors and
// reported errors remain based on own_color. Invalid spectra return infinity.
double pure_color_match_error(const SRgb& target, const SRgb& own_color,
                             const ReflectanceSpectrum* spectrum = nullptr);

// Legacy HEX-only helper. Without spectra it uses the library polynomial fallback.
// Returns empty string when inputs are invalid.
std::string km_blend_color_multi_hex(const std::vector<std::string>& hex_colors,
                                     const std::vector<int>& weights);

// Low-level measured-spectrum helper; no recipe or display-color overrides.
std::string km_blend_color_multi_with_spectra(
    const std::vector<std::string>& hex_colors,
    const std::vector<ReflectanceSpectrum>& spectra,
    const std::vector<int>& weights);

// ----- Base-color spectrum lookup (read side of base_color_spectra.json) -----
//
// The write side (bundled cache seeding and network refresh) lives in
// src/slic3r/GUI/BaseColorSpectraCache.cpp; this module only loads
// base_color_spectra.json, indexes it by official color, and answers "does
// this filament color have a measured spectrum". Kept in ColorDecomposeKM
// because it feeds the K-M engine below (same translation unit, no extra
// build-system entry).
namespace BaseColorSpectra {

// Resolve a measured spectrum from either its integrated RGB or its product
// display RGB. Display colors are joined by SKU from
// profiles/Creality/filament/filaments_color.json; the spectral HEX is always
// derived from the measurement. A known product family
// (including a preset name with an @ printer suffix) disambiguates shared colors.
// Exact matches precede a small spectral rounding tolerance; ambiguous matches
// return false. The cache is lazy; invalidate it when its sources are updated.
bool lookup_spectrum_by_color(const std::string& color_hex,
                              ReflectanceSpectrum& out, const std::string& material = {});

// Display RGB and spectrum RGB are separate. Unknown or ambiguous identities
// retain the input. A product family disambiguates shared swatches (e.g. white).
std::string spectral_color_hex(const std::string& color_hex, const std::string& material = {});
std::string display_color_hex(const std::string& color_hex, const std::string& material = {});
std::vector<std::string> spectral_color_hexes(const std::vector<std::string>& colors, const std::string& material = {});
std::string display_color_for_sku(const std::string& sku, const std::string& fallback);

// Shared closed-library prediction: measured recipe, spectrum, then polynomial.
// Pure results use the physical filament display color. Search uses the same
// mixed-color prediction. Pure ranking considers both the own color and its
// measurement; the displayed pure color remains the physical product color.
std::string predict_color_multi(const std::vector<std::string>& hex_colors,
                               const std::vector<int>& weights,
                               const std::string& material = {});

// Synchronize resource locations before calls through another library adapter.
void initialize();

// Reload the closed-library color catalog after resource updates.
void invalidate();

// Compatibility name: prediction is now measured-recipe first, then spectra,
// then polynomial. Pure colors retain their measurement for optical use.
std::string blend_color_multi_spectrum_first(const std::vector<std::string>& hex_colors,
                                             const std::vector<int>&        weights,
                                             const std::string& material = {});

} // namespace BaseColorSpectra

} // namespace Slic3r

#endif // SLIC3R_COLOR_DECOMPOSE_KM_HPP
