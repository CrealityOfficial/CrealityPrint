// ColorDecomposeRecipe.cpp
//
// Thin adapter layer (薄壳适配) that exposes the closed-source K-M recipe
// engine (F:\cr_close_library\cr_km_recipe) through the existing C++ public
// API in ColorDecomposeRecipe.hpp. The open-source K-M implementation has
// been moved into the closed-source library; this file only translates
// between the C++ types used by ColorDecomposeDialog and the flat C ABI
// exposed by cr_km_recipe.h.
//
// Target-color recipe solving lives in cr_km_recipe. The two-wall palette below
// enumerates physical-filament recipes using the existing spectrum mixer and
// shared optical composition; it introduces no new K-M math or spectrum data.

#include "ColorDecomposeRecipe.hpp"

#include "cr_km_recipe.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {
namespace {

// ---------- C ABI lifetime helpers ----------

// cr_close_recommend_from_physical_filaments / cr_close_lookup_standard_recipe
// allocate the result buffers (matched_color_hex, components[i].color_hex,
// components[i].base_color, components[i].spectrum, components[]) on the heap
// using _strdup / malloc. The closed-source ABI does not export a free helper,
// so the adapter has to release the buffers with matching primitives.
void free_close_recipe_result(const CRCloseRecipeResult& r)
{
    if (r.matched_color_hex) {
        std::free(const_cast<char*>(r.matched_color_hex));
    }
    if (r.components) {
        for (unsigned int i = 0; i < r.component_count; ++i) {
            const auto& c = r.components[i];
            if (c.color_hex)  std::free(const_cast<char*>(c.color_hex));
            if (c.base_color) std::free(const_cast<char*>(c.base_color));
            if (c.spectrum)   std::free(const_cast<double*>(c.spectrum));
        }
        std::free(const_cast<CRCloseComponent*>(r.components));
    }
}

// Translate a C ABI mode code (0/1/2) back to the C++ enum. The mapping is
// kept identical to the C3D_RECIPE_MODE_* constants in c3d_color_recipe.h.
ColorDecomposeRecipeMode mode_from_abi(int mode)
{
    switch (mode) {
        case 0: return ColorDecomposeRecipeMode::MaterialList;
        case 2: return ColorDecomposeRecipeMode::RYBW;
        case 1:
        default: return ColorDecomposeRecipeMode::CMYW;
    }
}

int mode_to_abi(ColorDecomposeRecipeMode mode)
{
    switch (mode) {
        case ColorDecomposeRecipeMode::MaterialList: return 0;
        case ColorDecomposeRecipeMode::RYBW:         return 2;
        case ColorDecomposeRecipeMode::TranslucentCMYW:
        case ColorDecomposeRecipeMode::CMYW:
        default:                                     return 1;
    }
}

// The translucent family has independent data but uses the legacy CMYW solver.
// Never let a missing translucent catalog silently fall back to the opaque one.
std::string recipe_material(ColorDecomposeRecipeMode mode, const std::string& material)
{
    return mode == ColorDecomposeRecipeMode::TranslucentCMYW
        ? COLOR_DECOMPOSE_TRANSLUCENT_MATERIAL : material;
}

bool has_complete_standard_palette(ColorDecomposeRecipeMode mode, const std::string& material)
{
    if (material.empty())
        return false;
    for (const auto& spec : double_wall_base_specs(mode))
        if (cr_close_has_base_color_spectrum(mode_to_abi(mode), material.c_str(), spec.base_color) != 1)
            return false;
    return true;
}

// Resolve every swatch from the same material catalogue used by the solver.
const char* recipe_base_display_hex(ColorDecomposeRecipeMode mode, const std::string& material,
                                    const std::string& base_color)
{
    return cr_close_get_base_official_hex(mode_to_abi(mode), material.c_str(), base_color.c_str());
}

// ---------- C ABI -> C++ translation ----------

// Copy a single CRCloseComponent into a C++ ColorDecomposeRecipeComponent.
// Allocates the optional<ReflectanceSpectrum> when the C ABI reports a
// measured spectrum.
ColorDecomposeRecipeComponent component_from_abi(const CRCloseComponent& c)
{
    ColorDecomposeRecipeComponent out;
    out.color_hex      = c.color_hex  ? c.color_hex  : std::string();
    out.base_color     = c.base_color ? c.base_color : std::string();
    out.ratio          = c.ratio;
    out.filament_index = c.filament_index;
    if (c.has_spectrum && c.spectrum) {
        ReflectanceSpectrum s{};
        std::copy(c.spectrum, c.spectrum + KM_SPECTRUM_POINTS, s.begin());
        out.spectrum = std::move(s);
    }
    return out;
}

ColorDecomposeRecipeResult result_from_abi(const CRCloseRecipeResult& r)
{
    ColorDecomposeRecipeResult out;
    if (!r.valid) return out;
    out.valid            = true;
    out.mode             = mode_from_abi(r.mode);
    out.matched_color_hex = r.matched_color_hex ? r.matched_color_hex : std::string();
    out.components.reserve(r.component_count);
    for (unsigned int i = 0; i < r.component_count; ++i) {
        out.components.push_back(component_from_abi(r.components[i]));
    }
    return out;
}

// Project eligibility stays in the host. The library resolves color identity,
// material groups, candidate recipes and their measured/spectral scores.
std::vector<CRCloseFilament> pack_physical_filaments(
    const std::vector<ColorDecomposePhysicalFilament>& filaments,
    unsigned int excluded_id = 0)
{
    std::vector<CRCloseFilament> result;
    result.reserve(filaments.size());
    for (const auto& filament : filaments) {
        if (filament.is_mixed || filament.filament_index == 0 || filament.filament_index == excluded_id ||
            (filament.type.size() >= 2 && filament.type.compare(filament.type.size() - 2, 2, "-S") == 0))
            continue;
        result.push_back({filament.color_hex.c_str(), filament.name.c_str(), filament.type.c_str(),
            filament.filament_index, filament.spectrum ? 1 : 0,
            filament.spectrum ? filament.spectrum->data() : nullptr});
    }
    return result;
}

ColorDecomposeRecipeResult recommend_material_colors(const ColorDecomposeRgb& target,
    const std::vector<CRCloseFilament>& filaments, bool include_pure, bool compatible_inputs = false)
{
    BaseColorSpectra::initialize();
    C3dRecipeComponent components[4]{};
    C3dRecipeResult result{};
    result.components = components;
    result.components_capacity = 4;
    const auto recommend = compatible_inputs ? cr_close_recommend_compatible_material_colors
                                             : cr_close_recommend_material_colors;
    if (recommend({target.r, target.g, target.b}, filaments.data(),
            static_cast<unsigned int>(filaments.size()), include_pure ? 1 : 0, &result) != CR_MATCH_OK || !result.valid)
        return {};
    ColorDecomposeRecipeResult out;
    out.valid = true;
    out.matched_color_hex = result.matched_color_hex;
    for (unsigned int i = 0; i < result.component_count; ++i) {
        const auto& source = components[i];
        ColorDecomposeRecipeComponent component;
        component.color_hex = source.color_hex;
        component.base_color = source.base_color;
        component.ratio = source.ratio;
        component.filament_index = source.filament_index;
        if (source.has_spectrum) {
            ReflectanceSpectrum spectrum;
            std::copy(source.spectrum, source.spectrum + KM_SPECTRUM_POINTS, spectrum.begin());
            component.spectrum = spectrum;
        }
        out.components.push_back(std::move(component));
    }
    return out;
}

struct DoubleWallFilament {
    unsigned int id;
    std::string color;
};

struct DoubleWallInnerMix {
    std::vector<unsigned int> components;
    std::vector<int> ratios;
    std::string color;
    ColorDecomposeRgb rgb;
};

struct DoubleWallMaterialGroup {
    std::vector<DoubleWallFilament> filaments;
    // Keep both recipe sizes represented when reducing the recommendation palette.
    std::array<std::vector<DoubleWallInnerMix>, 2> inner_mixes;
    std::array<std::vector<size_t>, 2> selected_inner_indices;
};

double swatch_distance_squared(const ColorDecomposeRgb& a, const ColorDecomposeRgb& b)
{
    const double dr = double(a.r) - double(b.r);
    const double dg = double(a.g) - double(b.g);
    const double db = double(a.b) - double(b.b);
    return dr * dr + dg * dg + db * db;
}

double swatch_distance_from_center(const ColorDecomposeRgb& color, const std::array<double, 3>& center)
{
    const double dr = double(color.r) - center[0];
    const double dg = double(color.g) - center[1];
    const double db = double(color.b) - center[2];
    return dr * dr + dg * dg + db * db;
}

// RGB distance only orders the already computed swatches; it never contributes
// to the physical mixing calculation. Keep a broad palette instead of taking
// the first pairs, which would favor the first loaded filaments.
std::vector<size_t> select_inner_palette(const std::vector<DoubleWallInnerMix>& mixes, size_t limit)
{
    std::vector<size_t> selected;
    limit = std::min(limit, mixes.size());
    if (limit == 0)
        return selected;
    selected.reserve(limit);
    std::array<double, 3> center{};
    for (const auto& mix : mixes) {
        center[0] += mix.rgb.r;
        center[1] += mix.rgb.g;
        center[2] += mix.rgb.b;
    }
    for (double& channel : center)
        channel /= double(mixes.size());
    std::vector<double> nearest(mixes.size(), std::numeric_limits<double>::max());
    std::vector<bool> used(mixes.size(), false);
    while (selected.size() < limit) {
        size_t best = mixes.size();
        double best_distance = -1.0;
        for (size_t i = 0; i < mixes.size(); ++i) {
            if (used[i])
                continue;
            const double distance = selected.empty()
                ? swatch_distance_from_center(mixes[i].rgb, center) : nearest[i];
            if (distance > best_distance) {
                best = i;
                best_distance = distance;
            }
        }
        used[best] = true;
        selected.push_back(best);
        for (size_t i = 0; i < mixes.size(); ++i)
            if (!used[i])
                nearest[i] = std::min(nearest[i], swatch_distance_squared(mixes[i].rgb, mixes[best].rgb));
    }
    return selected;
}

} // namespace

// ---------- Public C++ API (thin wrappers) ----------

std::string color_decompose_rgb_to_hex(const ColorDecomposeRgb& rgb)
{
    return color_decompose_detail::rgb_to_hex_string(rgb);
}

bool color_decompose_hex_to_rgb(const std::string& hex, ColorDecomposeRgb& out)
{
    C3dkmSrgb rgb{};
    if (c3dkm_hex_to_rgb(hex.c_str(), &rgb) != 1) return false;
    out.r = rgb.r;
    out.g = rgb.g;
    out.b = rgb.b;
    return true;
}

ColorDecomposeRecipeResult recommend_from_physical_filaments(
    const ColorDecomposeRgb& target,
    const std::vector<ColorDecomposePhysicalFilament>& physical_filaments,
    const std::string& preferred_material_type)
{
    // MaterialList inputs have already passed the caller's compatibility filter.
    (void) preferred_material_type;
    const auto filaments = pack_physical_filaments(physical_filaments);
    auto result = recommend_material_colors(target, filaments, false, true);
    return result.valid ? result : recommend_material_colors(target, filaments, true, true);
}

ColorDecomposeRecipeResult recommend_mixed_filament_color(
    const ColorDecomposeRgb& target,
    const std::vector<ColorDecomposePhysicalFilament>& physical_filaments,
    unsigned int excluded_filament_id)
{
    return recommend_material_colors(target, pack_physical_filaments(physical_filaments, excluded_filament_id), false);
}

ColorDecomposeRecipeResult lookup_standard_recipe(
    const ColorDecomposeRgb& target,
    ColorDecomposeRecipeMode mode,
    const std::string& preferred_material_type)
{
    BaseColorSpectra::initialize();
    std::string material = recipe_material(mode, preferred_material_type);
    if (mode == ColorDecomposeRecipeMode::TranslucentCMYW &&
        !has_complete_standard_palette(mode, material))
        return {};
    // With multiple CMYW catalogs, preserve the historical default for generic
    // material families such as PLA instead of relying on hash-map iteration.
    if ((mode == ColorDecomposeRecipeMode::CMYW || mode == ColorDecomposeRecipeMode::RYBW) &&
        !has_complete_standard_palette(mode, material) &&
        has_complete_standard_palette(mode, "Hyper PLA"))
        material = "Hyper PLA";
    CRCloseRecipeResult cr_result{};
    int rc = cr_close_lookup_standard_recipe(
        target.r, target.g, target.b,
        mode_to_abi(mode),
        material.empty() ? nullptr : material.c_str(),
        &cr_result);
    if (rc != 0) {
        free_close_recipe_result(cr_result);
        return ColorDecomposeRecipeResult{};
    }
    ColorDecomposeRecipeResult out = result_from_abi(cr_result);
    out.mode = mode;
    free_close_recipe_result(cr_result);
    if (out.valid) {
        for (auto& component : out.components) {
            const char* spectral = recipe_base_display_hex(mode, material, component.base_color);
            ColorDecomposeRgb rgb;
            if (spectral == nullptr || !color_decompose_hex_to_rgb(spectral, rgb))
                return {};
            const std::string spectral_hex = color_decompose_rgb_to_hex(rgb);
            ReflectanceSpectrum spectrum;
            if (BaseColorSpectra::lookup_spectrum_by_color(spectral_hex, spectrum, material))
                component.spectrum = spectrum;
            component.color_hex = BaseColorSpectra::display_color_hex(spectral_hex, material);
        }
        // Pure-result presentation follows the physical filament catalog.
        if (out.components.size() == 1)
            out.matched_color_hex = out.components.front().color_hex;
    }
    return out;
}

ColorDecomposeRecipeResult lookup_standard_base(
    ColorDecomposeRecipeMode mode, const std::string& material, const std::string& base_color)
{
    ColorDecomposeRecipeResult result;
    if (mode == ColorDecomposeRecipeMode::MaterialList ||
        !has_base_color_spectrum(mode, material, base_color))
        return result;
    BaseColorSpectra::initialize();
    const std::string resolved_material = recipe_material(mode, material);
    const char* official = recipe_base_display_hex(mode, resolved_material, base_color);
    ColorDecomposeRgb rgb;
    if (official == nullptr || !color_decompose_hex_to_rgb(official, rgb))
        return result;
    result.valid = true;
    result.mode = mode;
    const std::string spectral_hex = color_decompose_rgb_to_hex(rgb);
    result.matched_color_hex = BaseColorSpectra::display_color_hex(spectral_hex, resolved_material);
    ColorDecomposeRecipeComponent component;
    component.color_hex = result.matched_color_hex;
    ReflectanceSpectrum spectrum;
    if (BaseColorSpectra::lookup_spectrum_by_color(spectral_hex, spectrum, resolved_material))
        component.spectrum = spectrum;
    component.base_color = base_color;
    component.ratio = 100;
    result.components.push_back(std::move(component));
    return result;
}

std::string recipe_prediction_color_hex(const ColorDecomposeRecipeResult& recipe, const std::string& material)
{
    if (recipe.components.size() != 1)
        return recipe.matched_color_hex;
    const auto& component = recipe.components.front();
    if (component.spectrum)
        return rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(*component.spectrum))));
    return BaseColorSpectra::spectral_color_hex(component.color_hex, material);
}

bool has_base_color_spectrum(ColorDecomposeRecipeMode mode,
                             const std::string& material,
                             const std::string& base_color)
{
    const std::string resolved_material = recipe_material(mode, material);
    if (resolved_material.empty() || base_color.empty()) return false;
    return cr_close_has_base_color_spectrum(
        mode_to_abi(mode), resolved_material.c_str(), base_color.c_str()) == 1;
}

std::vector<DoubleWallColorRecommendation> recommend_double_wall_colors(
    const std::vector<std::string>& physical_colors,
    const std::vector<std::string>& physical_types,
    double outer_wall_thickness,
    size_t max_recommendations)
{
    std::vector<DoubleWallColorRecommendation> result;
    if (max_recommendations == 0 || physical_colors.size() < 2)
        return result;

    constexpr size_t max_physical_slots = 64;
    constexpr size_t max_inner_palette = 64;
    std::map<std::string, DoubleWallMaterialGroup> groups;
    for (size_t i = 0; i < std::min(physical_colors.size(), max_physical_slots); ++i) {
        const std::string type = i < physical_types.size() && !physical_types[i].empty()
            ? physical_types[i] : "PLA";
        if (type.size() >= 2 && type.compare(type.size() - 2, 2, "-S") == 0)
            continue;
        ColorDecomposeRgb rgb;
        if (!color_decompose_detail::parse_hex_color(
                BaseColorSpectra::spectral_color_hex(physical_colors[i], type), rgb))
            continue;
        const std::string color = color_decompose_detail::rgb_to_hex_string(rgb);
        auto& filaments = groups[type].filaments;
        if (std::any_of(filaments.begin(), filaments.end(),
                        [&color](const DoubleWallFilament& filament) { return filament.color == color; }))
            continue;
        filaments.push_back({unsigned(i + 1), color});
    }

    // Cache each inner recipe once for all outer walls of the same material.
    // Sample large triple sets before spectrum mixing, across their complete
    // lexicographic range so later filament slots remain eligible.
    constexpr size_t max_triple_combinations = 512;
    // These ratios reduce to at most 25 layers, below the stored mixture
    // cycle limit of 48. A 33/33/34 recipe would instead round to equal parts,
    // changing its preview when the inner filament is saved.
    constexpr std::array<std::array<int, 3>, 4> triple_ratios = {{
        {{32, 32, 36}}, {{50, 25, 25}}, {{25, 50, 25}}, {{25, 25, 50}}
    }};
    for (auto& entry : groups) {
        auto& group = entry.second;
        std::array<std::set<std::string>, 2> inner_colors;
        const auto add_inner_mix = [&](const std::vector<unsigned int>& components,
                                       const std::vector<int>& ratios) {
            std::vector<std::string> colors;
            std::vector<int> weights;
            for (size_t i = 0; i < components.size(); ++i) {
                colors.push_back(BaseColorSpectra::spectral_color_hex(
                    physical_colors[components[i] - 1], entry.first));
                weights.push_back(ratios[i] * 100);
            }
            const std::string blended = BaseColorSpectra::blend_color_multi_spectrum_first(colors, weights, entry.first);
            ColorDecomposeRgb rgb;
            if (!color_decompose_detail::parse_hex_color(blended, rgb))
                return;
            const size_t kind = components.size() - 2;
            const std::string color = color_decompose_detail::rgb_to_hex_string(rgb);
            if (inner_colors[kind].insert(color).second)
                group.inner_mixes[kind].push_back({components, ratios, blended, rgb});
        };
        const size_t n = group.filaments.size();
        for (size_t a = 0; a < n; ++a)
            for (size_t b = a + 1; b < n; ++b)
                for (int ratio_a : {25, 50, 75})
                    add_inner_mix({group.filaments[a].id, group.filaments[b].id}, {ratio_a, 100 - ratio_a});

        const size_t triple_count = n >= 3 ? n * (n - 1) * (n - 2) / 6 : 0;
        const size_t samples = std::min(triple_count, max_triple_combinations);
        size_t rank = 0;
        size_t sampled = 0;
        for (size_t a = 0; a < n && sampled < samples; ++a) {
            for (size_t b = a + 1; b < n && sampled < samples; ++b) {
                for (size_t c = b + 1; c < n && sampled < samples; ++c, ++rank) {
                    if (rank != sampled * triple_count / samples)
                        continue;
                    const std::vector<unsigned int> components = {
                        group.filaments[a].id, group.filaments[b].id, group.filaments[c].id};
                    for (const auto& ratios : triple_ratios)
                        add_inner_mix(components, std::vector<int>(ratios.begin(), ratios.end()));
                    ++sampled;
                }
            }
        }
        size_t pair_limit = std::min(group.inner_mixes[0].size(), max_inner_palette / 2);
        const size_t triple_limit = std::min(group.inner_mixes[1].size(), max_inner_palette - pair_limit);
        pair_limit = std::min(group.inner_mixes[0].size(), max_inner_palette - triple_limit);
        group.selected_inner_indices[0] = select_inner_palette(group.inner_mixes[0], pair_limit);
        group.selected_inner_indices[1] = select_inner_palette(group.inner_mixes[1], triple_limit);
    }

    if (!std::isfinite(outer_wall_thickness) || outer_wall_thickness <= 0.0)
        outer_wall_thickness = COLOR_DECOMPOSE_OUTER_WALL_THICKNESS;

    struct Candidate {
        unsigned int outer_id;
        const DoubleWallInnerMix* inner;
        std::string color;
        ColorDecomposeRgb rgb;
        double nearest = std::numeric_limits<double>::max();
        bool selected = false;
    };
    std::vector<Candidate> candidates;
    std::array<std::set<std::string>, 2> display_colors;
    // Deduplicate within each recipe size: a matching two-color swatch must
    // not remove a usable three-color recipe. The total inner palette per
    // material remains 64, bounding the candidate set to 64 * 64 swatches.
    for (size_t rank = 0; rank < max_inner_palette; ++rank) {
        for (const auto& entry : groups) {
            const auto& group = entry.second;
            for (size_t kind = 0; kind < group.inner_mixes.size(); ++kind) {
                if (rank >= group.selected_inner_indices[kind].size())
                    continue;
                const auto& inner = group.inner_mixes[kind][group.selected_inner_indices[kind][rank]];
                for (const auto& outer : group.filaments) {
                    if (color_decompose_detail::rgb_to_hex_string(inner.rgb) == outer.color)
                        continue;
                    const std::string& outer_hex = outer.color;
                    const std::string color = double_wall_composite_hex(
                        outer_hex, inner.color,
                        double_wall_display_transmittance(outer_hex, outer_wall_thickness, entry.first));
                    ColorDecomposeRgb rgb;
                    if (color == outer.color || !color_decompose_detail::parse_hex_color(color, rgb) ||
                        !display_colors[kind].insert(color).second)
                        continue;
                    candidates.push_back({outer.id, &inner, color, rgb});
                }
            }
        }
    }
    if (candidates.empty())
        return result;

    const size_t limit = std::min(max_recommendations, candidates.size());
    result.reserve(limit);
    std::array<size_t, 2> kind_uses{};
    std::array<std::array<size_t, max_physical_slots>, 2> outer_uses{};
    std::array<double, 3> center{};
    for (const auto& candidate : candidates) {
        center[0] += candidate.rgb.r;
        center[1] += candidate.rgb.g;
        center[2] += candidate.rgb.b;
    }
    for (double& channel : center)
        channel /= double(candidates.size());

    while (result.size() < limit) {
        size_t least_kind_uses = std::numeric_limits<size_t>::max();
        for (const auto& candidate : candidates)
            if (!candidate.selected)
                least_kind_uses = std::min(least_kind_uses, kind_uses[candidate.inner->components.size() - 2]);
        size_t least_uses = std::numeric_limits<size_t>::max();
        for (const auto& candidate : candidates) {
            const size_t kind = candidate.inner->components.size() - 2;
            if (!candidate.selected && kind_uses[kind] == least_kind_uses)
                least_uses = std::min(least_uses, outer_uses[kind][candidate.outer_id - 1]);
        }
        size_t best = candidates.size();
        double best_distance = -1.0;
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& candidate = candidates[i];
            const size_t kind = candidate.inner->components.size() - 2;
            if (candidate.selected || kind_uses[kind] != least_kind_uses ||
                outer_uses[kind][candidate.outer_id - 1] != least_uses)
                continue;
            const double distance = result.empty()
                ? swatch_distance_from_center(candidate.rgb, center) : candidate.nearest;
            if (distance > best_distance) {
                best = i;
                best_distance = distance;
            }
        }
        auto& chosen = candidates[best];
        chosen.selected = true;
        const auto& inner = *chosen.inner;
        const size_t kind = inner.components.size() - 2;
        ++kind_uses[kind];
        ++outer_uses[kind][chosen.outer_id - 1];
        result.push_back({chosen.outer_id, inner.components, inner.ratios, inner.color, chosen.color});
        for (auto& candidate : candidates)
            if (!candidate.selected)
                candidate.nearest = std::min(candidate.nearest,
                    swatch_distance_squared(candidate.rgb, chosen.rgb));
    }
    return result;
}

// ---------- Two-wall optical composition ----------
//
// Prediction and inverse operations are owned by the closed color library.

double double_wall_transmittance_from_td(double td, double thickness)
{
    return cr_close_double_wall_transmittance_from_td(td, thickness);
}
double double_wall_default_transmittance(double thickness)
{
    return cr_close_double_wall_default_transmittance(thickness);
}
double double_wall_transmittance(const std::string& outer, double thickness, const std::string& material)
{
    BaseColorSpectra::initialize();
    return cr_close_double_wall_transmittance(outer.c_str(), thickness, material.c_str(), -1.0);
}
double double_wall_display_transmittance(const std::string& outer, double thickness, const std::string& material)
{
    BaseColorSpectra::initialize();
    return cr_close_double_wall_transmittance(outer.c_str(), thickness, material.c_str(),
        cr_close_double_wall_default_transmittance(thickness));
}
std::string double_wall_composite_hex(const std::string& outer, const std::string& inner, double transmittance)
{
    char result[8]{};
    return cr_close_double_wall_composite_hex(outer.c_str(), inner.c_str(), transmittance, result) == CR_MATCH_OK
        ? result : std::string();
}
std::string double_wall_inverse_inner_hex(const std::string& target, const std::string& outer, double transmittance)
{
    char result[8]{};
    return cr_close_double_wall_inner_target_hex(target.c_str(), outer.c_str(), transmittance, result) == CR_MATCH_OK
        ? result : std::string();
}

} // namespace Slic3r
