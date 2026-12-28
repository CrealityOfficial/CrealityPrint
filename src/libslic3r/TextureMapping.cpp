#include "TextureMapping.hpp"
#include "TextureMappingTargetColor.hpp"

#include "ExtrusionEntityCollection.hpp"
#include "Model.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"
#include "Print.hpp"
#include "PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace Slic3r {
namespace {

using Json = nlohmann::ordered_json;

bool checked_add_size_t(size_t lhs, size_t rhs, size_t &result) noexcept
{
    if (rhs > std::numeric_limits<size_t>::max() - lhs)
        return false;
    result = lhs + rhs;
    return true;
}

std::string layout_count_text(const TextureMappingIdContext &id_context, size_t texture_zone_count)
{
    std::ostringstream message;
    message << "N=" << id_context.num_physical
            << ", M=" << id_context.mixed_virtual_count
            << ", T=" << texture_zone_count;
    return message.str();
}

float clamp_finite(float value, float minimum, float maximum, float fallback,
                   bool &changed) noexcept
{
    if (!std::isfinite(value)) {
        changed = true;
        return fallback;
    }
    const float clamped = std::clamp(value, minimum, maximum);
    changed = changed || clamped != value;
    return clamped;
}

float normalized_angle(float value, bool &changed) noexcept
{
    if (!std::isfinite(value)) {
        changed = true;
        return 0.f;
    }
    float normalized = std::fmod(value, 360.f);
    if (normalized < 0.f)
        normalized += 360.f;
    changed = changed || normalized != value;
    return normalized;
}

bool is_error_diagnostic(const std::string &diagnostic) noexcept
{
    return diagnostic.rfind("error:", 0) == 0;
}

void append_zone_error(TextureMappingZone &zone, const std::string &message)
{
    zone.definition_state = TextureMappingDefinitionState::BrokenDefinition;
    zone.definition_diagnostics.emplace_back("error: " + message);
}

void append_zone_warning(TextureMappingZone &zone, const std::string &message)
{
    zone.definition_diagnostics.emplace_back("warning: " + message);
}

bool key_allowed(std::string_view key, std::initializer_list<std::string_view> allowed) noexcept
{
    return std::find(allowed.begin(), allowed.end(), key) != allowed.end();
}

bool find_unknown_key(const Json                              &object,
                      std::initializer_list<std::string_view> allowed,
                      const std::string                      &path,
                      std::string                            &unknown_path)
{
    if (!object.is_object())
        return false;
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (!key_allowed(it.key(), allowed)) {
            unknown_path = path + "." + it.key();
            return true;
        }
    }
    return false;
}

bool find_unknown_schema_key(const Json &root, std::string &unknown_path)
{
    if (find_unknown_key(root, { "schema", "zones" }, "$", unknown_path))
        return true;

    const Json &zones = root.at("zones");
    for (size_t idx = 0; idx < zones.size(); ++idx) {
        const Json &zone = zones[idx];
        const std::string path = "$.zones[" + std::to_string(idx) + "]";
        if (find_unknown_key(zone,
            { "uid", "name", "enabled", "components", "solver_options", "mapping_options",
              "sidewall_options", "contoning_options" }, path, unknown_path))
            return true;
        if (!zone.is_object())
            continue;

        auto inspect_child = [&](const char *name,
                                 std::initializer_list<std::string_view> allowed) {
            const auto child = zone.find(name);
            return child != zone.end() && child->is_object() &&
                   find_unknown_key(*child, allowed, path + "." + name, unknown_path);
        };

        if (inspect_child("components", { "component_ids" }) ||
            inspect_child("solver_options",
                { "color_metric", "mix_model", "lookup_mode", "dithering_enabled",
                  "dithering_method" }) ||
            inspect_child("mapping_options", {}) ||
            inspect_child("sidewall_options",
                { "modulation_mode", "td_calibration_mode",
                  "component_transmission_distances_mm",
                  "sampling_resolution_mm", "maximum_inset_mm", "minimum_visibility_enabled",
                  "minimum_visibility_pct", "filament_overhang_contrast_pct", "tone_gamma",
                  "component_surface_offsets_mm", "component_angles_deg", "component_strength_pct",
                  "component_minimum_offset_pct", "high_resolution_sampling", "protect_seams",
                  "protect_small_perimeters", "protect_top_visible_walls",
                  "smooth_width_transitions", "clip_rebuilt_geometry",
                  "fallback_to_original_geometry" }) ||
            inspect_child("contoning_options", {}))
            return true;
    }
    return false;
}

void parse_bool_field(const Json &object, const char *key, bool &target,
                      TextureMappingZone &zone, const std::string &path)
{
    const auto it = object.find(key);
    if (it == object.end())
        return;
    if (!it->is_boolean()) {
        append_zone_error(zone, path + "." + key + " must be boolean");
        return;
    }
    target = it->get<bool>();
}

void parse_float_field(const Json &object, const char *key, float &target,
                       TextureMappingZone &zone, const std::string &path)
{
    const auto it = object.find(key);
    if (it == object.end())
        return;
    if (!it->is_number()) {
        append_zone_error(zone, path + "." + key + " must be numeric");
        return;
    }
    const double value = it->get<double>();
    target = std::isfinite(value) &&
             value >= -double(std::numeric_limits<float>::max()) &&
             value <= double(std::numeric_limits<float>::max()) ?
        float(value) : std::numeric_limits<float>::quiet_NaN();
}

void parse_float_vector_field(const Json &object, const char *key, std::vector<float> &target,
                              TextureMappingZone &zone, const std::string &path)
{
    const auto it = object.find(key);
    if (it == object.end())
        return;
    if (!it->is_array()) {
        append_zone_error(zone, path + "." + key + " must be an array");
        return;
    }

    target.clear();
    target.reserve(it->size());
    for (size_t idx = 0; idx < it->size(); ++idx) {
        const Json &entry = (*it)[idx];
        if (!entry.is_number()) {
            append_zone_error(zone, path + "." + key + " contains a non-numeric value");
            continue;
        }
        const double value = entry.get<double>();
        target.emplace_back(std::isfinite(value) &&
                            value >= -double(std::numeric_limits<float>::max()) &&
                            value <= double(std::numeric_limits<float>::max()) ?
            float(value) : std::numeric_limits<float>::quiet_NaN());
    }
}

std::optional<TextureMappingModulationMode> parse_modulation_mode_token(std::string_view token) noexcept
{
    if (token == "line_width")
        return TextureMappingModulationMode::LineWidth;
    if (token == "perimeter_path_v2")
        return TextureMappingModulationMode::PerimeterPathV2;
    return std::nullopt;
}

const char *modulation_mode_token(TextureMappingModulationMode mode) noexcept
{
    switch (mode) {
    case TextureMappingModulationMode::LineWidth:       return "line_width";
    case TextureMappingModulationMode::PerimeterPathV2: return "perimeter_path_v2";
    }
    return "line_width";
}

std::optional<TextureMappingTDCalibrationMode> parse_td_calibration_mode_token(
    std::string_view token) noexcept
{
    if (token == "none")
        return TextureMappingTDCalibrationMode::None;
    if (token == "absolute")
        return TextureMappingTDCalibrationMode::Absolute;
    if (token == "neighbor")
        return TextureMappingTDCalibrationMode::Neighbor;
    return std::nullopt;
}

const char *td_calibration_mode_token(TextureMappingTDCalibrationMode mode) noexcept
{
    switch (mode) {
    case TextureMappingTDCalibrationMode::None:     return "none";
    case TextureMappingTDCalibrationMode::Absolute: return "absolute";
    case TextureMappingTDCalibrationMode::Neighbor: return "neighbor";
    }
    return "absolute";
}

bool valid_transmission_distance_mm(float value) noexcept
{
    return std::isfinite(value) &&
           (value == 0.f ||
            (value >= TextureMappingSidewallOptions::kMinTransmissionDistanceMm &&
             value <= TextureMappingSidewallOptions::kMaxTransmissionDistanceMm));
}

void parse_solver_options(const Json &entry, TextureMappingZone &zone, const std::string &path)
{
    const auto it = entry.find("solver_options");
    if (it == entry.end())
        return;
    if (!it->is_object()) {
        append_zone_error(zone, path + ".solver_options must be an object");
        return;
    }

    auto parse_token = [&](const char *key, auto parser, auto &target) {
        const auto token_it = it->find(key);
        if (token_it == it->end())
            return;
        if (!token_it->is_string()) {
            append_zone_error(zone, path + ".solver_options." + key + " must be a string token");
            return;
        }
        const auto value = parser(token_it->get_ref<const std::string &>());
        if (!value) {
            append_zone_error(zone, path + ".solver_options." + key + " has an unsupported token");
            return;
        }
        target = *value;
    };

    parse_token("color_metric", parse_color_metric_token, zone.solver_options.color_metric);
    parse_token("mix_model", parse_mix_model_token, zone.solver_options.mix_model);
    parse_token("lookup_mode", parse_color_lookup_mode_token, zone.solver_options.lookup_mode);
    parse_token("dithering_method", parse_color_dithering_method_token,
                zone.solver_options.dithering_method);
    parse_bool_field(*it, "dithering_enabled", zone.solver_options.dithering_enabled,
                     zone, path + ".solver_options");
}

void parse_sidewall_options(const Json &entry, TextureMappingZone &zone, const std::string &path)
{
    const auto it = entry.find("sidewall_options");
    if (it == entry.end())
        return;
    if (!it->is_object()) {
        append_zone_error(zone, path + ".sidewall_options must be an object");
        return;
    }

    TextureMappingSidewallOptions &options = zone.sidewall_options;
    const std::string options_path = path + ".sidewall_options";

    const auto modulation_mode = it->find("modulation_mode");
    if (modulation_mode != it->end()) {
        if (!modulation_mode->is_string()) {
            append_zone_error(zone, options_path + ".modulation_mode must be a string token");
        } else {
            const auto parsed = parse_modulation_mode_token(
                modulation_mode->get_ref<const std::string &>());
            if (parsed)
                options.modulation_mode = *parsed;
            else
                append_zone_error(zone, options_path + ".modulation_mode has an unsupported token");
        }
    }

    const auto td_calibration_mode = it->find("td_calibration_mode");
    if (td_calibration_mode != it->end()) {
        if (!td_calibration_mode->is_string()) {
            append_zone_error(zone, options_path + ".td_calibration_mode must be a string token");
        } else {
            const auto parsed = parse_td_calibration_mode_token(
                td_calibration_mode->get_ref<const std::string &>());
            if (parsed)
                options.td_calibration_mode = *parsed;
            else
                append_zone_error(zone, options_path + ".td_calibration_mode has an unsupported token");
        }
    }

    const auto transmission_distances = it->find("component_transmission_distances_mm");
    if (transmission_distances != it->end()) {
        if (!transmission_distances->is_array()) {
            append_zone_error(zone,
                options_path + ".component_transmission_distances_mm must be an array");
        } else {
            options.component_transmission_distances_mm.clear();
            options.component_transmission_distances_mm.reserve(transmission_distances->size());
            for (size_t idx = 0; idx < transmission_distances->size(); ++idx) {
                const Json &value_json = (*transmission_distances)[idx];
                if (!value_json.is_number()) {
                    append_zone_error(zone,
                        options_path + ".component_transmission_distances_mm[" +
                        std::to_string(idx) + "] must be numeric");
                    options.component_transmission_distances_mm.emplace_back(
                        std::numeric_limits<float>::quiet_NaN());
                    continue;
                }
                const double value = value_json.get<double>();
                // serialize_definitions() promotes the canonical float 0.01f
                // to double. Accept that exact round-trip spelling without
                // broadening the lower bound to arbitrary sub-0.01 values.
                const bool valid_domain =
                    std::isfinite(value) &&
                    (value == 0.0 ||
                     (value >= 0.01 && value <= 50.0) ||
                     value == double(TextureMappingSidewallOptions::kMinTransmissionDistanceMm));
                if (!valid_domain) {
                    append_zone_error(zone,
                        options_path + ".component_transmission_distances_mm[" +
                        std::to_string(idx) + "] must be 0 or between 0.01 and 50 mm");
                }
                options.component_transmission_distances_mm.emplace_back(
                    std::isfinite(value) &&
                    value >= -double(std::numeric_limits<float>::max()) &&
                    value <= double(std::numeric_limits<float>::max()) ?
                        float(value) : std::numeric_limits<float>::quiet_NaN());
            }
        }
    }

    parse_float_field(*it, "sampling_resolution_mm", options.sampling_resolution_mm, zone, options_path);
    parse_float_field(*it, "maximum_inset_mm", options.maximum_inset_mm, zone, options_path);
    parse_bool_field(*it, "minimum_visibility_enabled", options.minimum_visibility_enabled, zone, options_path);
    parse_float_field(*it, "minimum_visibility_pct", options.minimum_visibility_pct, zone, options_path);
    parse_float_field(*it, "filament_overhang_contrast_pct", options.filament_overhang_contrast_pct,
                      zone, options_path);
    parse_float_field(*it, "tone_gamma", options.tone_gamma, zone, options_path);
    parse_float_vector_field(*it, "component_surface_offsets_mm", options.component_surface_offsets_mm,
                             zone, options_path);
    parse_float_vector_field(*it, "component_angles_deg", options.component_angles_deg,
                             zone, options_path);
    parse_float_vector_field(*it, "component_strength_pct", options.component_strength_pct,
                             zone, options_path);
    parse_float_vector_field(*it, "component_minimum_offset_pct",
                             options.component_minimum_offset_pct, zone, options_path);
    parse_bool_field(*it, "high_resolution_sampling", options.high_resolution_sampling, zone, options_path);
    parse_bool_field(*it, "protect_seams", options.protect_seams, zone, options_path);
    parse_bool_field(*it, "protect_small_perimeters", options.protect_small_perimeters, zone, options_path);
    parse_bool_field(*it, "protect_top_visible_walls", options.protect_top_visible_walls, zone, options_path);
    parse_bool_field(*it, "smooth_width_transitions", options.smooth_width_transitions, zone, options_path);
    parse_bool_field(*it, "clip_rebuilt_geometry", options.clip_rebuilt_geometry, zone, options_path);
    parse_bool_field(*it, "fallback_to_original_geometry", options.fallback_to_original_geometry,
                     zone, options_path);
}

bool float_differs(float lhs, float rhs) noexcept
{
    return std::abs(lhs - rhs) > 1e-6f;
}

Json sidewall_options_to_json(const TextureMappingSidewallOptions &options, size_t component_count)
{
    Json result = Json::object();
    result["modulation_mode"] = modulation_mode_token(options.modulation_mode);
    result["td_calibration_mode"] = td_calibration_mode_token(options.td_calibration_mode);
    if (float_differs(options.sampling_resolution_mm,
                      TextureMappingSidewallOptions::kDefaultSamplingResolutionMm))
        result["sampling_resolution_mm"] = options.sampling_resolution_mm;
    if (float_differs(options.maximum_inset_mm,
                      TextureMappingSidewallOptions::kDefaultMaximumInsetMm))
        result["maximum_inset_mm"] = options.maximum_inset_mm;
    if (!options.minimum_visibility_enabled)
        result["minimum_visibility_enabled"] = false;
    if (float_differs(options.minimum_visibility_pct,
                      TextureMappingSidewallOptions::kDefaultMinimumVisibilityPct))
        result["minimum_visibility_pct"] = options.minimum_visibility_pct;
    if (float_differs(options.filament_overhang_contrast_pct,
                      TextureMappingSidewallOptions::kDefaultFilamentOverhangContrastPct))
        result["filament_overhang_contrast_pct"] = options.filament_overhang_contrast_pct;
    if (float_differs(options.tone_gamma, TextureMappingSidewallOptions::kDefaultToneGamma))
        result["tone_gamma"] = options.tone_gamma;
    if (!options.component_surface_offsets_mm.empty())
        result["component_surface_offsets_mm"] = options.component_surface_offsets_mm;
    if (!options.component_angles_deg.empty())
        result["component_angles_deg"] = options.component_angles_deg;
    if (!options.component_strength_pct.empty())
        result["component_strength_pct"] = options.component_strength_pct;
    if (!options.component_minimum_offset_pct.empty())
        result["component_minimum_offset_pct"] = options.component_minimum_offset_pct;
    const bool canonical_all_zero_td =
        options.component_transmission_distances_mm.size() == component_count &&
        std::all_of(options.component_transmission_distances_mm.begin(),
                    options.component_transmission_distances_mm.end(),
                    [](float value) { return std::isfinite(value) && value == 0.f; });
    if (!options.component_transmission_distances_mm.empty() && !canonical_all_zero_td)
        result["component_transmission_distances_mm"] =
            options.component_transmission_distances_mm;
    if (!options.high_resolution_sampling)
        result["high_resolution_sampling"] = false;
    if (!options.protect_seams)
        result["protect_seams"] = false;
    if (!options.protect_small_perimeters)
        result["protect_small_perimeters"] = false;
    if (!options.protect_top_visible_walls)
        result["protect_top_visible_walls"] = false;
    if (!options.smooth_width_transitions)
        result["smooth_width_transitions"] = false;
    if (!options.clip_rebuilt_geometry)
        result["clip_rebuilt_geometry"] = false;
    if (!options.fallback_to_original_geometry)
        result["fallback_to_original_geometry"] = false;
    return result;
}

Json zone_to_json(const TextureMappingZone &zone)
{
    Json entry = Json::object();
    entry["uid"] = zone.stable_id;
    if (!zone.name.empty())
        entry["name"] = zone.name;
    entry["enabled"] = zone.enabled;
    entry["components"] = Json::object();
    entry["components"]["component_ids"] = zone.component_ids;
    entry["solver_options"] = Json::object();
    entry["solver_options"]["color_metric"] = color_metric_token(zone.solver_options.color_metric);
    entry["solver_options"]["mix_model"] = mix_model_token(zone.solver_options.mix_model);
    entry["solver_options"]["lookup_mode"] = color_lookup_mode_token(zone.solver_options.lookup_mode);
    entry["solver_options"]["dithering_enabled"] = zone.solver_options.dithering_enabled;
    entry["solver_options"]["dithering_method"] =
        color_dithering_method_token(zone.solver_options.dithering_method);
    entry["mapping_options"] = Json::object();
    entry["sidewall_options"] = sidewall_options_to_json(zone.sidewall_options,
                                                        zone.component_ids.size());
    entry["contoning_options"] = Json::object();
    return entry;
}

} // namespace

std::string TextureMappingGlobalSettings::serialize() const
{
    const float safe_opacity = std::isfinite(preview_opacity_pct) ?
        std::clamp(preview_opacity_pct, 0.f, 100.f) :
        kDefaultPreviewOpacityPct;
    const bool defaults =
        !float_differs(safe_opacity, kDefaultPreviewOpacityPct) &&
        preview_simulate_colors == kDefaultPreviewSimulateColors &&
        preview_simulate_color_zone_ids.empty() &&
        preview_limit_resolution == kDefaultPreviewLimitResolution &&
        preview_simulate_top_surface_lod == kDefaultPreviewSimulateTopSurfaceLod;
    if (defaults)
        return {};

    Json preview_options = Json::object();
    preview_options["preview_opacity_pct"] = safe_opacity;
    preview_options["simulate_preview_colors"] = preview_simulate_colors;
    if (!preview_simulate_color_zone_ids.empty())
        preview_options["simulate_preview_color_zone_uids"] =
            preview_simulate_color_zone_ids;
    preview_options["limit_preview_resolution"] = preview_limit_resolution;
    preview_options["simulate_top_surface_lod"] = preview_simulate_top_surface_lod;

    Json root = Json::object();
    root["schema"] = kTextureMappingSchema;
    root["preview_options"] = std::move(preview_options);
    return root.dump();
}

TextureMappingGlobalSettingsLoadResult TextureMappingGlobalSettings::load(
    const std::string &serialized)
{
    *this = TextureMappingGlobalSettings{};
    if (serialized.empty())
        return { TextureMappingGlobalSettingsLoadState::Empty, {} };

    auto recovered = [](TextureMappingGlobalSettingsLoadState state,
                        std::string                           diagnostic) {
        return TextureMappingGlobalSettingsLoadResult {
            state, { std::move(diagnostic) }
        };
    };

    Json root;
    try {
        root = Json::parse(serialized);
    } catch (const std::exception &exception) {
        return recovered(
            TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
            std::string("texture_mapping_global_settings JSON is malformed: ") +
                exception.what());
    }

    if (!root.is_object() || !root.contains("schema") ||
        !root.contains("preview_options") ||
        !root["preview_options"].is_object()) {
        return recovered(
            TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
            "texture_mapping_global_settings must be a schema object containing preview_options");
    }

    bool schema_is_one = false;
    if (root["schema"].is_number_unsigned())
        schema_is_one = root["schema"].get<uint64_t>() == uint64_t(kTextureMappingSchema);
    else if (root["schema"].is_number_integer())
        schema_is_one = root["schema"].get<int64_t>() == int64_t(kTextureMappingSchema);
    if (!schema_is_one) {
        return recovered(
            TextureMappingGlobalSettingsLoadState::RecoveredUnsupportedSchema,
            "texture_mapping_global_settings uses an unsupported schema; defaults were restored");
    }

    std::string unknown_path;
    if (find_unknown_key(root, { "schema", "preview_options" }, "$", unknown_path) ||
        find_unknown_key(root["preview_options"],
            { "preview_opacity_pct", "simulate_preview_colors",
              "simulate_preview_color_zone_uids",
              "limit_preview_resolution", "simulate_top_surface_lod" },
            "$.preview_options", unknown_path)) {
        return recovered(
            TextureMappingGlobalSettingsLoadState::RecoveredUnknownKeys,
            "unknown texture_mapping_global_settings key " + unknown_path +
                "; defaults were restored");
    }

    TextureMappingGlobalSettings loaded;
    const Json &preview_options = root["preview_options"];
    const auto opacity = preview_options.find("preview_opacity_pct");
    if (opacity != preview_options.end()) {
        if (!opacity->is_number()) {
            return recovered(
                TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
                "texture_mapping_global_settings $.preview_options.preview_opacity_pct must be numeric");
        }
        const double value = opacity->get<double>();
        if (!std::isfinite(value) || value < 0.0 || value > 100.0) {
            return recovered(
                TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
                "texture_mapping_global_settings $.preview_options.preview_opacity_pct is outside 0..100");
        }
        loaded.preview_opacity_pct = float(value);
    }

    auto parse_preview_bool = [&](const char *key, bool &target) {
        const auto it = preview_options.find(key);
        if (it == preview_options.end())
            return true;
        if (!it->is_boolean())
            return false;
        target = it->get<bool>();
        return true;
    };
    if (!parse_preview_bool("simulate_preview_colors", loaded.preview_simulate_colors) ||
        !parse_preview_bool("limit_preview_resolution", loaded.preview_limit_resolution) ||
        !parse_preview_bool("simulate_top_surface_lod", loaded.preview_simulate_top_surface_lod)) {
        return recovered(
            TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
            "texture_mapping_global_settings preview boolean fields must be boolean");
    }

    const auto zone_uids = preview_options.find(
        "simulate_preview_color_zone_uids");
    if (zone_uids != preview_options.end()) {
        if (!zone_uids->is_array()) {
            return recovered(
                TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
                "texture_mapping_global_settings $.preview_options.simulate_preview_color_zone_uids must be an array");
        }
        std::unordered_set<uint64_t> seen;
        loaded.preview_simulate_color_zone_ids.reserve(zone_uids->size());
        for (const Json &uid : *zone_uids) {
            uint64_t value = 0;
            if (uid.is_number_unsigned())
                value = uid.get<uint64_t>();
            else if (uid.is_number_integer()) {
                const int64_t signed_value = uid.get<int64_t>();
                if (signed_value > 0)
                    value = uint64_t(signed_value);
            }
            if (value == 0 || !seen.insert(value).second) {
                return recovered(
                    TextureMappingGlobalSettingsLoadState::RecoveredMalformed,
                    "texture_mapping_global_settings $.preview_options.simulate_preview_color_zone_uids contains an invalid or duplicate ID");
            }
            loaded.preview_simulate_color_zone_ids.emplace_back(value);
        }
    }
    *this = loaded;
    return { TextureMappingGlobalSettingsLoadState::Ready, {} };
}

std::optional<unsigned int> TextureMappingLayout::zone_id_for_index(size_t zone_index) const noexcept
{
    if (!executable() || zone_index >= texture_zone_count)
        return std::nullopt;

    size_t base = 0;
    size_t offset = 0;
    size_t runtime_id = 0;
    if (!checked_add_size_t(id_context.num_physical, id_context.mixed_virtual_count, base) ||
        !checked_add_size_t(zone_index, size_t(1), offset) ||
        !checked_add_size_t(base, offset, runtime_id) ||
        runtime_id > std::numeric_limits<unsigned int>::max())
        return std::nullopt;
    return static_cast<unsigned int>(runtime_id);
}

TextureMappingLayout checked_texture_mapping_layout(const TextureMappingIdContext &id_context,
                                                     size_t                         texture_zone_count)
{
    TextureMappingLayout layout;
    layout.id_context = id_context;
    layout.texture_zone_count = texture_zone_count;

    size_t physical_and_mixed = 0;
    size_t total = 0;
    if (!checked_add_size_t(id_context.num_physical, id_context.mixed_virtual_count,
                            physical_and_mixed) ||
        !checked_add_size_t(physical_and_mixed, texture_zone_count, total)) {
        layout.state = TextureMappingLayoutState::ArithmeticOverflow;
        layout.total_runtime_channels = std::nullopt;
        layout.diagnostic = "runtime channel count overflows size_t (" +
                            layout_count_text(id_context, texture_zone_count) + ")";
        return layout;
    }

    layout.total_runtime_channels = total;
    const size_t public_mixed_span = id_context.effective_public_mixed_span();
    if (public_mixed_span > id_context.mixed_virtual_count) {
        layout.state = TextureMappingLayoutState::ChannelLimitExceeded;
        layout.diagnostic = "public FullSpectrum slot span " +
                            std::to_string(public_mixed_span) +
                            " exceeds allocated mixed slot count (" +
                            layout_count_text(id_context, texture_zone_count) + ")";
        return layout;
    }

    if (id_context.num_physical > kMaxPhysicalFilaments) {
        layout.state = TextureMappingLayoutState::ChannelLimitExceeded;
        layout.diagnostic = "physical filament count exceeds " + std::to_string(kMaxPhysicalFilaments) +
                            " (" + layout_count_text(id_context, texture_zone_count) + ")";
        return layout;
    }
    // A public mixed row uses a paint ID, never a physical tool slot.
    const size_t physical_and_public_mixed =
        id_context.num_physical + public_mixed_span;
    if (physical_and_public_mixed > kMaxPaintFilamentId) {
        layout.state = TextureMappingLayoutState::ChannelLimitExceeded;
        layout.diagnostic = "physical and public FullSpectrum channel span " +
                            std::to_string(physical_and_public_mixed) +
                            " exceeds compatibility limit " +
                            std::to_string(kMaxPaintFilamentId) + " (" +
                            layout_count_text(id_context, texture_zone_count) + ")";
        return layout;
    }
    if (total > kMaxTextureMappingRuntimeChannels) {
        layout.state = TextureMappingLayoutState::ChannelLimitExceeded;
        layout.diagnostic = "runtime channel count " + std::to_string(total) +
                            " exceeds Texture Mapping storage limit " +
                            std::to_string(kMaxTextureMappingRuntimeChannels) + " (" +
                            layout_count_text(id_context, texture_zone_count) + ")";
        return layout;
    }

    // Validate both ends through the same checked ID path before publishing any
    // zone IDs. Disabled and broken zones are deliberately included in T.
    if (texture_zone_count > 0) {
        const auto first = layout.zone_id_for_index(0);
        const auto last = layout.zone_id_for_index(texture_zone_count - 1);
        if (!first || !last) {
            layout.state = TextureMappingLayoutState::ArithmeticOverflow;
            layout.total_runtime_channels = std::nullopt;
            layout.diagnostic = "runtime zone ID cannot be represented (" +
                                layout_count_text(id_context, texture_zone_count) + ")";
        }
    }
    return layout;
}

std::optional<uint64_t> texture_mapping_object_binding_stable_id(
    const ModelConfig &object_config) noexcept
{
    const auto *binding = dynamic_cast<const ConfigOptionString *>(
        object_config.option(kTextureMappingObjectBindingKey));
    if (binding == nullptr || binding->value.empty())
        return std::nullopt;

    uint64_t stable_id = 0;
    for (const unsigned char ch : binding->value) {
        if (ch < '0' || ch > '9')
            return std::nullopt;
        const uint64_t digit = uint64_t(ch - '0');
        if (stable_id >
            (std::numeric_limits<uint64_t>::max() - digit) / 10)
            return std::nullopt;
        stable_id = stable_id * 10 + digit;
    }
    return stable_id != 0 ? std::optional<uint64_t>(stable_id) :
                            std::nullopt;
}

bool set_texture_mapping_object_binding(
    ModelConfig &object_config, std::optional<uint64_t> stable_id)
{
    if (!stable_id) {
        object_config.erase(kTextureMappingObjectBindingKey);
        return true;
    }
    if (*stable_id == 0)
        return false;
    object_config.set_key_value(
        kTextureMappingObjectBindingKey,
        new ConfigOptionString(std::to_string(*stable_id)));
    return true;
}

size_t migrate_legacy_texture_mapping_object_bindings(
    Model &model, const TextureMappingManager &manager)
{
    if (manager.read_only_protected() ||
        !manager.executable_layout())
        return 0;

    size_t migrated = 0;
    for (ModelObject *object : model.objects) {
        if (object == nullptr ||
            texture_mapping_object_binding_stable_id(
                object->config))
            continue;
        const ConfigOption *object_wall =
            object->config.option("wall_filament");
        const TextureMappingZone *zone =
            object_wall != nullptr && object_wall->getInt() > 0 ?
                manager.zone_from_runtime_id(
                    static_cast<unsigned int>(
                        object_wall->getInt())) :
                nullptr;
        if (zone == nullptr || !zone->zone_id_1based)
            continue;

        const int legacy_runtime_id =
            static_cast<int>(*zone->zone_id_1based);
        set_texture_mapping_object_binding(
            object->config, zone->stable_id);
        object->config.erase("wall_filament");
        for (ModelVolume *volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            const ConfigOption *volume_wall =
                volume->config.option("wall_filament");
            if (volume_wall != nullptr &&
                volume_wall->getInt() == legacy_runtime_id)
                volume->config.erase("wall_filament");
        }
        ++migrated;
    }
    return migrated;
}

namespace {

void apply_texture_mapping_tool_recursive(ExtrusionEntityCollection &collection,
                                          int physical_tool_0based) noexcept
{
    collection.texture_mapping_extruder_override = physical_tool_0based;
    for (ExtrusionEntity *entity : collection.entities)
        if (auto *nested = dynamic_cast<ExtrusionEntityCollection *>(entity))
            apply_texture_mapping_tool_recursive(*nested, physical_tool_0based);
}

bool validate_texture_mapping_tool_recursive(
    const ExtrusionEntityCollection                   &collection,
    int                                                expected_tool_0based,
    size_t                                             num_physical,
    size_t                                             target_index,
    TextureMappingObjectLayerToolRoutingResult        &result) noexcept
{
    const int existing_tool = collection.texture_mapping_extruder_override;
    if (existing_tool < -1 ||
        (existing_tool >= 0 && static_cast<size_t>(existing_tool) >= num_physical)) {
        result.state = TextureMappingObjectLayerToolRoutingState::InvalidPhysicalTool;
        result.problem_tool_0based = existing_tool;
        result.problem_target_index = target_index;
        return false;
    }
    if (existing_tool >= 0 && existing_tool != expected_tool_0based) {
        result.state = TextureMappingObjectLayerToolRoutingState::ConflictingPhysicalTools;
        result.problem_tool_0based = existing_tool;
        result.problem_target_index = target_index;
        return false;
    }
    for (const ExtrusionEntity *entity : collection.entities)
        if (const auto *nested = dynamic_cast<const ExtrusionEntityCollection *>(entity);
            nested != nullptr && !validate_texture_mapping_tool_recursive(
                *nested, expected_tool_0based, num_physical, target_index, result))
            return false;
    return true;
}

} // namespace

TextureMappingObjectLayerToolRoutingResult apply_texture_mapping_object_layer_tools(
    const std::vector<TextureMappingObjectLayerToolRoutingTarget> &body_regions,
    size_t                                                         num_physical) noexcept
{
    TextureMappingObjectLayerToolRoutingResult result;

    // Resolve consensus before looking at non-Texture targets. An object layer
    // without a Texture source is a strict no-op for ordinary and FullSpectrum.
    for (size_t index = 0; index < body_regions.size(); ++index) {
        const std::optional<int> &resolved =
            body_regions[index].texture_physical_tool_0based;
        if (!resolved)
            continue;
        if (*resolved < 0 || static_cast<size_t>(*resolved) >= num_physical) {
            result.state = TextureMappingObjectLayerToolRoutingState::InvalidPhysicalTool;
            result.problem_tool_0based = *resolved;
            result.problem_target_index = index;
            return result;
        }
        if (result.source_target_index == size_t(-1)) {
            result.physical_tool_0based = *resolved;
            result.source_target_index = index;
        } else if (*resolved != result.physical_tool_0based) {
            result.state = TextureMappingObjectLayerToolRoutingState::ConflictingPhysicalTools;
            result.problem_tool_0based = *resolved;
            result.problem_target_index = index;
            return result;
        }
    }
    if (result.source_target_index == size_t(-1))
        return result;

    // Validate the complete object-layer body before writing any metadata.
    // This prevents both partial routing and silent destruction of a
    // FullSpectrum path when Texture and FullSpectrum overlap one layer.
    for (size_t index = 0; index < body_regions.size(); ++index) {
        const TextureMappingObjectLayerToolRoutingTarget &target = body_regions[index];
        if (target.perimeters == nullptr || target.thin_fills == nullptr ||
            target.fills == nullptr) {
            result.state = TextureMappingObjectLayerToolRoutingState::InvalidTarget;
            result.problem_target_index = index;
            return result;
        }
        if (target.contains_full_spectrum_body) {
            result.state = TextureMappingObjectLayerToolRoutingState::ConflictingFullSpectrumBody;
            result.problem_target_index = index;
            return result;
        }
        if (!validate_texture_mapping_tool_recursive(
                *target.perimeters, result.physical_tool_0based, num_physical,
                index, result) ||
            !validate_texture_mapping_tool_recursive(
                *target.thin_fills, result.physical_tool_0based, num_physical,
                index, result) ||
            !validate_texture_mapping_tool_recursive(
                *target.fills, result.physical_tool_0based, num_physical,
                index, result))
            return result;
    }

    for (const TextureMappingObjectLayerToolRoutingTarget &target : body_regions) {
        apply_texture_mapping_tool_recursive(
            *target.perimeters, result.physical_tool_0based);
        apply_texture_mapping_tool_recursive(
            *target.thin_fills, result.physical_tool_0based);
        apply_texture_mapping_tool_recursive(
            *target.fills, result.physical_tool_0based);
    }
    result.state = TextureMappingObjectLayerToolRoutingState::Applied;
    return result;
}

bool apply_texture_mapping_object_layer_tool(
    ExtrusionEntityCollection &perimeters,
    ExtrusionEntityCollection &thin_fills,
    ExtrusionEntityCollection &fills,
    int                        physical_tool_0based,
    size_t                     num_physical) noexcept
{
    if (physical_tool_0based < 0 ||
        static_cast<size_t>(physical_tool_0based) >= num_physical)
        return false;

    apply_texture_mapping_tool_recursive(perimeters, physical_tool_0based);
    apply_texture_mapping_tool_recursive(thin_fills, physical_tool_0based);
    apply_texture_mapping_tool_recursive(fills, physical_tool_0based);
    return true;
}

std::vector<float> TextureMappingSidewallOptions::effective_component_surface_offsets_mm(
    size_t component_count) const
{
    if (component_surface_offsets_mm.size() == component_count)
        return component_surface_offsets_mm;
    return std::vector<float>(component_count, maximum_inset_mm);
}

std::vector<float> TextureMappingSidewallOptions::effective_component_angles_deg(
    size_t component_count) const
{
    if (component_angles_deg.size() == component_count)
        return component_angles_deg;
    std::vector<float> result(component_count, 0.f);
    for (size_t idx = 0; idx < component_count; ++idx)
        result[idx] = 360.f * float(idx) / float(std::max<size_t>(1, component_count));
    return result;
}

float TextureMappingSidewallOptions::component_strength_factor(size_t component_index) const noexcept
{
    if (component_index >= component_strength_pct.size() ||
        !std::isfinite(component_strength_pct[component_index]))
        return 1.f;
    return std::clamp(component_strength_pct[component_index] / 100.f, 0.f, 1.f);
}

float TextureMappingSidewallOptions::component_minimum_offset_factor(size_t component_index) const noexcept
{
    if (component_index >= component_minimum_offset_pct.size() ||
        !std::isfinite(component_minimum_offset_pct[component_index]))
        return 0.f;
    return std::clamp(component_minimum_offset_pct[component_index] / 100.f, 0.f, 1.f);
}

TextureMappingZoneValidation validate_texture_mapping_zone(TextureMappingZone &zone,
                                                            size_t              num_physical)
{
    TextureMappingZoneValidation result;
    result.diagnostics = zone.definition_diagnostics;
    bool has_error = zone.definition_state == TextureMappingDefinitionState::BrokenDefinition;

    std::unordered_set<unsigned int> seen;
    std::vector<unsigned int> unique_ids;
    std::vector<size_t> retained_component_indices;
    unique_ids.reserve(zone.component_ids.size());
    retained_component_indices.reserve(zone.component_ids.size());
    const size_t original_component_count = zone.component_ids.size();
    for (size_t component_idx = 0; component_idx < zone.component_ids.size(); ++component_idx) {
        const unsigned int physical_id_1based = zone.component_ids[component_idx];
        if (seen.insert(physical_id_1based).second) {
            unique_ids.emplace_back(physical_id_1based);
            retained_component_indices.emplace_back(component_idx);
        } else {
            result.repaired = true;
            result.diagnostics.emplace_back("warning: duplicate component ID " +
                                            std::to_string(physical_id_1based) + " removed");
        }
    }
    auto retain_component_values = [&](std::vector<float> &values) {
        if (values.empty() || values.size() != original_component_count ||
            retained_component_indices.size() == original_component_count)
            return;
        std::vector<float> retained;
        retained.reserve(retained_component_indices.size());
        for (size_t component_idx : retained_component_indices)
            retained.emplace_back(values[component_idx]);
        values = std::move(retained);
    };
    retain_component_values(zone.sidewall_options.component_surface_offsets_mm);
    retain_component_values(zone.sidewall_options.component_angles_deg);
    retain_component_values(zone.sidewall_options.component_strength_pct);
    retain_component_values(zone.sidewall_options.component_minimum_offset_pct);
    retain_component_values(zone.sidewall_options.component_transmission_distances_mm);
    zone.component_ids = std::move(unique_ids);

    if (zone.component_ids.empty() || zone.component_ids.size() > 4) {
        has_error = true;
        result.diagnostics.emplace_back("error: component_ids must contain 1 to 4 ordered unique IDs");
    }
    for (unsigned int physical_id_1based : zone.component_ids) {
        if (physical_id_1based == 0 || size_t(physical_id_1based) > num_physical) {
            has_error = true;
            result.diagnostics.emplace_back("error: component ID " +
                                            std::to_string(physical_id_1based) +
                                            " is outside the physical 1-based range");
        }
    }

    TextureMappingSidewallOptions &options = zone.sidewall_options;
    switch (options.modulation_mode) {
    case TextureMappingModulationMode::LineWidth:
    case TextureMappingModulationMode::PerimeterPathV2:
        break;
    default:
        has_error = true;
        result.diagnostics.emplace_back("error: modulation_mode is invalid");
        break;
    }
    switch (options.td_calibration_mode) {
    case TextureMappingTDCalibrationMode::None:
    case TextureMappingTDCalibrationMode::Absolute:
    case TextureMappingTDCalibrationMode::Neighbor:
        break;
    default:
        has_error = true;
        result.diagnostics.emplace_back("error: td_calibration_mode is invalid");
        break;
    }
    if (!options.component_transmission_distances_mm.empty() &&
        options.component_transmission_distances_mm.size() != zone.component_ids.size()) {
        has_error = true;
        result.diagnostics.emplace_back(
            "error: component_transmission_distances_mm must be empty or match component_ids length");
    }
    for (size_t idx = 0; idx < options.component_transmission_distances_mm.size(); ++idx) {
        if (!valid_transmission_distance_mm(options.component_transmission_distances_mm[idx])) {
            has_error = true;
            result.diagnostics.emplace_back(
                "error: component_transmission_distances_mm[" + std::to_string(idx) +
                "] must be 0 or between 0.01 and 50 mm");
        }
    }
    bool numeric_changed = false;
    options.sampling_resolution_mm = clamp_finite(
        options.sampling_resolution_mm,
        TextureMappingSidewallOptions::kMinSamplingResolutionMm,
        TextureMappingSidewallOptions::kMaxSamplingResolutionMm,
        TextureMappingSidewallOptions::kDefaultSamplingResolutionMm,
        numeric_changed);
    options.maximum_inset_mm = clamp_finite(
        options.maximum_inset_mm,
        TextureMappingSidewallOptions::kMinMaximumInsetMm,
        TextureMappingSidewallOptions::kMaxMaximumInsetMm,
        TextureMappingSidewallOptions::kDefaultMaximumInsetMm,
        numeric_changed);
    options.minimum_visibility_pct = clamp_finite(
        options.minimum_visibility_pct, 0.f, 100.f,
        TextureMappingSidewallOptions::kDefaultMinimumVisibilityPct, numeric_changed);
    options.filament_overhang_contrast_pct = clamp_finite(
        options.filament_overhang_contrast_pct, 25.f, 300.f,
        TextureMappingSidewallOptions::kDefaultFilamentOverhangContrastPct, numeric_changed);
    options.tone_gamma = clamp_finite(options.tone_gamma,
                                      TextureMappingSidewallOptions::kMinToneGamma,
                                      TextureMappingSidewallOptions::kMaxToneGamma,
                                      TextureMappingSidewallOptions::kDefaultToneGamma,
                                      numeric_changed);

    auto normalize_vector_size = [&](std::vector<float> &values, float fill, const char *name) {
        if (values.empty() || zone.component_ids.empty())
            return;
        if (values.size() != zone.component_ids.size()) {
            values.resize(zone.component_ids.size(), fill);
            result.repaired = true;
            result.diagnostics.emplace_back(std::string("warning: ") + name +
                                            " resized to component count");
        }
    };
    normalize_vector_size(options.component_surface_offsets_mm, options.maximum_inset_mm,
                          "component_surface_offsets_mm");
    normalize_vector_size(options.component_angles_deg, 0.f, "component_angles_deg");
    normalize_vector_size(options.component_strength_pct, 100.f, "component_strength_pct");
    normalize_vector_size(options.component_minimum_offset_pct, 0.f,
                          "component_minimum_offset_pct");

    for (float &value : options.component_surface_offsets_mm)
        value = clamp_finite(value, 0.f, options.maximum_inset_mm,
                             options.maximum_inset_mm, numeric_changed);
    for (float &value : options.component_angles_deg)
        value = normalized_angle(value, numeric_changed);
    for (float &value : options.component_strength_pct)
        value = clamp_finite(value, 0.f, 100.f, 100.f, numeric_changed);
    for (float &value : options.component_minimum_offset_pct)
        value = clamp_finite(value, 0.f, 100.f, 0.f, numeric_changed);
    if (numeric_changed) {
        result.repaired = true;
        result.diagnostics.emplace_back("warning: sidewall numeric values were clamped to safe ranges");
    }

    for (const std::string &diagnostic : result.diagnostics)
        has_error = has_error || is_error_diagnostic(diagnostic);
    result.executable = !has_error;
    zone.definition_state = result.executable ?
        TextureMappingDefinitionState::Ready : TextureMappingDefinitionState::BrokenDefinition;
    zone.definition_diagnostics = result.diagnostics;
    if (!result.executable)
        zone.enabled = false;
    return result;
}

TextureMappingManager::TextureMappingManager()
    : m_layout(checked_texture_mapping_layout({}, 0))
{
}

TextureMappingLoadResult TextureMappingManager::load_definitions(
    const std::string             &serialized,
    const TextureMappingIdContext &id_context)
{
    TextureMappingManager loaded;
    loaded.reset(id_context);

    if (serialized.empty()) {
        *this = std::move(loaded);
        return { TextureMappingDocumentState::Empty, {} };
    }

    auto install_protected = [&](TextureMappingDocumentState state, const std::string &diagnostic) {
        loaded.m_document_state = state;
        loaded.m_preserved_raw_definitions = serialized;
        loaded.m_diagnostics = { diagnostic };
        loaded.rebuild_layout(id_context);
        *this = std::move(loaded);
        return TextureMappingLoadResult { state, { diagnostic } };
    };

    Json root;
    try {
        root = Json::parse(serialized);
    } catch (const std::exception &exception) {
        return install_protected(TextureMappingDocumentState::ReadOnlyMalformed,
            std::string("texture_mapping_definitions JSON is malformed: ") + exception.what());
    }

    if (!root.is_object() || !root.contains("schema") || !root.contains("zones") ||
        !root["zones"].is_array())
        return install_protected(TextureMappingDocumentState::ReadOnlyMalformed,
            "texture_mapping_definitions must be a schema object containing a zones array");

    bool schema_is_one = false;
    if (root["schema"].is_number_unsigned())
        schema_is_one = root["schema"].get<uint64_t>() == uint64_t(kTextureMappingSchema);
    else if (root["schema"].is_number_integer())
        schema_is_one = root["schema"].get<int64_t>() == int64_t(kTextureMappingSchema);
    if (!schema_is_one)
        return install_protected(TextureMappingDocumentState::ReadOnlyUnsupportedSchema,
            "texture_mapping_definitions uses an unsupported schema; raw data is protected");

    std::string unknown_path;
    if (find_unknown_schema_key(root, unknown_path))
        return install_protected(TextureMappingDocumentState::ReadOnlyUnknownKeys,
            "unknown schema key " + unknown_path + "; raw data is protected");

    loaded.m_document_state = TextureMappingDocumentState::Ready;
    const Json &zone_entries = root["zones"];
    loaded.m_zones.reserve(zone_entries.size());
    for (size_t zone_idx = 0; zone_idx < zone_entries.size(); ++zone_idx) {
        const Json &entry = zone_entries[zone_idx];
        const std::string path = "$.zones[" + std::to_string(zone_idx) + "]";
        TextureMappingZone zone;
        if (!entry.is_object()) {
            append_zone_error(zone, path + " must be an object");
            validate_texture_mapping_zone(zone, id_context.num_physical);
            loaded.m_zones.emplace_back(std::move(zone));
            continue;
        }

        const auto uid = entry.find("uid");
        if (uid == entry.end()) {
            append_zone_warning(zone, path + ".uid missing; a new stable ID will be assigned");
        } else if (uid->is_number_unsigned()) {
            zone.stable_id = uid->get<uint64_t>();
        } else if (uid->is_number_integer()) {
            const int64_t value = uid->get<int64_t>();
            zone.stable_id = value > 0 ? uint64_t(value) : 0;
        } else {
            append_zone_warning(zone, path + ".uid invalid; a new stable ID will be assigned");
        }
        if (zone.stable_id == 0)
            append_zone_warning(zone, path + ".uid zero; a new stable ID will be assigned");

        const auto name = entry.find("name");
        if (name != entry.end()) {
            if (name->is_string())
                zone.name = name->get<std::string>();
            else
                append_zone_error(zone, path + ".name must be a string");
        }

        const auto enabled = entry.find("enabled");
        if (enabled != entry.end()) {
            if (enabled->is_boolean())
                zone.enabled = enabled->get<bool>();
            else
                append_zone_error(zone, path + ".enabled must be boolean");
        }

        const auto components = entry.find("components");
        if (components == entry.end() || !components->is_object()) {
            append_zone_error(zone, path + ".components must be an object");
        } else {
            const auto ids = components->find("component_ids");
            if (ids == components->end() || !ids->is_array()) {
                append_zone_error(zone, path + ".components.component_ids must be an array");
            } else {
                zone.component_ids.reserve(ids->size());
                for (size_t component_idx = 0; component_idx < ids->size(); ++component_idx) {
                    const Json &id = (*ids)[component_idx];
                    uint64_t value = 0;
                    bool valid_integer = false;
                    if (id.is_number_unsigned()) {
                        value = id.get<uint64_t>();
                        valid_integer = true;
                    } else if (id.is_number_integer()) {
                        const int64_t signed_value = id.get<int64_t>();
                        if (signed_value >= 0) {
                            value = uint64_t(signed_value);
                            valid_integer = true;
                        }
                    }
                    if (!valid_integer || value > std::numeric_limits<unsigned int>::max()) {
                        append_zone_error(zone, path + ".components.component_ids contains an invalid ID");
                        continue;
                    }
                    zone.component_ids.emplace_back(static_cast<unsigned int>(value));
                }
            }
        }

        parse_solver_options(entry, zone, path);
        const auto mapping = entry.find("mapping_options");
        if (mapping != entry.end() && !mapping->is_object())
            append_zone_error(zone, path + ".mapping_options must be an object");
        parse_sidewall_options(entry, zone, path);
        const auto contoning = entry.find("contoning_options");
        if (contoning != entry.end() && !contoning->is_object())
            append_zone_error(zone, path + ".contoning_options must be an object");

        // A project may be opened with fewer physical slots than its saved
        // palette. Retain the existing components and their calibration in
        // order; absent slots are no longer choices in the current project.
        if (zone.definition_executable() && !zone.component_ids.empty() &&
            zone.component_ids.size() <= 4 && id_context.num_physical > 0 &&
            (zone.sidewall_options.component_transmission_distances_mm.empty() ||
             zone.sidewall_options.component_transmission_distances_mm.size() == zone.component_ids.size())) {
            const size_t old_count = zone.component_ids.size();
            std::vector<size_t> retained_indices;
            std::vector<unsigned int> retained_ids;
            for (size_t idx = 0; idx < old_count; ++idx) {
                const unsigned int id = zone.component_ids[idx];
                // Zero remains an invalid ID, rather than a missing slot.
                if (id == 0 || size_t(id) <= id_context.num_physical) {
                    retained_indices.emplace_back(idx);
                    retained_ids.emplace_back(id);
                }
            }
            if (retained_ids.size() != old_count) {
                auto retain_values = [&](std::vector<float> &values, float default_value) {
                    if (values.empty())
                        return;
                    values.resize(old_count, default_value);
                    std::vector<float> retained;
                    for (size_t idx : retained_indices)
                        retained.emplace_back(values[idx]);
                    if (retained.empty())
                        retained.emplace_back(default_value);
                    values = std::move(retained);
                };
                auto &options = zone.sidewall_options;
                retain_values(options.component_surface_offsets_mm, options.maximum_inset_mm);
                retain_values(options.component_angles_deg, 0.f);
                retain_values(options.component_strength_pct, 100.f);
                retain_values(options.component_minimum_offset_pct, 0.f);
                retain_values(options.component_transmission_distances_mm, 0.f);
                if (retained_ids.empty())
                    retained_ids.emplace_back(1u);
                zone.component_ids = std::move(retained_ids);
            }
        }
        const TextureMappingZoneValidation validation =
            validate_texture_mapping_zone(zone, id_context.num_physical);
        for (const std::string &diagnostic : validation.diagnostics)
            loaded.m_diagnostics.emplace_back(path + ": " + diagnostic);
        loaded.m_zones.emplace_back(std::move(zone));
    }

    loaded.normalize_stable_ids(loaded.m_diagnostics);
    loaded.rebuild_layout(id_context);
    if (!loaded.m_layout.executable())
        loaded.m_diagnostics.emplace_back(loaded.m_layout.diagnostic);

    TextureMappingLoadResult result;
    result.state = TextureMappingDocumentState::Ready;
    result.diagnostics = loaded.m_diagnostics;
    *this = std::move(loaded);
    return result;
}

std::string TextureMappingManager::serialize_definitions() const
{
    if (read_only_protected())
        return m_preserved_raw_definitions;
    if (m_zones.empty())
        return {};

    Json root = Json::object();
    root["schema"] = kTextureMappingSchema;
    root["zones"] = Json::array();
    for (const TextureMappingZone &zone : m_zones)
        root["zones"].push_back(zone_to_json(zone));
    return root.dump();
}

std::optional<std::vector<uint64_t>> texture_mapping_used_zone_ids(
    const PrintObject &object, const TextureMappingManager &manager)
{
    if (manager.read_only_protected() || !manager.executable_layout() ||
        object.model_object() == nullptr || object.shared_regions() == nullptr)
        return std::nullopt;
    std::vector<uint64_t> stable_ids;
    const ModelObject &model_object = *object.model_object();
    if (const ConfigOption *binding = model_object.config.option(kTextureMappingObjectBindingKey)) {
        const auto *binding_string = dynamic_cast<const ConfigOptionString *>(binding);
        if (binding_string == nullptr)
            return std::nullopt;
        if (!binding_string->value.empty()) {
            const auto stable_id = texture_mapping_object_binding_stable_id(model_object.config);
            if (!stable_id)
                return std::nullopt;
            if (has_texture_mapping_projection(model_object))
                stable_ids.push_back(*stable_id);
        }
    }
    for (const PrintRegion &region : object.all_regions()) {
        const PrintRegionConfig &config = region.config();
        const std::array<int, 3> runtime_ids {
            config.wall_filament.value,
            config.sparse_infill_filament.value,
            config.solid_infill_filament.value
        };
        for (int runtime_id : runtime_ids) {
            if (runtime_id < 0)
                return std::nullopt;
            if (runtime_id == 0)
                continue;
            if (const TextureMappingZone *zone = manager.zone_from_runtime_id(unsigned(runtime_id)))
                stable_ids.push_back(zone->stable_id);
            else {
                const size_t id = size_t(runtime_id);
                const TextureMappingIdContext &context = manager.layout().id_context;
                if (id > context.num_physical && id - context.num_physical > context.mixed_virtual_count)
                    return std::nullopt;
            }
        }
    }
    std::sort(stable_ids.begin(), stable_ids.end());
    stable_ids.erase(std::unique(stable_ids.begin(), stable_ids.end()), stable_ids.end());
    return stable_ids;
}

std::optional<std::string> TextureMappingManager::slicing_dependency_signature(
    const std::vector<uint64_t> &used_zone_stable_ids) const
{
    if (read_only_protected() || !m_layout.executable() ||
        !m_layout.total_runtime_channels || m_layout.texture_zone_count != m_zones.size())
        return std::nullopt;
    const TextureMappingLayout expected = checked_texture_mapping_layout(m_layout.id_context, m_zones.size());
    if (!expected.executable() || expected.total_runtime_channels != m_layout.total_runtime_channels)
        return std::nullopt;

    Json root = Json::object();
    root["schema"] = kTextureMappingSchema;
    root["document_state"] = uint8_t(m_document_state);
    Json runtime_namespace = Json::object();
    runtime_namespace["state"] = uint8_t(m_layout.state);
    runtime_namespace["num_physical"] = m_layout.id_context.num_physical;
    runtime_namespace["mixed_virtual_count"] = m_layout.id_context.mixed_virtual_count;
    runtime_namespace["texture_zone_count"] = m_layout.texture_zone_count;
    runtime_namespace["total_runtime_channels"] = *m_layout.total_runtime_channels;
    runtime_namespace["zones"] = Json::array();
    std::unordered_set<uint64_t> stable_ids;
    for (size_t index = 0; index < m_zones.size(); ++index) {
        const TextureMappingZone &zone = m_zones[index];
        const auto runtime_id = m_layout.zone_id_for_index(index);
        if (zone.stable_id == 0 || !stable_ids.insert(zone.stable_id).second ||
            !runtime_id || zone.zone_id_1based != runtime_id)
            return std::nullopt;
        Json identity = Json::object();
        identity["uid"] = zone.stable_id;
        identity["runtime_id"] = *runtime_id;
        runtime_namespace["zones"].push_back(std::move(identity));
    }
    root["runtime_namespace"] = std::move(runtime_namespace);

    std::vector<uint64_t> used = used_zone_stable_ids;
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    root["zones"] = Json::array();
    for (uint64_t stable_id : used) {
        const TextureMappingZone *zone = zone_from_stable_id(stable_id);
        if (zone == nullptr || !zone->ready_for_assignment())
            return std::nullopt;
        root["zones"].push_back(zone_to_json(*zone));
    }
    return root.dump();
}

void TextureMappingManager::reset(const TextureMappingIdContext &id_context)
{
    m_zones.clear();
    m_next_stable_id = 1;
    m_document_state = TextureMappingDocumentState::Empty;
    m_preserved_raw_definitions.clear();
    m_diagnostics.clear();
    m_layout = checked_texture_mapping_layout(id_context, 0);
}

bool TextureMappingManager::rebuild_layout(const TextureMappingIdContext &id_context)
{
    clear_runtime_ids();
    m_layout = checked_texture_mapping_layout(id_context, m_zones.size());
    if (read_only_protected()) {
        m_layout.state = TextureMappingLayoutState::DocumentProtected;
        m_layout.diagnostic = "texture mapping definitions are read-only protected";
        return false;
    }
    if (!m_layout.executable())
        return false;

    for (size_t idx = 0; idx < m_zones.size(); ++idx) {
        const std::optional<unsigned int> zone_id_1based = m_layout.zone_id_for_index(idx);
        if (!zone_id_1based) {
            clear_runtime_ids();
            m_layout.state = TextureMappingLayoutState::ArithmeticOverflow;
            m_layout.total_runtime_channels = std::nullopt;
            m_layout.diagnostic = "checked runtime zone ID publication failed";
            return false;
        }
        m_zones[idx].zone_id_1based = zone_id_1based;
    }
    return true;
}

bool TextureMappingManager::remap_deleted_physical_filament(
    unsigned int                  deleted_physical_id_1based,
    int                           replacement_filament_index,
    const TextureMappingIdContext &new_id_context)
{
    if (read_only_protected())
        return false;

    const size_t old_num_physical = new_id_context.num_physical + 1;
    if (deleted_physical_id_1based == 0 ||
        size_t(deleted_physical_id_1based) > old_num_physical) {
        m_diagnostics.emplace_back(
            "texture component remap rejected an invalid deleted physical filament ID");
        return false;
    }

    unsigned int replacement_physical_id_1based = 0;
    if (replacement_filament_index >= 0 &&
        size_t(replacement_filament_index) < old_num_physical) {
        const unsigned int old_replacement_id =
            unsigned(replacement_filament_index) + 1;
        if (old_replacement_id != deleted_physical_id_1based) {
            replacement_physical_id_1based =
                old_replacement_id > deleted_physical_id_1based ?
                    old_replacement_id - 1 : old_replacement_id;
        }
    }

    m_diagnostics.clear();
    m_preserved_raw_definitions.clear();
    m_document_state = m_zones.empty() ? TextureMappingDocumentState::Empty :
                                         TextureMappingDocumentState::Ready;

    for (TextureMappingZone &zone : m_zones) {
        const bool was_enabled = zone.enabled;
        const std::vector<unsigned int> old_component_ids = zone.component_ids;
        std::vector<unsigned int> remapped_ids;
        std::vector<unsigned int> transformed_ids;
        transformed_ids.reserve(old_component_ids.size());
        remapped_ids.reserve(old_component_ids.size());
        for (unsigned int component_id : old_component_ids) {
            const unsigned int transformed = component_id == deleted_physical_id_1based ?
                replacement_physical_id_1based :
                (component_id > deleted_physical_id_1based ? component_id - 1 : component_id);
            transformed_ids.emplace_back(transformed);
            if (transformed != 0 &&
                std::find(remapped_ids.begin(), remapped_ids.end(), transformed) == remapped_ids.end())
                remapped_ids.emplace_back(transformed);
        }
        if (remapped_ids.empty() && new_id_context.num_physical > 0)
            remapped_ids.emplace_back(1u);

        auto remap_component_values = [&](std::vector<float> &values, float default_value) {
            if (values.empty() || values.size() != old_component_ids.size())
                return;
            std::vector<float> remapped;
            remapped.reserve(remapped_ids.size());
            for (unsigned int remapped_id : remapped_ids) {
                size_t source_idx = old_component_ids.size();
                for (size_t idx = 0; idx < old_component_ids.size(); ++idx) {
                    if (transformed_ids[idx] == remapped_id &&
                        old_component_ids[idx] != deleted_physical_id_1based) {
                        source_idx = idx;
                        break;
                    }
                }
                remapped.emplace_back(source_idx < values.size() ? values[source_idx] : default_value);
            }
            values = std::move(remapped);
        };
        TextureMappingSidewallOptions &options = zone.sidewall_options;
        remap_component_values(options.component_surface_offsets_mm, options.maximum_inset_mm);
        remap_component_values(options.component_angles_deg, 0.f);
        remap_component_values(options.component_strength_pct, 100.f);
        remap_component_values(options.component_minimum_offset_pct, 0.f);
        remap_component_values(options.component_transmission_distances_mm, 0.f);
        zone.component_ids = std::move(remapped_ids);

        // Revalidate from the canonical in-memory representation. Diagnostics
        // from the old physical namespace must not make an otherwise repaired
        // definition permanently broken.
        zone.definition_state = TextureMappingDefinitionState::Ready;
        zone.definition_diagnostics.clear();
        const TextureMappingZoneValidation validation =
            validate_texture_mapping_zone(zone, new_id_context.num_physical);
        if (validation.executable)
            zone.enabled = was_enabled;
        for (const std::string &diagnostic : validation.diagnostics) {
            m_diagnostics.emplace_back("texture zone uid " +
                std::to_string(zone.stable_id) + ": " + diagnostic);
        }
    }

    return rebuild_layout(new_id_context);
}

bool TextureMappingManager::try_replace_zones(std::vector<TextureMappingZone> zones,
                                              const TextureMappingIdContext  &id_context,
                                              std::string                    *error)
{
    if (read_only_protected()) {
        if (error)
            *error = "definitions are read-only protected; explicitly reset before editing";
        return false;
    }

    TextureMappingManager candidate;
    candidate.m_document_state = zones.empty() ?
        TextureMappingDocumentState::Empty : TextureMappingDocumentState::Ready;
    candidate.m_zones = std::move(zones);
    candidate.normalize_stable_ids(candidate.m_diagnostics);
    for (TextureMappingZone &zone : candidate.m_zones) {
        // A replacement is an explicit user edit of the canonical fields. Old
        // load/validation diagnostics describe the superseded representation
        // and must not make a repaired stable slot permanently uneditable.
        zone.definition_state = TextureMappingDefinitionState::Ready;
        zone.definition_diagnostics.clear();
        const TextureMappingZoneValidation validation =
            validate_texture_mapping_zone(zone, id_context.num_physical);
        if (!validation.executable) {
            if (error)
                *error = "candidate contains a broken texture mapping definition";
            return false;
        }
    }

    candidate.rebuild_layout(id_context);
    if (!candidate.m_layout.executable()) {
        const bool repairs_existing_overflow =
            !m_layout.executable() &&
            m_layout.state == TextureMappingLayoutState::ChannelLimitExceeded &&
            candidate.m_layout.state == TextureMappingLayoutState::ChannelLimitExceeded &&
            candidate.m_zones.size() < m_zones.size();
        if (!repairs_existing_overflow) {
            if (error)
                *error = candidate.m_layout.diagnostic;
            return false;
        }
    }

    *this = std::move(candidate);
    return true;
}

const TextureMappingZone *TextureMappingManager::zone_from_stable_id(uint64_t stable_id) const noexcept
{
    if (stable_id == 0)
        return nullptr;
    const auto found = std::find_if(m_zones.begin(), m_zones.end(),
        [stable_id](const TextureMappingZone &zone) { return zone.stable_id == stable_id; });
    return found == m_zones.end() ? nullptr : &*found;
}

const TextureMappingZone *TextureMappingManager::zone_from_runtime_id(
    unsigned int runtime_id_1based) const noexcept
{
    if (!m_layout.executable() || m_zones.empty())
        return nullptr;
    const auto first = m_layout.zone_id_for_index(0);
    const auto last = m_layout.zone_id_for_index(m_zones.size() - 1);
    if (!first || !last || runtime_id_1based < *first || runtime_id_1based > *last)
        return nullptr;
    const size_t index = size_t(runtime_id_1based - *first);
    return index < m_zones.size() ? &m_zones[index] : nullptr;
}

std::optional<unsigned int> TextureMappingManager::runtime_id_for_stable_id(
    uint64_t stable_id) const noexcept
{
    const TextureMappingZone *zone = zone_from_stable_id(stable_id);
    return zone == nullptr ? std::nullopt : zone->zone_id_1based;
}

std::optional<unsigned int> TextureMappingManager::resolve_zone_component(
    unsigned int runtime_id_1based,
    int          layer_index) const noexcept
{
    const TextureMappingZone *zone = zone_from_runtime_id(runtime_id_1based);
    if (zone == nullptr || !zone->ready_for_assignment() ||
        zone->component_ids.empty() || zone->component_ids.size() > 4)
        return std::nullopt;

    for (unsigned int physical_id_1based : zone->component_ids) {
        if (physical_id_1based == 0 ||
            size_t(physical_id_1based) > m_layout.id_context.num_physical)
            return std::nullopt;
    }

    const int64_t count = int64_t(zone->component_ids.size());
    int64_t index = int64_t(layer_index) % count;
    if (index < 0)
        index += count;
    return zone->component_ids[size_t(index)];
}

uint64_t TextureMappingManager::allocate_stable_id()
{
    std::unordered_set<uint64_t> used;
    used.reserve(m_zones.size());
    for (const TextureMappingZone &zone : m_zones)
        if (zone.stable_id != 0)
            used.insert(zone.stable_id);

    uint64_t candidate = m_next_stable_id == 0 ? 1 : m_next_stable_id;
    const uint64_t start = candidate;
    do {
        if (used.find(candidate) == used.end()) {
            m_next_stable_id = candidate == std::numeric_limits<uint64_t>::max() ? 1 : candidate + 1;
            return candidate;
        }
        candidate = candidate == std::numeric_limits<uint64_t>::max() ? 1 : candidate + 1;
    } while (candidate != start);
    return 0;
}

void TextureMappingManager::normalize_stable_ids(std::vector<std::string> &diagnostics)
{
    std::unordered_set<uint64_t> seen;
    seen.reserve(m_zones.size());
    uint64_t maximum = 0;
    for (TextureMappingZone &zone : m_zones) {
        if (zone.stable_id == 0 || !seen.insert(zone.stable_id).second) {
            if (zone.stable_id == 0)
                diagnostics.emplace_back("warning: zero stable ID repaired");
            else
                diagnostics.emplace_back("warning: duplicate stable ID " +
                                         std::to_string(zone.stable_id) + " repaired");
            zone.stable_id = 0;
            continue;
        }
        maximum = std::max(maximum, zone.stable_id);
    }

    m_next_stable_id = maximum == std::numeric_limits<uint64_t>::max() ? 1 : maximum + 1;
    for (TextureMappingZone &zone : m_zones) {
        if (zone.stable_id != 0)
            continue;
        zone.stable_id = allocate_stable_id();
        if (zone.stable_id == 0) {
            zone.definition_state = TextureMappingDefinitionState::BrokenDefinition;
            zone.enabled = false;
            zone.definition_diagnostics.emplace_back("error: stable ID space exhausted");
            diagnostics.emplace_back("error: stable ID space exhausted");
        }
    }
}

void TextureMappingManager::clear_runtime_ids() noexcept
{
    for (TextureMappingZone &zone : m_zones)
        zone.zone_id_1based.reset();
}

std::vector<ModelVolume *> collect_removed_texture_mapping_projections(
    Model &model, const TextureMappingManager &old_manager,
    const TextureMappingManager &new_manager)
{
    std::vector<ModelVolume *> volumes;
    if (old_manager.read_only_protected() || new_manager.read_only_protected() ||
        !old_manager.executable_layout() || !new_manager.executable_layout())
        return volumes;

    std::unordered_set<uint64_t> removed_stable_ids;
    std::unordered_set<unsigned int> removed_runtime_ids;
    for (const TextureMappingZone &zone : old_manager.zones()) {
        if (new_manager.zone_from_stable_id(zone.stable_id) != nullptr)
            continue;
        removed_stable_ids.insert(zone.stable_id);
        if (zone.zone_id_1based)
            removed_runtime_ids.insert(*zone.zone_id_1based);
    }
    if (removed_stable_ids.empty())
        return volumes;

    for (ModelObject *object : model.objects) {
        if (object == nullptr)
            continue;
        const std::optional<uint64_t> binding =
            texture_mapping_object_binding_stable_id(object->config);
        const bool stable_binding_removed =
            binding && removed_stable_ids.count(*binding) != 0;
        const ConfigOption *object_wall = object->config.option("wall_filament");
        const int inherited_wall = object_wall != nullptr ? object_wall->getInt() : 0;
        for (ModelVolume *volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            const ImageTextureData *texture = volume->surface_color_data.image_texture();
            if (texture == nullptr || texture->uv_map_generator_version <= 0)
                continue;
            const ConfigOption *volume_wall = volume->config.option("wall_filament");
            const int explicit_wall = volume_wall != nullptr ? volume_wall->getInt() : 0;
            const int effective_wall = explicit_wall != 0 ? explicit_wall : inherited_wall;
            if (stable_binding_removed ||
                (effective_wall > 0 &&
                 removed_runtime_ids.count(
                     static_cast<unsigned int>(effective_wall)) != 0))
                volumes.emplace_back(volume);
        }
    }
    return volumes;
}

size_t clear_removed_texture_mapping_object_bindings(
    Model &model, const TextureMappingManager &new_manager)
{
    size_t cleared = 0;
    for (ModelObject *object : model.objects) {
        if (object == nullptr)
            continue;
        const std::optional<uint64_t> binding =
            texture_mapping_object_binding_stable_id(object->config);
        if (binding &&
            new_manager.zone_from_stable_id(*binding) == nullptr) {
            object->config.erase(kTextureMappingObjectBindingKey);
            ++cleared;
        }
    }
    return cleared;
}

size_t clear_texture_mapping_projected_images(const std::vector<ModelVolume *> &volumes)
{
    size_t cleared = 0;
    for (ModelVolume *volume : volumes) {
        if (volume == nullptr || !volume->is_model_part())
            continue;
        const ImageTextureData *texture = volume->surface_color_data.image_texture();
        if (texture != nullptr && texture->uv_map_generator_version > 0) {
            volume->surface_color_data.clear();
            ++cleared;
        }
    }
    return cleared;
}

TextureMappingProcessParameters texture_mapping_process_parameters(
    const ConfigOptionResolver &process, TextureMappingModulationMode mode,
    const ConfigOptionResolver *object_overrides)
{
    const auto *maximum = process.option<ConfigOptionFloat>("texture_mapping_max_outer_wall_width");
    const auto *minimum = process.option<ConfigOptionFloat>("texture_mapping_min_outer_wall_width");
    const auto *strength = process.option<ConfigOptionPercent>("texture_mapping_global_strength");
    const bool perimeter_path = mode == TextureMappingModulationMode::PerimeterPathV2;
    TextureMappingProcessParameters result {
        perimeter_path ? 0.8 : (maximum != nullptr ? maximum->value : 0.8),
        minimum != nullptr ? minimum->value : 0.32,
        perimeter_path ? 90.0 : (strength != nullptr ? strength->value : 90.0)
    };
    if (object_overrides != nullptr) {
        if (const auto *option = object_overrides->option<ConfigOptionFloat>("texture_mapping_max_outer_wall_width"))
            result.maximum_outer_width_mm = option->value;
        if (const auto *option = object_overrides->option<ConfigOptionFloat>("texture_mapping_min_outer_wall_width"))
            result.minimum_outer_width_mm = option->value;
        if (const auto *option = object_overrides->option<ConfigOptionPercent>("texture_mapping_global_strength"))
            result.strength_percent = option->value;
    }
    return result;
}

} // namespace Slic3r
