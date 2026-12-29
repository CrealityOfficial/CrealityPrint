#include "ColorDecomposeKM.hpp"

#include "Utils.hpp"
#include "cr_km_recipe.h"

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>

namespace Slic3r {
namespace {

std::mutex resource_mutex;
std::string configured_resources, configured_cache;
bool resources_initialized = false;

void configure_resources(bool refresh)
{
    std::lock_guard<std::mutex> lock(resource_mutex);
    const std::string resources = resources_dir();
    const std::string cache = data_dir();
    if (refresh || !resources_initialized || configured_resources != resources || configured_cache != cache) {
        cr_close_set_resources_dir(resources.c_str());
        cr_close_set_color_cache_dir(cache.c_str());
        configured_resources = resources;
        configured_cache = cache;
        resources_initialized = true;
    }
}

std::vector<const char*> color_pointers(const std::vector<std::string>& colors)
{
    std::vector<const char*> pointers;
    pointers.reserve(colors.size());
    for (const auto& color : colors) pointers.push_back(color.c_str());
    return pointers;
}

std::string predict(const std::vector<std::string>& colors, const std::vector<int>& weights,
                    const std::string& material, bool display_pure)
{
    if (colors.empty() || colors.size() != weights.size()) return "#000000";
    configure_resources(false);
    const auto pointers = color_pointers(colors);
    CRColorPrediction result{};
    if (cr_close_predict_color_hexes(pointers.data(), weights.data(), static_cast<unsigned int>(colors.size()),
            material.c_str(), display_pure ? 1 : 0, &result) != CR_MATCH_OK) return "#000000";
    return rgb_to_hex({result.rgb.r, result.rgb.g, result.rgb.b});
}

} // namespace

double km_function(double reflectance) { return c3dkm_function(reflectance); }
double km_inverse(double ks) { return c3dkm_inverse(ks); }

ReflectanceSpectrum km_mix_spectra(const std::vector<ReflectanceSpectrum>& spectra,
                                  const std::vector<int>& weights)
{
    ReflectanceSpectrum result{};
    if (spectra.empty() || spectra.size() != weights.size()) return result;
    std::vector<C3dkmSpectrum> input(spectra.size());
    for (size_t i = 0; i < spectra.size(); ++i)
        std::copy(spectra[i].begin(), spectra[i].end(), input[i].v);
    c3dkm_mix_spectra(input.data(), weights.data(), static_cast<unsigned int>(input.size()), result.data());
    return result;
}

XyzColor reflectance_to_xyz(const ReflectanceSpectrum& spectrum)
{
    const auto value = c3dkm_reflectance_to_xyz(spectrum.data());
    return {value.x, value.y, value.z};
}
LabColor xyz_to_lab(const XyzColor& xyz)
{
    const auto value = c3dkm_xyz_to_lab({xyz.x, xyz.y, xyz.z});
    return {value.L, value.a, value.b};
}
SRgb lab_to_srgb(const LabColor& lab)
{
    const auto value = c3dkm_lab_to_srgb({lab.l, lab.a, lab.b});
    return {value.r, value.g, value.b};
}
LabColor srgb_to_lab(const SRgb& rgb)
{
    const auto value = c3dkm_srgb_to_lab({rgb.r, rgb.g, rgb.b});
    return {value.L, value.a, value.b};
}
std::string rgb_to_hex(const SRgb& rgb)
{
    char result[8]{};
    return c3dkm_rgb_to_hex({rgb.r, rgb.g, rgb.b}, result) == 0 ? result : std::string();
}
bool hex_to_rgb(const std::string& hex, SRgb& out)
{
    C3dkmSrgb value{};
    if (c3dkm_hex_to_rgb(hex.c_str(), &value) != 1) return false;
    out = {value.r, value.g, value.b};
    return true;
}
double delta_e76(const LabColor& first, const LabColor& second)
{
    return c3dkm_delta_e76({first.l, first.a, first.b}, {second.l, second.a, second.b});
}
double delta_e2000(const LabColor& first, const LabColor& second)
{
    return c3dkm_delta_e2000({first.l, first.a, first.b}, {second.l, second.a, second.b});
}

double pure_color_match_error(const SRgb& target, const SRgb& own_color,
                             const ReflectanceSpectrum* spectrum)
{
    double error = std::numeric_limits<double>::infinity();
    cr_close_pure_color_match_error({target.r, target.g, target.b},
        {own_color.r, own_color.g, own_color.b}, spectrum ? spectrum->data() : nullptr, &error);
    return error;
}

std::string km_blend_color_multi_with_spectra(const std::vector<std::string>& colors,
    const std::vector<ReflectanceSpectrum>& spectra, const std::vector<int>& weights)
{
    if (colors.size() != weights.size() || colors.size() != spectra.size()) return {};
    if (colors.empty() || std::none_of(weights.begin(), weights.end(), [](int w) { return w > 0; }))
        return "#000000";
    return rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(km_mix_spectra(spectra, weights)))));
}
std::string km_blend_color_multi_hex(const std::vector<std::string>& colors, const std::vector<int>& weights)
{
    if (colors.empty() || colors.size() != weights.size()) return {};
    const auto pointers = color_pointers(colors);
    char result[8]{};
    return cr_close_km_blend_color_multi_hex(pointers.data(), weights.data(),
        static_cast<unsigned int>(colors.size()), result) == 0 ? result : std::string();
}

namespace BaseColorSpectra {

void initialize() { configure_resources(false); }
void invalidate() { configure_resources(true); }

bool lookup_spectrum_by_color(const std::string& color, ReflectanceSpectrum& out, const std::string& material)
{
    initialize();
    return cr_close_lookup_color_spectrum(color.c_str(), material.c_str(), out.data()) == CR_MATCH_OK;
}
std::string spectral_color_hex(const std::string& color, const std::string& material)
{
    initialize();
    char result[8]{};
    return cr_close_resolve_color_hex(color.c_str(), material.c_str(), 0, result) == CR_MATCH_OK ? result : color;
}
std::string display_color_hex(const std::string& color, const std::string& material)
{
    initialize();
    char result[8]{};
    return cr_close_resolve_color_hex(color.c_str(), material.c_str(), 1, result) == CR_MATCH_OK ? result : color;
}
std::vector<std::string> spectral_color_hexes(const std::vector<std::string>& colors, const std::string& material)
{
    if (colors.empty()) return {};
    initialize();
    const auto pointers = color_pointers(colors);
    std::vector<std::array<char, 8>> output(colors.size());
    if (cr_close_resolve_color_hexes(pointers.data(), static_cast<unsigned int>(colors.size()), material.c_str(),
            0, reinterpret_cast<char (*)[8]>(output.data())) != CR_MATCH_OK) return colors;
    std::vector<std::string> result;
    result.reserve(colors.size());
    for (const auto& hex : output) result.emplace_back(hex.data());
    return result;
}
std::string display_color_for_sku(const std::string& sku, const std::string& fallback)
{
    initialize();
    char result[8]{};
    return cr_close_get_display_color_for_sku(sku.c_str(), result) == CR_MATCH_OK ? result : fallback;
}
std::string blend_color_multi_spectrum_first(const std::vector<std::string>& colors,
    const std::vector<int>& weights, const std::string& material)
{
    return predict(colors, weights, material, false);
}
std::string predict_color_multi(const std::vector<std::string>& colors,
    const std::vector<int>& weights, const std::string& material)
{
    return predict(colors, weights, material, true);
}

} // namespace BaseColorSpectra
} // namespace Slic3r
