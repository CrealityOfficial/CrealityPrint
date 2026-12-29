#ifndef slic3r_OneClickMixDoubleWall_hpp_
#define slic3r_OneClickMixDoubleWall_hpp_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "OneClickMixDialog.hpp"
#include "cr_km_recipe.h"
#include "libslic3r/ColorDecomposeRecipe.hpp"

namespace Slic3r {
namespace GUI {

namespace one_click_double_wall_detail {

using Rgb = std::array<std::size_t, 3>;

inline ColorDecomposeRgb rgb_value(const Rgb& rgb)
{
    return {static_cast<unsigned char>(rgb[0]), static_cast<unsigned char>(rgb[1]),
            static_cast<unsigned char>(rgb[2])};
}

inline LabColor lab_value(const Rgb& rgb)
{
    return srgb_to_lab({static_cast<std::uint8_t>(rgb[0]), static_cast<std::uint8_t>(rgb[1]),
                        static_cast<std::uint8_t>(rgb[2])});
}

inline std::uint64_t source_id(const Rgb& rgb)
{
    return (static_cast<std::uint64_t>(rgb[0]) << 16) |
           (static_cast<std::uint64_t>(rgb[1]) << 8) | static_cast<std::uint64_t>(rgb[2]);
}

inline bool valid_components(const std::vector<unsigned int>& components, const std::vector<int>& ratios)
{
    if (components.empty() || components.size() > 4 || components.size() != ratios.size())
        return false;
    int total = 0;
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (components[i] == 0 || components[i] > 4 || ratios[i] <= 0 || ratios[i] > 100)
            return false;
        total += ratios[i];
    }
    return total == 100;
}

inline bool valid_rgb(const Rgb& rgb)
{
    return rgb[0] <= 255 && rgb[1] <= 255 && rgb[2] <= 255;
}

inline C3dkmSrgb inverse_inner(const C3dkmSrgb& target, const Rgb& outer, double transmittance)
{
    const std::string target_hex = color_decompose_rgb_to_hex({target.r, target.g, target.b});
    const std::string outer_hex = color_decompose_rgb_to_hex(rgb_value(outer));
    const std::string inner = double_wall_inverse_inner_hex(target_hex, outer_hex, transmittance);
    ColorDecomposeRgb rgb{};
    if (!color_decompose_hex_to_rgb(inner, rgb))
        return target;
    return {rgb.r, rgb.g, rgb.b};
}

inline OneClickMixRecipe pure_recipe(std::size_t slot, const Rgb& color)
{
    OneClickMixRecipe recipe;
    recipe.components = {static_cast<unsigned int>(slot + 1)};
    recipe.ratios = {100};
    recipe.predicted_color = color;
    recipe.outer_color = color;
    recipe.inner_color = color;
    return recipe;
}

} // namespace one_click_double_wall_detail

// Matcher accepts a batch of CRMatchTarget and returns ordinary recipes with
// 1-based slots in selected_colors. source_color must be decoded from target.id,
// as in OneClickMixDialog: transformed RGB must not replace the original ID.
// Each request retains the unique original IDs and weights. One ordinary batch
// plus four inverse-inner batches lets the existing catalog search select the
// inner mixtures without materializing a second recipe-search implementation.
// Pure display and reported errors use selected_colors. Measured spectra are
// passed unchanged to the closed library for pure ranking. optical_colors
// supplies the spectral RGB used only for composition and inverse-inner targets.
template<class Matcher>
std::vector<OneClickMixRecipe> match_one_click_double_wall(
    const std::vector<CRMatchTarget>& targets,
    const std::array<wxColour, 4>& selected_colors,
    double outer_thickness,
    Matcher&& matcher,
    const std::array<wxColour, 4>* optical_colors = nullptr,
    const std::array<std::optional<ReflectanceSpectrum>, 4>* pure_spectra = nullptr)
{
    using namespace one_click_double_wall_detail;
    if (targets.empty())
        return {};

    std::array<Rgb, 4> colors;
    std::array<Rgb, 4> optical_rgb;
    std::array<std::string, 4> color_hex;
    std::array<double, 4> transmittance;
    if (!std::isfinite(outer_thickness) || outer_thickness <= 0.0)
        outer_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS;
    for (std::size_t slot = 0; slot < colors.size(); ++slot) {
        if (!selected_colors[slot].IsOk())
            return {};
        colors[slot] = {{selected_colors[slot].Red(), selected_colors[slot].Green(), selected_colors[slot].Blue()}};
        const wxColour& optical = optical_colors ? (*optical_colors)[slot] : selected_colors[slot];
        if (!optical.IsOk())
            return {};
        optical_rgb[slot] = {{optical.Red(), optical.Green(), optical.Blue()}};
        color_hex[slot] = color_decompose_detail::rgb_to_hex_string(rgb_value(optical_rgb[slot]));
        transmittance[slot] = double_wall_display_transmittance(color_hex[slot], outer_thickness);
    }

    std::unordered_map<std::uint64_t, std::size_t> target_indices;
    target_indices.reserve(targets.size());
    std::vector<LabColor> target_labs;
    target_labs.reserve(targets.size());
    std::vector<OneClickMixRecipe> best(targets.size());
    std::vector<double> best_errors(targets.size(), std::numeric_limits<double>::infinity());
    for (std::size_t i = 0; i < targets.size(); ++i) {
        target_indices.emplace(targets[i].id, i);
        target_labs.emplace_back(srgb_to_lab({targets[i].rgb.r, targets[i].rgb.g, targets[i].rgb.b}));
        best[i].delta_e2000 = std::numeric_limits<double>::infinity();
    }

    auto consider = [&](std::size_t target_index, OneClickMixRecipe candidate) {
        if (!valid_rgb(candidate.predicted_color))
            return;
        candidate.delta_e2000 = delta_e2000(target_labs[target_index], lab_value(candidate.predicted_color));
        double ranking_error = candidate.delta_e2000;
        if (!candidate.double_wall && candidate.components.size() == 1) {
            const std::size_t slot = candidate.components.front() - 1;
            const auto* spectrum = pure_spectra && (*pure_spectra)[slot]
                ? &*(*pure_spectra)[slot] : nullptr;
            const auto& target = targets[target_index].rgb;
            const auto& own = candidate.predicted_color;
            ranking_error = pure_color_match_error({target.r, target.g, target.b},
                {static_cast<std::uint8_t>(own[0]), static_cast<std::uint8_t>(own[1]),
                 static_cast<std::uint8_t>(own[2])}, spectrum);
        }
        // Ordinary recipes are considered first, so a tied optical result does
        // not allocate an unnecessary double-wall wrapper or private inner mix.
        if (!std::isfinite(ranking_error) ||
            ranking_error >= best_errors[target_index] - 1e-12)
            return;
        const auto& target = targets[target_index].rgb;
        candidate.source_color = {{target.r, target.g, target.b}};
        best_errors[target_index] = ranking_error;
        best[target_index] = std::move(candidate);
    };

    for (std::size_t i = 0; i < targets.size(); ++i)
        for (std::size_t slot = 0; slot < colors.size(); ++slot)
            consider(i, pure_recipe(slot, colors[slot]));

    auto ordinary_color = [&](const OneClickMixRecipe& recipe) -> Rgb {
        // A physical filament displays its catalog color, which may differ
        // slightly from the RGB obtained by integrating its measured spectrum.
        return recipe.components.size() == 1 ? colors[recipe.components.front() - 1] : recipe.predicted_color;
    };

    for (OneClickMixRecipe recipe : matcher(targets)) {
        const auto found = target_indices.find(source_id(recipe.source_color));
        if (found == target_indices.end() || !valid_components(recipe.components, recipe.ratios))
            continue;
        recipe.double_wall = false;
        recipe.inner_components.clear();
        recipe.inner_ratios.clear();
        recipe.predicted_color = ordinary_color(recipe);
        recipe.outer_color = recipe.predicted_color;
        recipe.inner_color = recipe.predicted_color;
        consider(found->second, std::move(recipe));
    }

    auto consider_inner = [&](std::size_t target_index, std::size_t outer_slot, const OneClickMixRecipe& inner) {
        if (!valid_components(inner.components, inner.ratios))
            return;
        const Rgb inner_color = inner.components.size() == 1
            ? optical_rgb[inner.components.front() - 1] : inner.predicted_color;
        if (!valid_rgb(inner_color) || inner_color == optical_rgb[outer_slot] ||
            (inner.components.size() == 1 && inner.components.front() == outer_slot + 1))
            return; // The corresponding physical-color candidate already exists.

        const std::string composite_hex = double_wall_composite_hex(
            color_hex[outer_slot], color_decompose_detail::rgb_to_hex_string(rgb_value(inner_color)),
            transmittance[outer_slot]);
        ColorDecomposeRgb composite;
        if (!color_decompose_detail::parse_hex_color(composite_hex, composite))
            return;
        OneClickMixRecipe candidate = pure_recipe(outer_slot, optical_rgb[outer_slot]);
        candidate.double_wall = true;
        candidate.inner_components = inner.components;
        candidate.inner_ratios = inner.ratios;
        candidate.inner_color = inner_color;
        candidate.predicted_color = {{composite.r, composite.g, composite.b}};
        consider(target_index, std::move(candidate));
    };

    std::vector<CRMatchTarget> inner_targets = targets;
    for (std::size_t outer_slot = 0; outer_slot < colors.size(); ++outer_slot) {
        // Include exact physical inner colors even when the nearest inverse
        // match chooses a mixture. These also cover all ordered pure-color pairs.
        for (std::size_t i = 0; i < targets.size(); ++i) {
            for (std::size_t inner_slot = 0; inner_slot < colors.size(); ++inner_slot)
                consider_inner(i, outer_slot, pure_recipe(inner_slot, optical_rgb[inner_slot]));
            inner_targets[i].rgb = inverse_inner(targets[i].rgb, optical_rgb[outer_slot], transmittance[outer_slot]);
        }
        for (const OneClickMixRecipe& inner : matcher(inner_targets)) {
            const auto found = target_indices.find(source_id(inner.source_color));
            if (found != target_indices.end())
                consider_inner(found->second, outer_slot, inner);
        }
    }
    return best;
}

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_OneClickMixDoubleWall_hpp_
