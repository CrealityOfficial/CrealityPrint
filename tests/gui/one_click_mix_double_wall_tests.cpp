#include "slic3r/GUI/OneClickMixDoubleWall.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

using Rgb = std::array<std::size_t, 3>;

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

CRMatchTarget target_for(const Rgb& rgb)
{
    return {one_click_double_wall_detail::source_id(rgb),
            {static_cast<unsigned char>(rgb[0]), static_cast<unsigned char>(rgb[1]),
             static_cast<unsigned char>(rgb[2])}, 1.0};
}

Rgb rgb_of(const wxColour& color)
{
    return {{color.Red(), color.Green(), color.Blue()}};
}

void pure_color_uses_official_rgb()
{
    const std::array<wxColour, 4> official = {
        wxColour(255, 255, 255), wxColour(255, 255, 255),
        wxColour(255, 255, 255), wxColour(255, 255, 255)};
    const std::array<wxColour, 4> optical = {
        wxColour(202, 206, 201), wxColour(202, 206, 201),
        wxColour(202, 206, 201), wxColour(202, 206, 201)};
    const Rgb expected{{255, 255, 255}};
    ReflectanceSpectrum spectrum;
    spectrum.fill(50.0);
    std::array<std::optional<ReflectanceSpectrum>, 4> spectra;
    spectra.fill(spectrum);
    const auto result = match_one_click_double_wall(
        {target_for(expected)}, official, COLOR_DECOMPOSE_OUTER_WALL_THICKNESS,
        [](const std::vector<CRMatchTarget>&) { return std::vector<OneClickMixRecipe>{}; }, &optical, &spectra);
    require(result.size() == 1, "Missing pure recommendation");
    require(result[0].predicted_color == expected, "Pure score used integrated spectrum instead of official RGB");
    require(result[0].delta_e2000 == 0.0, "An exact official color must have zero error");
    require(!result[0].double_wall && result[0].components.size() == 1,
            "The same material on both walls must remain a physical filament");
}

void measured_pure_ranking_keeps_official_display_and_error()
{
    ReflectanceSpectrum spectrum;
    spectrum.fill(50.0);
    const SRgb measured = lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum)));
    const Rgb target{{measured.r, measured.g, measured.b}};
    const std::array<wxColour, 4> official = {
        wxColour(255, 255, 255), wxColour(255, 255, 255),
        wxColour(255, 255, 255), wxColour(255, 255, 255)};
    const std::array<wxColour, 4> optical = {
        wxColour(measured.r, measured.g, measured.b), wxColour(measured.r, measured.g, measured.b),
        wxColour(measured.r, measured.g, measured.b), wxColour(measured.r, measured.g, measured.b)};
    std::array<std::optional<ReflectanceSpectrum>, 4> spectra;
    spectra[0] = spectrum;
    const Rgb mixed{{target[0] - 8, target[1] - 8, target[2] - 8}};
    const LabColor target_lab = srgb_to_lab(measured);
    const double measured_error = delta_e2000(target_lab, xyz_to_lab(reflectance_to_xyz(spectrum)));
    const double mixed_error = delta_e2000(target_lab, one_click_double_wall_detail::lab_value(mixed));
    const double nominal_error = delta_e2000(target_lab, srgb_to_lab({255, 255, 255}));
    require(measured_error < mixed_error && mixed_error < nominal_error,
            "Fixture must rank the measured pure before the mix, and the nominal pure after it");

    // This fixture supplies only an ordinary mixed recipe. Returning that same
    // synthetic recipe for inverse-inner requests creates extra optical
    // candidates and would test a different competition. Optical behavior is
    // covered separately by different_walls_keep_optical_colors().
    const auto make_matcher = [&mixed]() {
        return [&mixed, ordinary_batch = true](const std::vector<CRMatchTarget>& targets) mutable {
            std::vector<OneClickMixRecipe> recipes;
            if (!std::exchange(ordinary_batch, false))
                return recipes;
            for (const auto& request : targets) {
                OneClickMixRecipe recipe;
                recipe.source_color = {{(request.id >> 16) & 255u, (request.id >> 8) & 255u, request.id & 255u}};
                recipe.components = {1, 2};
                recipe.ratios = {50, 50};
                recipe.predicted_color = mixed;
                recipes.push_back(std::move(recipe));
            }
            return recipes;
        };
    };
    const auto nominal_only = match_one_click_double_wall(
        {target_for(target)}, official, COLOR_DECOMPOSE_OUTER_WALL_THICKNESS, make_matcher(), &optical);
    require(nominal_only.size() == 1 && !nominal_only[0].double_wall && nominal_only[0].components.size() == 2,
            "Fixture must prefer the ordinary mixture without measured pure ranking");

    const auto result = match_one_click_double_wall(
        {target_for(target)}, official, COLOR_DECOMPOSE_OUTER_WALL_THICKNESS, make_matcher(), &optical, &spectra);
    require(result.size() == 1 && !result[0].double_wall && result[0].components == std::vector<unsigned int>{1},
            "A later mixed candidate replaced the better measured pure candidate");
    require(result[0].predicted_color == Rgb{{255, 255, 255}},
            "Measured pure ranking changed the product display RGB");
    const double reported = delta_e2000(srgb_to_lab(measured), srgb_to_lab({255, 255, 255}));
    require(reported > 10.0 && std::abs(result[0].delta_e2000 - reported) < 1e-12,
            "Pure output error must retain the nominal RGB distance");
}

void different_walls_keep_optical_colors()
{
    const std::array<wxColour, 4> official = {
        wxColour(0, 134, 214), wxColour(236, 0, 140),
        wxColour(255, 242, 0), wxColour(255, 255, 255)};
    const std::array<wxColour, 4> optical = {
        wxColour(0, 125, 176), wxColour(197, 75, 133),
        wxColour(189, 175, 20), wxColour(202, 206, 201)};
    const double thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS;
    const std::string composite = double_wall_composite_hex(
        "#007DB0", "#C54B85", double_wall_display_transmittance("#007DB0", thickness));
    ColorDecomposeRgb parsed;
    require(color_decompose_hex_to_rgb(composite, parsed), "Invalid optical fixture");
    const Rgb expected{{parsed.r, parsed.g, parsed.b}};
    const auto result = match_one_click_double_wall(
        {target_for(expected)}, official, thickness,
        [](const std::vector<CRMatchTarget>&) { return std::vector<OneClickMixRecipe>{}; }, &optical);
    require(result.size() == 1, "Missing optical recommendation");
    require(result[0].double_wall, "Different optical walls were replaced by a pure candidate");
    require(result[0].predicted_color == expected && result[0].delta_e2000 == 0.0,
            "Different walls no longer use the spectral composite");
    require(result[0].components.size() == 1 && result[0].inner_components.size() == 1,
            "Unexpected optical fixture recipe");
    require(result[0].outer_color == rgb_of(optical[result[0].components.front() - 1]) &&
            result[0].inner_color == rgb_of(optical[result[0].inner_components.front() - 1]),
            "An optical layer used its official display RGB");
}

void ordinary_mix_keeps_library_prediction()
{
    const std::array<wxColour, 4> official = {
        wxColour(255, 0, 0), wxColour(0, 255, 0), wxColour(0, 0, 255), wxColour(255, 255, 255)};
    const std::array<wxColour, 4> optical = {
        wxColour(200, 40, 40), wxColour(40, 200, 40), wxColour(40, 40, 200), wxColour(202, 206, 201)};
    const Rgb expected{{18, 52, 86}};
    const auto matcher = [&expected](const std::vector<CRMatchTarget>& targets) {
        std::vector<OneClickMixRecipe> recipes;
        for (const auto& target : targets) {
            OneClickMixRecipe recipe;
            recipe.source_color = {{(target.id >> 16) & 255u, (target.id >> 8) & 255u, target.id & 255u}};
            recipe.components = {1, 2};
            recipe.ratios = {50, 50};
            recipe.predicted_color = expected;
            recipes.push_back(std::move(recipe));
        }
        return recipes;
    };
    const auto result = match_one_click_double_wall(
        {target_for(expected)}, official, COLOR_DECOMPOSE_OUTER_WALL_THICKNESS, matcher, &optical);
    require(result.size() == 1, "Missing ordinary mix recommendation");
    require(!result[0].double_wall && result[0].components.size() == 2,
            "Exact ordinary mix was replaced by an optical wrapper");
    require(result[0].predicted_color == expected && result[0].delta_e2000 == 0.0,
            "Mixed prediction was replaced by a physical display color");
}

} // namespace

int main()
{
    try {
        pure_color_uses_official_rgb();
        measured_pure_ranking_keeps_official_display_and_error();
        different_walls_keep_optical_colors();
        ordinary_mix_keeps_library_prediction();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
