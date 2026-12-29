#include <catch2/catch.hpp>

#include "libslic3r/ColorDecomposeRecipe.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Utils.hpp"
#include "cr_km_recipe.h"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

struct ScopedRecipeResources {
    const std::string previous_resources = resources_dir();
    const std::string previous_data = data_dir();
    const boost::filesystem::path bundled =
        boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    const boost::filesystem::path isolated_data = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("color-spectra-%%%%-%%%%-%%%%");

    ScopedRecipeResources()
    {
        set_resources_dir(bundled.string());
        // Keep persisted user/network spectra out of catalog regressions.
        set_data_dir(isolated_data.string(), true);
        BaseColorSpectra::invalidate();
        cr_close_set_resources_dir(bundled.string().c_str());
    }
    ~ScopedRecipeResources()
    {
        set_resources_dir(previous_resources);
        set_data_dir(previous_data, true);
        BaseColorSpectra::invalidate();
        cr_close_set_resources_dir(previous_resources.empty() ? nullptr : previous_resources.c_str());
        boost::system::error_code error;
        boost::filesystem::remove_all(isolated_data, error);
    }
};

} // namespace

TEST_CASE("double wall predictions apply optical thickness correction once", "[DoubleWall][DoubleWallThickness]")
{
    // Independent exp(-(0.4 * 0.8) / (TD * 0.04)); physical width remains 0.4 mm.
    CHECK(double_wall_transmittance_from_td(9.0, 0.4) == Approx(0.4111122905071874));
    CHECK(double_wall_transmittance_from_td(5.5, 0.4) == Approx(0.2335064790909134));
    CHECK(double_wall_transmittance_from_td(9.0, 0.0) == 1.0);
    CHECK(double_wall_transmittance_from_td(0.0, 0.4) < 0.0);
    CHECK(double_wall_transmittance("#E7E7DE", 0.4) == Approx(0.4111122905071874));
    CHECK(double_wall_transmittance("#984363", 0.4) == Approx(0.2335064790909134));
    CHECK(double_wall_transmittance("#C04981", 0.4) == Approx(0.2335064790909134));
    // Retain the TD of colors that already existed before the catalog update.
    CHECK(double_wall_transmittance("#007AC1", 0.4) == Approx(std::exp(-0.32 / 0.06)));
    CHECK(double_wall_transmittance("#EAD500", 0.4) == Approx(std::exp(-0.32 / 0.188)));
    CHECK(double_wall_display_transmittance("#123456", 0.4) == Approx(std::exp(-0.32 / 0.2235)));

    const std::vector<std::string> colors = {"#984363", "#FFFFFF"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    manager.set_outer_wall_thickness(0.4);
    manager.refresh_display_colors(colors);
    const auto expected = double_wall_composite_hex(colors[0], colors[1], 0.2335064790909134);
    REQUIRE(manager.display_colors().size() == 1);
    CHECK(manager.display_colors().front() == expected);
    CHECK(manager.outer_wall_thickness() == 0.4);
    manager.refresh_display_colors(colors);
    CHECK(manager.display_colors().front() == expected);
    CHECK(manager.outer_wall_thickness() == 0.4);
}

TEST_CASE("double wall bases resolve by identity using the catalog display colors",
          "[DoubleWall][DoubleWallBaseColors]")
{
    ScopedRecipeResources directories;
    REQUIRE_FALSE(lookup_standard_base(ColorDecomposeRecipeMode::CMYW, "Hyper PLA", "Missing").valid);
    REQUIRE_FALSE(lookup_standard_base(ColorDecomposeRecipeMode::MaterialList, "Hyper PLA", "White").valid);
    boost::nowide::ifstream stream((directories.bundled / "filament_mixing" / "base_color_spectra.json").string());
    REQUIRE(stream.good());
    const auto catalog = nlohmann::json::parse(stream);
    for (auto mode : {ColorDecomposeRecipeMode::CMYW, ColorDecomposeRecipeMode::RYBW}) {
        const bool rybw = mode == ColorDecomposeRecipeMode::RYBW;
        const std::array<const char*, 4> names = rybw
            ? std::array<const char*, 4>{"Red", "Yellow", "Blue", "White"}
            : std::array<const char*, 4>{"Cyan", "Magenta", "Yellow", "White"};
        const auto& specs = double_wall_base_specs(mode);
        for (size_t i = 0; i < specs.size(); ++i) {
            CAPTURE(rybw, names[i]);
            const auto entry = std::find_if(catalog.at("entries").begin(), catalog.at("entries").end(),
                [&](const nlohmann::json& e) {
                    return e.value("mode", "") == (rybw ? "RYBW" : "CMYW") &&
                           e.value("material", "") == "Hyper PLA" && e.value("base_color", "") == names[i];
                });
            REQUIRE(entry != catalog.at("entries").end());
            CHECK(entry->at("HEX").get<std::string>() == specs[i].display_hex);
            CHECK(std::string(specs[i].base_color) == names[i]);
            const auto pure = lookup_standard_base(mode, "Hyper PLA", specs[i].base_color);
            REQUIRE(pure.valid);
            REQUIRE(pure.components.size() == 1);
            CHECK(pure.components.front().base_color == names[i]);
            CHECK(pure.components.front().ratio == 100);
            CHECK(pure.components.front().color_hex ==
                  BaseColorSpectra::display_color_hex(specs[i].display_hex, "Hyper PLA"));
            CHECK(recipe_prediction_color_hex(pure, "Hyper PLA") == specs[i].display_hex);
        }
    }
}

TEST_CASE("every catalog HEX identifies its own measured spectrum and pure color",
          "[DoubleWall][DoubleWallBaseColors][BaseColorSpectra][SpectrumHexConsistency]")
{
    ScopedRecipeResources directories;
    boost::nowide::ifstream stream((directories.bundled / "filament_mixing" / "base_color_spectra.json").string());
    REQUIRE(stream.good());
    const auto catalog = nlohmann::json::parse(stream);
    REQUIRE(catalog.at("entries").size() == 12);
    std::vector<const nlohmann::json*> ordered_entries;
    std::vector<std::string> colors;
    std::vector<ReflectanceSpectrum> spectra;
    // Interleave products and modes, including identical base names. This
    // catches an accessor cache that accidentally reuses another material.
    for (size_t base = 0; base < 4; ++base) {
        for (const auto mode : {ColorDecomposeRecipeMode::CMYW,
                               ColorDecomposeRecipeMode::TranslucentCMYW,
                               ColorDecomposeRecipeMode::RYBW}) {
            const std::string material = mode == ColorDecomposeRecipeMode::TranslucentCMYW
                ? COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL : "Hyper PLA";
            const std::string mode_name = mode == ColorDecomposeRecipeMode::RYBW ? "RYBW" : "CMYW";
            const auto& spec = double_wall_base_specs(mode)[base];
            CAPTURE(material, mode_name, spec.base_color);
            const auto entry = std::find_if(catalog.at("entries").begin(), catalog.at("entries").end(),
                [&](const nlohmann::json& e) {
                    return e.value("material", "") == material && e.value("mode", "") == mode_name &&
                           e.value("base_color", "") == spec.base_color;
                });
            REQUIRE(entry != catalog.at("entries").end());
            REQUIRE_FALSE(entry->contains("official_hex"));
            const std::string hex = entry->at("HEX").get<std::string>();
            CHECK(hex == spec.display_hex);
            REQUIRE(entry->at("spectrum").size() == KM_SPECTRUM_POINTS);
            ReflectanceSpectrum spectrum{};
            C3dkmSpectrum native_spectrum{};
            for (size_t k = 0; k < spectrum.size(); ++k) {
                spectrum[k] = entry->at("spectrum")[k].get<double>();
                native_spectrum.v[k] = spectrum[k];
            }
            CHECK(rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum)))) == hex);
            CHECK(km_blend_color_multi_with_spectra({hex}, {spectrum}, {100}) == hex);
            const auto pure = km_mix_spectra({spectrum}, {100});
            CHECK(rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(pure)))) == hex);
            char native_hex[8]{};
            REQUIRE(c3dkm_rgb_to_hex(c3dkm_lab_to_srgb(c3dkm_xyz_to_lab(
                c3dkm_reflectance_to_xyz(native_spectrum.v))), native_hex) == 0);
            CHECK(std::string(native_hex) == hex);
            const int pure_weight = 100;
            C3dkmSpectrum native_pure{};
            c3dkm_mix_spectra(&native_spectrum, &pure_weight, 1, native_pure.v);
            REQUIRE(c3dkm_rgb_to_hex(c3dkm_lab_to_srgb(c3dkm_xyz_to_lab(
                c3dkm_reflectance_to_xyz(native_pure.v))), native_hex) == 0);
            CHECK(std::string(native_hex) == hex);

            ReflectanceSpectrum found{};
            REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(hex, found));
            for (size_t k = 0; k < spectrum.size(); ++k) {
                CAPTURE(k);
                CHECK(found[k] == spectrum[k]);
            }
            const int abi_mode = mode == ColorDecomposeRecipeMode::RYBW
                ? C3D_RECIPE_MODE_RYBW : C3D_RECIPE_MODE_CMYW;
            const char* accessor_hex = cr_close_get_base_official_hex(abi_mode, material.c_str(), spec.base_color);
            REQUIRE(accessor_hex != nullptr);
            CHECK(std::string(accessor_hex) == hex);
            ordered_entries.push_back(&*entry);
            colors.push_back(hex);
            spectra.push_back(found);
        }
    }
    // Repeat in reverse order so cached access remains keyed by both product
    // and mode after the complete palette has already been visited.
    for (auto it = ordered_entries.rbegin(); it != ordered_entries.rend(); ++it) {
        const auto& entry = **it;
        const std::string material = entry.at("material").get<std::string>();
        const std::string mode_name = entry.at("mode").get<std::string>();
        const std::string base = entry.at("base_color").get<std::string>();
        CAPTURE(material, mode_name, base);
        const int abi_mode = mode_name == "RYBW" ? C3D_RECIPE_MODE_RYBW : C3D_RECIPE_MODE_CMYW;
        const char* accessor_hex = cr_close_get_base_official_hex(abi_mode, material.c_str(), base.c_str());
        REQUIRE(accessor_hex != nullptr);
        CHECK(std::string(accessor_hex) == entry.at("HEX").get<std::string>());
    }
    for (size_t a = 0; a < colors.size(); ++a) {
        for (size_t b = a + 1; b < colors.size(); ++b) {
            CAPTURE(colors[a], colors[b]);
            const auto mixed = km_mix_spectra({spectra[a], spectra[b]}, {50, 50});
            const std::string expected = rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(mixed))));
            CHECK(km_blend_color_multi_with_spectra({colors[a], colors[b]}, {spectra[a], spectra[b]}, {50, 50}) == expected);
            // Translucent pairs have direct recipe measurements, covered separately.
            if (ordered_entries[a]->at("material") != COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL ||
                ordered_entries[b]->at("material") != COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL)
                CHECK(BaseColorSpectra::blend_color_multi_spectrum_first({colors[a], colors[b]}, {50, 50}) == expected);
        }
    }
}

TEST_CASE("translucent CMYW uses CM TD six, yellow TD nine and white TD fourteen",
          "[DoubleWall][DoubleWallBaseColors][TranslucentCMYW]")
{
    ScopedRecipeResources directories;
    constexpr auto mode = ColorDecomposeRecipeMode::TranslucentCMYW;
    CHECK(static_cast<int>(ColorDecomposeRecipeMode::MaterialList) == 0);
    CHECK(static_cast<int>(ColorDecomposeRecipeMode::CMYW) == 1);
    CHECK(static_cast<int>(ColorDecomposeRecipeMode::RYBW) == 2);
    CHECK(static_cast<int>(mode) == 3);
    boost::nowide::ifstream stream((directories.bundled / "filament_mixing" / "base_color_spectra.json").string());
    REQUIRE(stream.good());
    const auto catalog = nlohmann::json::parse(stream);
    const std::array<const char*, 4> ids = {"T000", "T001", "T002", "T003"};
    const std::array<double, 4> expected_tds = {6.0, 6.0, 9.0, 14.0};
    // Independently evaluated at 0.32 mm optical thickness, without TD helpers.
    const std::array<double, 4> expected_transmittances = {
        0.2635971381157267, 0.2635971381157267, 0.4111122905071874, 0.5647181220077593};
    const auto& specs = double_wall_base_specs(mode);
    const std::array<ColorDecomposeRgb, 4> legacy_lab_swatches = {{{0, 133, 175},
        {190, 81, 135}, {196, 167, 18}, {202, 205, 201}}};
    for (size_t i = 0; i < specs.size(); ++i) {
        const auto& spec = specs[i];
        CAPTURE(spec.base_color);
        const auto entry = std::find_if(catalog.at("entries").begin(), catalog.at("entries").end(),
            [&](const nlohmann::json& e) {
                return e.value("mode", "") == "CMYW" &&
                       e.value("material", "") == COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL &&
                       e.value("base_color", "") == spec.base_color;
            });
        REQUIRE(entry != catalog.at("entries").end());
        CHECK(entry->at("sample_id").get<std::string>() == ids[i]);
        const double expected_td = expected_tds[i];
        CHECK(entry->at("td").get<double>() == expected_td);
        CHECK(spec.td == expected_td);
        CHECK(entry->at("HEX").get<std::string>() == spec.display_hex);
        ReflectanceSpectrum spectrum{};
        for (size_t k = 0; k < spectrum.size(); ++k)
            spectrum[k] = entry->at("spectrum")[k].get<double>();
        CHECK(rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum)))) == spec.display_hex);
        CHECK(double_wall_display_transmittance(spec.display_hex, 0.4) ==
              Approx(expected_transmittances[i]));
        CHECK(double_wall_display_transmittance(color_decompose_rgb_to_hex(legacy_lab_swatches[i]), 0.4) ==
              Approx(expected_transmittances[i]));
        // A generic material selection must not substitute the opaque palette.
        const auto pure = lookup_standard_base(mode, "Hyper PLA", spec.base_color);
        REQUIRE(pure.valid);
        CHECK(pure.mode == mode);
        REQUIRE(pure.components.size() == 1);
        CHECK(pure.components.front().base_color == spec.base_color);
        CHECK(pure.components.front().color_hex ==
              BaseColorSpectra::display_color_hex(spec.display_hex, COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL));
        CHECK(recipe_prediction_color_hex(pure, COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL) == spec.display_hex);
        CHECK(pure.components.front().ratio == 100);
        CHECK(recipe_prediction_color_hex(lookup_standard_base(
                  ColorDecomposeRecipeMode::CMYW, "Hyper PLA", spec.base_color), "Hyper PLA") !=
              recipe_prediction_color_hex(pure, COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL));
    }

    // Exercise the existing closed-library ABI with a second material identity.
    // Every returned spectrum must belong to the translucent product line.
    for (const ColorDecomposeRgb target : {ColorDecomposeRgb{80, 120, 160}, ColorDecomposeRgb{200, 160, 100}}) {
        const auto recipe = lookup_standard_recipe(target, mode, "Hyper PLA");
        REQUIRE(recipe.valid);
        CHECK(recipe.mode == mode);
        REQUIRE_FALSE(recipe.components.empty());
        int total = 0;
        std::vector<ReflectanceSpectrum> spectra;
        std::vector<int> ratios;
        for (const auto& component : recipe.components) {
            total += component.ratio;
            const auto entry = std::find_if(catalog.at("entries").begin(), catalog.at("entries").end(),
                [&](const nlohmann::json& e) {
                    return e.value("material", "") == COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL &&
                           e.value("base_color", "") == component.base_color;
                });
            REQUIRE(entry != catalog.at("entries").end());
            CHECK(component.color_hex == BaseColorSpectra::display_color_hex(
                entry->at("HEX").get<std::string>(), COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL));
            ReflectanceSpectrum spectrum{};
            for (size_t k = 0; k < spectrum.size(); ++k)
                spectrum[k] = entry->at("spectrum")[k].get<double>();
            spectra.push_back(spectrum);
            ratios.push_back(component.ratio);
        }
        CHECK(total == 100);
        // The returned mixed color is the same measured-first prediction used
        // for scoring. Pure colors retain their spectrum for optical composition.
        std::vector<std::string> component_colors;
        for (const auto& component : recipe.components) component_colors.push_back(component.color_hex);
        CHECK(recipe_prediction_color_hex(recipe, COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL) ==
            BaseColorSpectra::blend_color_multi_spectrum_first(component_colors, ratios, COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL));
        const auto opaque = lookup_standard_recipe(target, ColorDecomposeRecipeMode::CMYW, "Hyper PLA");
        const auto generic = lookup_standard_recipe(target, ColorDecomposeRecipeMode::CMYW, "PLA");
        REQUIRE(opaque.valid);
        REQUIRE(generic.valid);
        CHECK(generic.matched_color_hex == opaque.matched_color_hex);
        REQUIRE(generic.components.size() == opaque.components.size());
        for (size_t i = 0; i < generic.components.size(); ++i) {
            CHECK(generic.components[i].color_hex == opaque.components[i].color_hex);
            CHECK(generic.components[i].ratio == opaque.components[i].ratio);
        }
    }
}

TEST_CASE("translucent display recomputation keeps its own spectra and TD",
          "[DoubleWall][DoubleWallBaseColors][TranslucentCMYW]")
{
    ScopedRecipeResources directories;
    const auto& specs = double_wall_base_specs(ColorDecomposeRecipeMode::TranslucentCMYW);
    const std::array<double, 4> measured_400nm = {24.91, 26.58, 4.37, 46.41};
    for (size_t i = 0; i < specs.size(); ++i) {
        ReflectanceSpectrum spectrum{};
        REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(specs[i].display_hex, spectrum));
        CHECK(spectrum[4] == measured_400nm[i]);
    }
    const std::vector<std::string> colors = {specs[3].display_hex, specs[0].display_hex, specs[1].display_hex};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    manager.set_outer_wall_thickness(0.4);
    manager.refresh_display_colors(colors);
    REQUIRE(manager.display_colors().size() == 1);
    CHECK(manager.display_colors().front() == double_wall_composite_hex(colors[0], colors[1], 0.5647181220077593));
    CHECK(manager.outer_wall_thickness() == 0.4);
    // The legacy fallback TD remains the mean of the original eight bases.
    CHECK(double_wall_display_transmittance("#123456", 0.4) == Approx(std::exp(-0.32 / 0.2235)));
}

namespace {
struct ReferencePair { LabColor first, second; double expected; };
// Sharma, Wu, Dalal supplementary CIEDE2000 data, rounded to four decimals:
// https://hajim.rochester.edu/ece/sites/gsharma/ciede2000/dataNprograms/ciede2000testdata.txt
constexpr ReferencePair reference_pairs[] = {
    {{50.0000, 2.6772, -79.7751}, {50.0000, 0.0000, -82.7485}, 2.0425},
    {{50.0000, 3.1571, -77.2803}, {50.0000, 0.0000, -82.7485}, 2.8615},
    {{50.0000, 2.8361, -74.0200}, {50.0000, 0.0000, -82.7485}, 3.4412},
    {{50.0000, -1.3802, -84.2814}, {50.0000, 0.0000, -82.7485}, 1.0000},
    {{50.0000, -1.1848, -84.8006}, {50.0000, 0.0000, -82.7485}, 1.0000},
    {{50.0000, -0.9009, -85.5211}, {50.0000, 0.0000, -82.7485}, 1.0000},
    {{50.0000, 0.0000, 0.0000}, {50.0000, -1.0000, 2.0000}, 2.3669},
    {{50.0000, -1.0000, 2.0000}, {50.0000, 0.0000, 0.0000}, 2.3669},
    {{50.0000, 2.4900, -0.0010}, {50.0000, -2.4900, 0.0009}, 7.1792},
    {{50.0000, 2.4900, -0.0010}, {50.0000, -2.4900, 0.0010}, 7.1792},
    {{50.0000, 2.4900, -0.0010}, {50.0000, -2.4900, 0.0011}, 7.2195},
    {{50.0000, 2.4900, -0.0010}, {50.0000, -2.4900, 0.0012}, 7.2195},
    {{50.0000, -0.0010, 2.4900}, {50.0000, 0.0009, -2.4900}, 4.8045},
    {{50.0000, -0.0010, 2.4900}, {50.0000, 0.0010, -2.4900}, 4.8045},
    {{50.0000, -0.0010, 2.4900}, {50.0000, 0.0011, -2.4900}, 4.7461},
    {{50.0000, 2.5000, 0.0000}, {50.0000, 0.0000, -2.5000}, 4.3065},
    {{50.0000, 2.5000, 0.0000}, {73.0000, 25.0000, -18.0000}, 27.1492},
    {{50.0000, 2.5000, 0.0000}, {61.0000, -5.0000, 29.0000}, 22.8977},
    {{50.0000, 2.5000, 0.0000}, {56.0000, -27.0000, -3.0000}, 31.9030},
    {{50.0000, 2.5000, 0.0000}, {58.0000, 24.0000, 15.0000}, 19.4535},
    {{50.0000, 2.5000, 0.0000}, {50.0000, 3.1736, 0.5854}, 1.0000},
    {{50.0000, 2.5000, 0.0000}, {50.0000, 3.2972, 0.0000}, 1.0000},
    {{50.0000, 2.5000, 0.0000}, {50.0000, 1.8634, 0.5757}, 1.0000},
    {{50.0000, 2.5000, 0.0000}, {50.0000, 3.2592, 0.3350}, 1.0000},
    {{60.2574, -34.0099, 36.2677}, {60.4626, -34.1751, 39.4387}, 1.2644},
    {{63.0109, -31.0961, -5.8663}, {62.8187, -29.7946, -4.0864}, 1.2630},
    {{61.2901, 3.7196, -5.3901}, {61.4292, 2.2480, -4.9620}, 1.8731},
    {{35.0831, -44.1164, 3.7933}, {35.0232, -40.0716, 1.5901}, 1.8645},
    {{22.7233, 20.0904, -46.6940}, {23.0331, 14.9730, -42.5619}, 2.0373},
    {{36.4612, 47.8580, 18.3852}, {36.2715, 50.5065, 21.2231}, 1.4146},
    {{90.8027, -2.0831, 1.4410}, {91.1528, -1.6435, 0.0447}, 1.4441},
    {{90.9257, -0.5406, -0.9208}, {88.6381, -0.8985, -0.7239}, 1.5381},
    {{6.7747, -0.2908, -2.4247}, {5.8714, -0.0985, -2.2286}, 0.6377},
    {{2.0776, 0.0795, -1.1350}, {0.9033, -0.0636, -0.5514}, 0.9082}
};
} // namespace

TEST_CASE("CIEDE2000 agrees with all published reference pairs", "[DoubleWall][ColorDecomposeMetric]")
{
    size_t row = 0;
    for (const auto& pair : reference_pairs) {
        CAPTURE(++row);
        CHECK(delta_e2000(pair.first, pair.second) == Approx(pair.expected).epsilon(0.0).margin(5e-5));
        CHECK(delta_e2000(pair.first, pair.second) == Approx(delta_e2000(pair.second, pair.first)).epsilon(0.0).margin(1e-12));
        CHECK(delta_e2000(pair.first, pair.first) == 0.0);
    }
    const std::array<LabColor, 5> neutrals{{{0, 0, 0}, {50, 0, 0}, {100, 0, 0},
                                         {50, 1e-12, -1e-12}, {50, -1e-12, 1e-12}}};
    for (const auto& a : neutrals) for (const auto& b : neutrals) {
        const double delta = delta_e2000(a, b);
        CHECK(std::isfinite(delta));
        CHECK(delta >= 0.0);
        CHECK(delta == Approx(delta_e2000(b, a)).epsilon(0.0).margin(1e-12));
    }
    CHECK(delta_e2000({0, 0, 0}, {100, 0, 0}) == Approx(100.0));
    const double across_zero = delta_e2000({50, 40, -1e-6}, {50, 40, 1e-6});
    CHECK(across_zero > 0.0);
    CHECK(across_zero < 1e-5);
    CHECK(delta_e76({10, -8, 3}, {13, -4, 15}) == Approx(13.0));
    CHECK(delta_e76(reference_pairs[0].first, reference_pairs[0].second) > 4.0);
}

// Only the Windows compatibility archive has been updated in this change.
// Enable on other platforms when their legacy-ABI archives are rebuilt too.
#ifdef _WIN32
TEST_CASE("standard recipes minimize CIEDE2000 across their allowed candidates",
          "[DoubleWall][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    boost::nowide::ifstream stream((directories.bundled / "filament_mixing" / "base_color_spectra.json").string());
    REQUIRE(stream.good());
    const auto catalog = nlohmann::json::parse(stream);
    for (const auto mode : {ColorDecomposeRecipeMode::CMYW, ColorDecomposeRecipeMode::RYBW,
                            ColorDecomposeRecipeMode::TranslucentCMYW}) {
        const auto& specs = double_wall_base_specs(mode);
        const std::string material = mode == ColorDecomposeRecipeMode::TranslucentCMYW
            ? COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL : "Hyper PLA";
        const std::string mode_name = mode == ColorDecomposeRecipeMode::RYBW ? "RYBW" : "CMYW";
        CAPTURE(material, mode_name);
        std::array<C3dkmSpectrum, 4> spectra{};
        for (size_t i = 0; i < specs.size(); ++i) {
            const auto entry = std::find_if(catalog.at("entries").begin(), catalog.at("entries").end(),
                [&](const nlohmann::json& e) {
                    return e.value("material", "") == material && e.value("mode", "") == mode_name &&
                           e.value("base_color", "") == specs[i].base_color;
                });
            REQUIRE(entry != catalog.at("entries").end());
            for (size_t k = 0; k < KM_SPECTRUM_POINTS; ++k)
                spectra[i].v[k] = entry->at("spectrum")[k].get<double>();
        }
        const auto predict = [&](const std::vector<size_t>& indices, const std::vector<int>& weights) {
            std::vector<const char*> selected;
            for (const auto i : indices) selected.push_back(specs[i].display_hex);
            CRColorPrediction prediction{};
            REQUIRE(cr_close_predict_color_hexes(selected.data(), weights.data(), static_cast<unsigned int>(selected.size()),
                material.c_str(), indices.size() == 1 ? 1 : 0, &prediction) == CR_MATCH_OK);
            return LabColor{prediction.lab.L, prediction.lab.a, prediction.lab.b};
        };
        bool metric_changes_winner = false;
        // For the measured Translucent palette, RGB(128,80,160) separates
        // CIEDE2000's C35/M65 winner from CIE76's C30/M70 winner.
        for (const ColorDecomposeRgb target : {ColorDecomposeRgb{0, 0, 102}, {0, 0, 0},
                                               {128, 255, 255}, {200, 160, 100}, {128, 80, 160}}) {
            CAPTURE(static_cast<int>(target.r), static_cast<int>(target.g), static_cast<int>(target.b));
            const auto target_lab = srgb_to_lab({target.r, target.g, target.b});
            const auto recipe = lookup_standard_recipe(target, mode, "Hyper PLA");
            REQUIRE(recipe.valid);
            std::vector<size_t> chosen_indices;
            std::vector<int> chosen_weights;
            for (const auto& component : recipe.components) {
                const auto base = std::find_if(specs.begin(), specs.end(), [&](const auto& s) {
                    return component.base_color == s.base_color;
                });
                REQUIRE(base != specs.end());
                chosen_indices.push_back(static_cast<size_t>(base - specs.begin()));
                chosen_weights.push_back(component.ratio);
            }
            // Pure candidates use the closer direct spectrum/own-color reference;
            // mixtures retain the measured or spectral prediction Lab.
            const auto matching_lab = [&](const std::vector<size_t>& indices, const std::vector<int>& weights) {
                auto lab = predict(indices, weights);
                if (indices.size() == 1) {
                    const auto native = c3dkm_xyz_to_lab(c3dkm_reflectance_to_xyz(spectra[indices.front()].v));
                    const LabColor spectral{native.L, native.a, native.b};
                    if (delta_e2000(target_lab, spectral) < delta_e2000(target_lab, lab) - 1e-12)
                        lab = spectral;
                }
                return lab;
            };
            const double chosen_score = delta_e2000(target_lab, matching_lab(chosen_indices, chosen_weights));
            double minimum = std::numeric_limits<double>::max();
            double minimum76 = std::numeric_limits<double>::max();
            double old_winner_score = 0.0;
            const auto consider = [&](const std::vector<size_t>& indices, const std::vector<int>& weights) {
                const auto lab = matching_lab(indices, weights);
                const double score = delta_e2000(target_lab, lab);
                minimum = std::min(minimum, score);
                const double score76 = delta_e76(target_lab, lab);
                if (score76 < minimum76) {
                    minimum76 = score76;
                    old_winner_score = score;
                }
            };
            // Reference search: pure colors and 2/3-color recipes, at least
            // 10% per component, with five-percent steps and a total of 100%.
            for (size_t a = 0; a < 4; ++a) consider({a}, {100});
            for (size_t a = 0; a < 4; ++a) for (size_t b = a + 1; b < 4; ++b) {
                for (int wa = 10; wa <= 90; wa += 5) consider({a, b}, {wa, 100 - wa});
                for (size_t c = b + 1; c < 4; ++c)
                    for (int wa = 10; wa <= 80; wa += 5)
                        for (int wb = 10; wb <= 90 - wa; wb += 5)
                            consider({a, b, c}, {wa, wb, 100 - wa - wb});
            }
            CHECK(chosen_score == Approx(minimum).epsilon(0.0).margin(1e-9));
            metric_changes_winner |= old_winner_score > minimum + 1e-5;
        }
        CHECK(metric_changes_winner);
    }
}
#endif

namespace {

ColorDecomposePhysicalFilament matching_filament(unsigned int id, const std::string& color,
                                                 const std::string& type = "PLA", bool mixed = false)
{
    return {color, "matching test", type, mixed, id, {}};
}

ColorDecomposeRgb matching_rgb(const std::string& color)
{
    ColorDecomposeRgb rgb;
    REQUIRE(color_decompose_hex_to_rgb(color, rgb));
    return rgb;
}

std::string matching_preview(const std::vector<std::string>& colors, const std::vector<int>& ratios)
{
    std::vector<int> weights;
    for (int ratio : ratios)
        weights.push_back(ratio * 100);
    return BaseColorSpectra::blend_color_multi_spectrum_first(colors, weights);
}

void check_matching_recipe_preview(const ColorDecomposeRecipeResult& result)
{
    REQUIRE(result.valid);
    REQUIRE(result.components.size() >= 2);
    REQUIRE(result.components.size() <= 3);
    int total = 0;
    std::vector<std::string> colors;
    std::vector<int> ratios;
    for (const auto& component : result.components) {
        CHECK(component.ratio >= 20);
        CHECK(component.ratio % 5 == 0);
        total += component.ratio;
        colors.push_back(component.color_hex);
        ratios.push_back(component.ratio);
    }
    CHECK(total == 100);
    CHECK(result.matched_color_hex == matching_preview(colors, ratios));
}

} // namespace

TEST_CASE("mixed filament color matching recovers measured-spectrum mixtures and stable physical IDs",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::string target = matching_preview({"#007DB0", "#C54B85"}, {35, 65});
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(1, target), matching_filament(3, "#007DB0"),
        matching_filament(5, "#C54B85"), matching_filament(6, "#007db0"),
        matching_filament(7, target), matching_filament(8, "#BDAF14", "PLA", true)
    };
    const auto result = recommend_mixed_filament_color(matching_rgb(target), filaments, 1);
    check_matching_recipe_preview(result);
    REQUIRE(result.components.size() == 2);
    CHECK(result.components[0].filament_index == 3);
    CHECK(result.components[1].filament_index == 5);
    CHECK(result.components[0].spectrum.has_value());
    CHECK(result.components[1].spectrum.has_value());
    CHECK(result.matched_color_hex == target);
}

TEST_CASE("mixed filament color matching uses the polynomial preview and groups candidate material types",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::string target = matching_preview({"#D03020", "#2060D0"}, {40, 60});
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(1, target, "PETG"), matching_filament(3, "#D03020"),
        matching_filament(5, "#2060D0"), matching_filament(9, "#123456", "PETG")
    };
    const auto result = recommend_mixed_filament_color(matching_rgb(target), filaments, 1);
    check_matching_recipe_preview(result);
    REQUIRE(result.components.size() == 2);
    CHECK(result.components[0].filament_index == 3);
    CHECK(result.components[1].filament_index == 5);
    CHECK_FALSE(result.components[0].spectrum.has_value());
    CHECK_FALSE(result.components[1].spectrum.has_value());
    CHECK(result.matched_color_hex == target);
}

TEST_CASE("mixed filament color matching can recover three-color recipes",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::string target = matching_preview({"#007DB0", "#C54B85", "#BDAF14"}, {40, 35, 25});
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(2, "#007DB0"), matching_filament(4, "#C54B85"), matching_filament(7, "#BDAF14")
    };
    const auto result = recommend_mixed_filament_color(matching_rgb(target), filaments, 0);
    check_matching_recipe_preview(result);
    REQUIRE(result.components.size() == 3);
    CHECK(result.components[0].filament_index == 2);
    CHECK(result.components[1].filament_index == 4);
    CHECK(result.components[2].filament_index == 7);
    CHECK(result.matched_color_hex == target);
}

TEST_CASE("mixed filament color matching rejects insufficient compatible colors instead of returning a solid",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(1, "#112233"), matching_filament(2, "#112233"),
        matching_filament(3, "#FF0000"), matching_filament(4, "#0000FF", "PETG"),
        matching_filament(5, "#00FF00", "PLA-S"), matching_filament(6, "invalid"),
        matching_filament(0, "#888888"), matching_filament(8, "#FFFFFF", "PLA", true)
    };
    CHECK_FALSE(recommend_mixed_filament_color(matching_rgb("#112233"), filaments, 1).valid);
    CHECK_FALSE(recommend_mixed_filament_color(matching_rgb("#112233"), {}, 0).valid);
}

TEST_CASE("mixed filament color matching selects CIEDE2000 rather than the CIE76 winner",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(1, "#D03020"), matching_filament(2, "#2060D0"), matching_filament(3, "#FAE020")
    };
    const auto result = recommend_mixed_filament_color({128, 80, 160}, filaments, 0);
    check_matching_recipe_preview(result);
    // Independently enumerated 20%-minimum, 5%-step recipes: CIEDE2000's
    // best displayed color is #5B477A; CIE76 instead selects #534985.
    CHECK(result.matched_color_hex == "#5B477A");
    const auto target_lab = srgb_to_lab({128, 80, 160});
    CHECK(delta_e2000(target_lab, srgb_to_lab({0x5B, 0x47, 0x7A})) <
          delta_e2000(target_lab, srgb_to_lab({0x53, 0x49, 0x85})));
    CHECK(delta_e76(target_lab, srgb_to_lab({0x5B, 0x47, 0x7A})) >
          delta_e76(target_lab, srgb_to_lab({0x53, 0x49, 0x85})));
}

TEST_CASE("mixed filament color matching falls back for a partially measured palette",
          "[MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    const std::string target = matching_preview({"#007DB0", "#123456"}, {60, 40});
    const std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(1, "#007DB0"), matching_filament(2, "#123456")
    };
    const auto result = recommend_mixed_filament_color(matching_rgb(target), filaments, 0);
    check_matching_recipe_preview(result);
    REQUIRE(result.components.size() == 2);
    CHECK(result.components[0].spectrum.has_value());
    CHECK_FALSE(result.components[1].spectrum.has_value());
    CHECK(result.matched_color_hex == target);
}

TEST_CASE("pure match ranking retains direct measured Lab and nominal output identity",
          "[ColorDecomposeMetric][PureFilamentFit]")
{
    ReflectanceSpectrum spectrum;
    spectrum.fill(50.0);
    const LabColor measured_lab = xyz_to_lab(reflectance_to_xyz(spectrum));
    const SRgb target = lab_to_srgb(measured_lab);
    const SRgb nominal{255, 255, 255};
    const double nominal_error = delta_e2000(srgb_to_lab(target), srgb_to_lab(nominal));
    const double measured_error = delta_e2000(srgb_to_lab(target), measured_lab);
    REQUIRE(measured_error > 1e-6); // A rounded RGB round-trip would report zero.
    REQUIRE(measured_error < nominal_error);
    CHECK(pure_color_match_error(target, nominal, &spectrum) ==
          Approx(measured_error).epsilon(0.0).margin(1e-12));
    CHECK(pure_color_match_error(target, nominal) ==
          Approx(nominal_error).epsilon(0.0).margin(1e-12));
    CHECK(pure_color_match_error(nominal, nominal, &spectrum) == 0.0);

    spectrum[0] = 101.0;
    CHECK(std::isinf(pure_color_match_error(target, nominal, &spectrum)));
}

TEST_CASE("standard pure recipes fit filament colors and retain spectra for wall optics",
          "[ColorRecipeDisplay][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    for (const auto mode : {ColorDecomposeRecipeMode::CMYW, ColorDecomposeRecipeMode::TranslucentCMYW}) {
        const std::string material = mode == ColorDecomposeRecipeMode::TranslucentCMYW
            ? COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL : "Hyper PLA";
        const std::string spectral = mode == ColorDecomposeRecipeMode::TranslucentCMYW ? "#CACEC9" : "#E7E7DE";
        const auto base = lookup_standard_base(mode, material, "White");
        REQUIRE(base.valid);
        REQUIRE(base.components.size() == 1);
        CHECK(base.matched_color_hex == "#FFFFFF");
        CHECK(base.components.front().color_hex == "#FFFFFF");
        CHECK(recipe_prediction_color_hex(base, material) == spectral);
        CHECK(double_wall_transmittance("#FFFFFF", 0.4, material) ==
              Approx(double_wall_transmittance(spectral, 0.4)));

        const auto recipe = lookup_standard_recipe(matching_rgb("#FFFFFF"), mode, material);
        REQUIRE(recipe.valid);
        REQUIRE(recipe.components.size() == 1);
        CHECK(recipe.components.front().base_color == "White");
        CHECK(recipe.matched_color_hex == "#FFFFFF");
        CHECK(recipe_prediction_color_hex(recipe, material) == spectral);
    }
}

TEST_CASE("official Hyper PLA blue decomposes to pure blue in both standard palettes",
          "[ColorRecipeDisplay][ColorDecomposeMetric][PureFilamentFit]")
{
    ScopedRecipeResources directories;
    const ColorDecomposeRgb target{3, 133, 211};
    for (const auto mode : {ColorDecomposeRecipeMode::CMYW, ColorDecomposeRecipeMode::RYBW}) {
        const auto result = lookup_standard_recipe(target, mode, "Hyper PLA");
        REQUIRE(result.valid);
        REQUIRE(result.components.size() == 1);
        CHECK(result.components.front().ratio == 100);
        CHECK(result.components.front().base_color ==
              (mode == ColorDecomposeRecipeMode::CMYW ? "Cyan" : "Blue"));
        CHECK(result.matched_color_hex == "#0385D3");
        CHECK(result.components.front().color_hex == "#0385D3");
        // Wall optics still uses the measured spectrum of the same filament.
        CHECK(recipe_prediction_color_hex(result, "Hyper PLA") == "#007AC1");
    }
}

TEST_CASE("physical recommendation keeps the selected physical color after spectral matching",
          "[ColorRecipeDisplay][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    auto filament = matching_filament(9, "#102030", COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL);
    ReflectanceSpectrum spectrum;
    REQUIRE(BaseColorSpectra::lookup_spectrum_by_color("#007DB0", spectrum));
    filament.spectrum = spectrum;
    const auto result = recommend_from_physical_filaments(matching_rgb("#007DB0"), {filament}, filament.type);
    REQUIRE(result.valid);
    REQUIRE(result.components.size() == 1);
    CHECK(result.components.front().filament_index == 9);
    CHECK(result.components.front().color_hex == "#102030");
    CHECK(result.matched_color_hex == "#102030");
    CHECK(recipe_prediction_color_hex(result, filament.type) == "#007DB0");
}

TEST_CASE("mixed recipe selection is unchanged when physical swatches use catalog display colors",
          "[ColorRecipeDisplay][MixedFilamentColorMatch]")
{
    ScopedRecipeResources directories;
    const std::string material = COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL;
    const std::vector<std::string> spectral = {"#007DB0", "#C54B85", "#CACEC9"};
    std::vector<ColorDecomposePhysicalFilament> measured;
    std::vector<ColorDecomposePhysicalFilament> displayed;
    for (size_t i = 0; i < spectral.size(); ++i) {
        measured.push_back(matching_filament(unsigned(i + 1), spectral[i], material));
        displayed.push_back(matching_filament(unsigned(i + 1),
            BaseColorSpectra::display_color_hex(spectral[i], material), material));
    }
    CHECK(displayed.back().color_hex == "#FFFFFF");
    const auto target = matching_rgb(BaseColorSpectra::blend_color_multi_spectrum_first(
        {spectral[0], spectral[2]}, {35, 65}, material));
    const auto before = recommend_mixed_filament_color(target, measured, 0);
    const auto after = recommend_mixed_filament_color(target, displayed, 0);
    REQUIRE(before.valid);
    REQUIRE(after.valid);
    REQUIRE(after.components.size() == before.components.size());
    CHECK(after.matched_color_hex == before.matched_color_hex);
    for (size_t i = 0; i < after.components.size(); ++i) {
        CHECK(after.components[i].filament_index == before.components[i].filament_index);
        CHECK(after.components[i].ratio == before.components[i].ratio);
        const size_t index = after.components[i].filament_index - 1;
        CHECK(after.components[i].color_hex == displayed[index].color_hex);
        REQUIRE(after.components[i].spectrum.has_value());
    }
}

TEST_CASE("mixed color matching honors explicitly supplied spectra before displayed RGB",
          "[ColorRecipeDisplay][MixedFilamentColorMatch]")
{
    ScopedRecipeResources directories;
    const std::vector<std::string> spectral = {"#007DB0", "#C54B85"};
    std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(3, "#102030"), matching_filament(8, "#405060")};
    for (size_t i = 0; i < filaments.size(); ++i) {
        ReflectanceSpectrum spectrum;
        REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(spectral[i], spectrum));
        filaments[i].spectrum = spectrum;
    }
    const std::string target = BaseColorSpectra::blend_color_multi_spectrum_first(spectral, {35, 65});
    const auto result = recommend_mixed_filament_color(matching_rgb(target), filaments, 0);
    REQUIRE(result.valid);
    REQUIRE(result.components.size() == 2);
    CHECK(result.matched_color_hex == target);
    CHECK(result.components[0].color_hex == "#102030");
    CHECK(result.components[0].ratio == 35);
    CHECK(result.components[1].color_hex == "#405060");
    CHECK(result.components[1].ratio == 65);
}

TEST_CASE("double wall recommendations select and display the same measured-first colors",
          "[ColorRecipeDisplay][DoubleWallRecommendations]")
{
    ScopedRecipeResources directories;
    const std::string material = COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL;
    const std::vector<std::string> spectral = {"#007DB0", "#C54B85", "#BDAF14", "#CACEC9"};
    std::vector<std::string> displayed;
    for (const auto& color : spectral)
        displayed.push_back(BaseColorSpectra::display_color_hex(color, material));
    const std::vector<std::string> types(spectral.size(), material);
    constexpr double thickness = 0.4;
    const auto before = recommend_double_wall_colors(spectral, types, thickness, 64);
    const auto after = recommend_double_wall_colors(displayed, types, thickness, 64);
    REQUIRE_FALSE(before.empty());
    REQUIRE(after.size() == before.size());
    bool used_measured_prediction = false;
    for (size_t i = 0; i < after.size(); ++i) {
        CAPTURE(i);
        const auto& recipe = after[i];
        CHECK(recipe.outer_filament == before[i].outer_filament);
        CHECK(recipe.inner_components == before[i].inner_components);
        CHECK(recipe.inner_ratios == before[i].inner_ratios);
        std::vector<std::string> inner_colors;
        for (unsigned int id : recipe.inner_components)
            inner_colors.push_back(displayed[id - 1]);
        const std::string inner_display = BaseColorSpectra::predict_color_multi(
            inner_colors, recipe.inner_ratios, material);
        std::vector<ReflectanceSpectrum> spectra;
        for (const auto& color : inner_colors) {
            ReflectanceSpectrum spectrum;
            REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(color, spectrum, material));
            spectra.push_back(spectrum);
        }
        const std::string inner_spectral = km_blend_color_multi_with_spectra(inner_colors, spectra, recipe.inner_ratios);
        used_measured_prediction |= inner_display != inner_spectral;
        CHECK(recipe.inner_color == inner_display);
        const std::string& outer_spectral = spectral[recipe.outer_filament - 1];
        CHECK(recipe.display_color == double_wall_composite_hex(outer_spectral, inner_display,
            double_wall_display_transmittance(outer_spectral, thickness, material)));
    }
    CHECK(used_measured_prediction);
}

TEST_CASE("measured recipes participate in mixed recommendation and standard decomposition scoring",
          "[MeasuredColorRecipes][MixedFilamentColorMatch][ColorDecomposeMetric]")
{
    ScopedRecipeResources directories;
    // L002 is a measured C20/M80 sample; its spectrum-only prediction differs.
    const std::string measured = "#8E538F";
    const std::string material = COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL;
    const std::vector<std::string> spectral = {"#007DB0", "#C54B85"};
    const std::vector<std::string> displayed = {"#0086D6", "#EC008C"};
    CHECK(BaseColorSpectra::predict_color_multi(spectral, {20, 80}, material) == measured);
    std::vector<ReflectanceSpectrum> spectra;
    for (const auto& color : spectral) {
        ReflectanceSpectrum spectrum;
        REQUIRE(BaseColorSpectra::lookup_spectrum_by_color(color, spectrum, material));
        spectra.push_back(spectrum);
    }
    CHECK(km_blend_color_multi_with_spectra(spectral, spectra, {20, 80}) != measured);
    for (const auto& colors : {spectral, displayed}) {
        const std::vector<ColorDecomposePhysicalFilament> filaments = {
            matching_filament(2, colors[0], material), matching_filament(8, colors[1], material)};
        const auto mixed = recommend_mixed_filament_color(matching_rgb(measured), filaments, 0);
        const auto physical = recommend_from_physical_filaments(matching_rgb(measured), filaments, material);
        for (const auto& result : {mixed, physical}) {
            REQUIRE(result.valid);
            REQUIRE(result.components.size() == 2);
            CHECK(result.matched_color_hex == measured);
            CHECK(result.components[0].filament_index == 2);
            CHECK(result.components[1].filament_index == 8);
            CHECK(result.components[0].ratio == 20);
            CHECK(result.components[1].ratio == 80);
            CHECK(result.components[0].color_hex == colors[0]);
            CHECK(result.components[1].color_hex == colors[1]);
        }
    }
    const auto standard = lookup_standard_recipe(matching_rgb(measured), ColorDecomposeRecipeMode::TranslucentCMYW, material);
    REQUIRE(standard.valid);
    CHECK(standard.matched_color_hex == measured);
    std::vector<std::string> colors;
    std::vector<int> ratios;
    for (const auto& component : standard.components) {
        colors.push_back(component.color_hex);
        ratios.push_back(component.ratio);
    }
    CHECK(BaseColorSpectra::predict_color_multi(colors, ratios, material) == measured);
}

TEST_CASE("material-list matching permits compatible product types while mixed editing keeps exact groups",
          "[ColorDecomposeMetric][MixedFilamentColorMatch][MaterialListCompatibility]")
{
    ScopedRecipeResources directories;
    const std::vector<std::string> colors = {"#D03020", "#2060D0"};
    const auto target = matching_rgb(matching_preview(colors, {40, 60}));
    std::vector<ColorDecomposePhysicalFilament> filaments = {
        matching_filament(3, colors[0], "Hyper PLA"),
        matching_filament(8, colors[1], "Generic PLA")};

    // MaterialList's caller accepts both as PLA-compatible while retaining
    // their product identities for measured-color resolution in the library.
    const auto material_list = recommend_from_physical_filaments(target, filaments, "PLA");
    check_matching_recipe_preview(material_list);
    REQUIRE(material_list.components.size() == 2);
    CHECK(material_list.components[0].filament_index == 3);
    CHECK(material_list.components[1].filament_index == 8);
    CHECK(material_list.matched_color_hex == color_decompose_rgb_to_hex(target));

    // The mixed-filament editor deliberately requires an exact type group.
    CHECK_FALSE(recommend_mixed_filament_color(target, filaments, 0).valid);
    filaments[1].type = "Hyper PLA";
    const auto editor = recommend_mixed_filament_color(target, filaments, 0);
    check_matching_recipe_preview(editor);
    CHECK(editor.matched_color_hex == material_list.matched_color_hex);
}
