#include "TextureMappingOffset.hpp"

#include "ClipperUtils.hpp"
#include "Line.hpp"
#include "Exception.hpp"
#include "PrintBase.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace Slic3r {
namespace {

constexpr double kMinimumSimplifyToleranceMm = 0.006;
constexpr double kMeaningfulInsetMm = 0.002;
constexpr double kGeometryEpsilonMm = 0.0001;
constexpr double kMinimumRemainingAreaRatio = 0.10;
constexpr double kMaximumRemainingAreaRatio = 1.002;
constexpr size_t kMaximumSamplesPerExPolygon = 1000000;
constexpr size_t kMaximumVisibilityCacheEntries = 65536;
constexpr int    kSafeInsetBinarySearchSteps = 10;
constexpr double kPerimeterPathV2MiterLimit = 2.0;

void check_cancellation(const TextureMappingOffsetContext &context, size_t iteration = 0)
{
    if ((iteration & size_t(0x3f)) == 0 && context.throw_if_canceled)
        context.throw_if_canceled();
}

float clamp01(float value) noexcept
{
    return std::clamp(value, 0.f, 1.f);
}

bool finite_rgb(const SolverColorRGB &rgb) noexcept
{
    return std::isfinite(rgb[0]) && std::isfinite(rgb[1]) && std::isfinite(rgb[2]);
}

bool finite_vec2(const Vec2d &value) noexcept
{
    return std::isfinite(value.x()) && std::isfinite(value.y());
}

bool finite_vec3(const Vec3d &value) noexcept
{
    return std::isfinite(value.x()) && std::isfinite(value.y()) && std::isfinite(value.z());
}

bool component_is_black(const SolverColorRGB &color) noexcept
{
    const float maximum = std::max({ color[0], color[1], color[2] });
    const float luminance = 0.2126f * color[0] + 0.7152f * color[1] + 0.0722f * color[2];
    return maximum <= 0.18f && luminance <= 0.12f;
}

float transmission_distance_opacity(float td_mm, float path_extension_mm) noexcept
{
    constexpr float surface_scatter = 0.50f;
    constexpr float surface_depth_mm = 0.32f;
    const float path_mm = std::max(0.f, surface_depth_mm + std::max(0.f, path_extension_mm));
    const float opacity = surface_scatter +
        (1.f - surface_scatter) * (1.f - std::exp(-path_mm / td_mm));
    return std::clamp(opacity, 1e-4f, 1.f);
}

float transmission_distance_width_factor(const TextureMappingOffsetContext &context) noexcept
{
    const TextureMappingSidewallOptions &options = context.sidewall_options;
    if (options.td_calibration_mode == TextureMappingTDCalibrationMode::None ||
        options.component_transmission_distances_mm.empty())
        return 1.f;

    const auto td_for = [&options](size_t index) {
        return index < options.component_transmission_distances_mm.size() ?
            options.component_transmission_distances_mm[index] : 0.f;
    };
    const auto reference_td = [&context](size_t index) {
        return component_is_black(context.component_colors[index]) ? 0.1f : 3.f;
    };

    const bool neighbor_mode = options.td_calibration_mode == TextureMappingTDCalibrationMode::Neighbor;
    const float path_extension_mm = neighbor_mode ? 0.16f : 0.12f;
    float factor = 1.f;
    const float active_td_mm = td_for(context.active_component_index);
    if (active_td_mm > 0.f) {
        const float reference_td_mm = reference_td(context.active_component_index);
        const float actual_opacity = transmission_distance_opacity(active_td_mm, path_extension_mm);
        const float reference_opacity = transmission_distance_opacity(reference_td_mm, path_extension_mm);
        const float own_power = neighbor_mode ? 0.25f : 0.35f;
        factor = std::pow(reference_opacity / std::max(actual_opacity, 1e-4f), own_power);
    }

    if (neighbor_mode && context.previous_component_index) {
        const size_t previous = *context.previous_component_index;
        const float previous_td_mm = td_for(previous);
        if (previous_td_mm > 0.f) {
            const float reference_td_mm = reference_td(previous);
            const float actual_opacity = transmission_distance_opacity(previous_td_mm, path_extension_mm);
            const float reference_opacity = transmission_distance_opacity(reference_td_mm, path_extension_mm);
            factor *= std::pow(actual_opacity / std::max(reference_opacity, 1e-4f), 0.20f);
        }
    }
    return std::clamp(factor, 0.25f, 2.f);
}

const char *sample_error_name(TextureMappingSampleError error) noexcept
{
    switch (error) {
    case TextureMappingSampleError::None:                   return "unspecified sampling error";
    case TextureMappingSampleError::SamplerNotReady:        return "surface sampler is not ready";
    case TextureMappingSampleError::InvalidQuery:           return "invalid or non-finite sample query";
    case TextureMappingSampleError::MissingRequiredSurface: return "required surface segment was not found";
    case TextureMappingSampleError::AmbiguousSurface:       return "multiple surface sources matched ambiguously";
    case TextureMappingSampleError::InvalidSource:          return "surface color source is invalid";
    case TextureMappingSampleError::UnsupportedSource:      return "surface color source is unsupported";
    case TextureMappingSampleError::TriangleOutOfRange:     return "surface triangle index is out of range";
    case TextureMappingSampleError::InvalidUv:              return "surface UV data is invalid";
    case TextureMappingSampleError::NonFiniteColor:         return "sampled color is non-finite or out of range";
    case TextureMappingSampleError::MissingBackground:      return "partially transparent color has no background policy";
    case TextureMappingSampleError::SolverFailed:           return "color solver produced no finite routable result";
    case TextureMappingSampleError::ResourceLimitExceeded:  return "surface sampling resource limit was exceeded";
    case TextureMappingSampleError::CallbackFailure:        return "surface sampler callback failed";
    }
    return "unknown sampling error";
}

const char *execution_mode_name(TextureMappingSidewallExecutionMode mode) noexcept
{
    switch (mode) {
    case TextureMappingSidewallExecutionMode::LineWidth:                return "line_width";
    case TextureMappingSidewallExecutionMode::PerimeterPathV2:          return "perimeter_path_v2";
    case TextureMappingSidewallExecutionMode::LegacyPerimeterPathReserved: return "legacy_reserved";
    }
    return "invalid";
}

[[noreturn]] void throw_sampling_error(const TextureMappingOffsetContext &context,
                                       const TextureMappingSurfaceSample &sample,
                                       TextureMappingSampleError          error)
{
    const double tolerance_mm = std::max({ 1e-5,
        double(context.sidewall_options.sampling_resolution_mm) * 0.5,
        context.base_outer_width_mm * 0.5 });
    std::ostringstream message;
    message << "Texture Mapping sampling failed"
            << ": mode=" << execution_mode_name(context.mode)
            << ", stage=surface-color sampling"
            << ", layer=" << sample.layer_index
            << ", boundary=" << sample.boundary_index
            << ", sample=" << sample.sample_index
            << ", xy_mm=(" << sample.local_position_mm.x() << ',' << sample.local_position_mm.y() << ')'
            << ", tolerance_mm=" << tolerance_mm
            << ", cause=" << sample_error_name(error) << '.';
    throw SlicingError(message.str());
}

[[noreturn]] void throw_v2_pre_sampling_geometry_error(
    const TextureMappingOffsetContext &context,
    const char                         *stage,
    const std::string                  &cause)
{
    std::ostringstream message;
    message << "Texture Mapping geometry preparation failed"
            << ": mode=" << execution_mode_name(context.mode)
            << ", stage=" << stage
            << ", layer=" << context.layer_index
            << ", boundary=N/A, sample=N/A, xy_mm=N/A, tolerance_mm=N/A"
            << ", cause=" << cause << '.';
    throw SlicingError(message.str());
}

bool checked_round_coord(double value, coord_t &out) noexcept
{
    if (!std::isfinite(value))
        return false;
    const long double rounded = std::round(static_cast<long double>(value));
    const long double minimum = static_cast<long double>(std::numeric_limits<coord_t>::lowest());
    const long double maximum = static_cast<long double>(std::numeric_limits<coord_t>::max());
    if (rounded < minimum || rounded > maximum)
        return false;
    out = static_cast<coord_t>(rounded);
    return true;
}

bool checked_point(double x, double y, Point &out) noexcept
{
    coord_t checked_x = 0;
    coord_t checked_y = 0;
    if (!checked_round_coord(x, checked_x) || !checked_round_coord(y, checked_y))
        return false;
    out = Point(checked_x, checked_y);
    return true;
}

bool checked_add_i64(int64_t lhs, int64_t rhs, int64_t &out) noexcept
{
    if ((rhs > 0 && lhs > std::numeric_limits<int64_t>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<int64_t>::lowest() - rhs))
        return false;
    out = lhs + rhs;
    return true;
}

bool checked_floor_i64(double value, int64_t &out) noexcept
{
    if (!std::isfinite(value))
        return false;
    const long double floored = std::floor(static_cast<long double>(value));
    if (floored < static_cast<long double>(std::numeric_limits<int64_t>::lowest()) ||
        floored > static_cast<long double>(std::numeric_limits<int64_t>::max()))
        return false;
    out = static_cast<int64_t>(floored);
    return true;
}

bool expolygon_contains_with_integer_rounding(const ExPolygon &source, const Point &point)
{
    if (source.contains(point, true))
        return true;

    // Boolean intersections and boundary samples use integer coordinates. A
    // rounded point may land just outside an oblique edge by one integer unit.
    constexpr double maximum_rounding_distance_squared_scaled = 1.0;
    const auto near_source_ring = [&point, maximum_rounding_distance_squared_scaled](const Polygon &ring) {
        if (ring.points.size() < 3)
            return false;
        for (size_t index = 0; index < ring.points.size(); ++index) {
            const Point &a = ring.points[index];
            const Point &b = ring.points[(index + 1) % ring.points.size()];
            if (a == b)
                continue;
            const double distance_squared = Line::distance_to_squared(point, a, b);
            if (std::isfinite(distance_squared) && distance_squared >= 0.0 &&
                distance_squared <= maximum_rounding_distance_squared_scaled)
                return true;
        }
        return false;
    };
    if (near_source_ring(source.contour))
        return true;
    return std::any_of(source.holes.begin(), source.holes.end(), near_source_ring);
}

bool expolygons_contain_point(const ExPolygons &expolygons, const Point &point)
{
    return std::any_of(expolygons.begin(), expolygons.end(), [&point](const ExPolygon &expolygon) {
        return expolygon.contains(point, true);
    });
}

bool point_in_optional_mask(const ExPolygons *mask, const Point &point)
{
    return mask != nullptr && !mask->empty() && expolygons_contain_point(*mask, point);
}

bool valid_optional_mask(const ExPolygons *mask)
{
    if (mask == nullptr)
        return true;
    return std::all_of(mask->begin(), mask->end(), [](const ExPolygon &expolygon) {
        return !expolygon.empty() && expolygon.is_valid() &&
               std::isfinite(expolygon.area()) && expolygon.area() > 0.0;
    });
}

bool valid_protection(const TextureMappingProtection &protection)
{
    return std::isfinite(protection.top_visible_wall_centerline_offset_mm) &&
           protection.top_visible_wall_centerline_offset_mm >= 0.0 &&
           std::isfinite(protection.small_perimeter_threshold_mm) &&
           protection.small_perimeter_threshold_mm >= 0.0 &&
           valid_optional_mask(protection.seam_mask) &&
           valid_optional_mask(protection.small_perimeter_mask) &&
           valid_optional_mask(protection.top_visible_wall_mask);
}

struct RgbKey {
    std::array<uint32_t, 3> bits { { 0, 0, 0 } };

    bool operator==(const RgbKey &rhs) const noexcept { return bits == rhs.bits; }
};

struct RgbKeyHash {
    size_t operator()(const RgbKey &key) const noexcept
    {
        size_t value = size_t(key.bits[0]);
        value ^= size_t(key.bits[1]) + size_t(0x9e3779b9u) + (value << 6) + (value >> 2);
        value ^= size_t(key.bits[2]) + size_t(0x9e3779b9u) + (value << 6) + (value >> 2);
        return value;
    }
};

RgbKey rgb_key(const SolverColorRGB &rgb) noexcept
{
    RgbKey key;
    static_assert(sizeof(float) == sizeof(uint32_t), "float cache key requires 32-bit float");
    for (size_t idx = 0; idx < rgb.size(); ++idx) {
        float value = rgb[idx] == 0.f ? 0.f : rgb[idx];
        std::memcpy(&key.bits[idx], &value, sizeof(value));
    }
    return key;
}

struct BinaryDitherCandidate {
    uint32_t       mask { 0 };
    SolverColorRGB rgb { { 0.f, 0.f, 0.f } };
    SolverColorRGB oklab { { 0.f, 0.f, 0.f } };
};

struct BinaryDitherDecision {
    uint32_t nearest_mask { 0 };
    uint32_t alternate_mask { 0 };
    float    alternate_fraction { 0.f };

    bool valid() const noexcept { return nearest_mask != 0 && alternate_mask != 0; }
};

const SolverColorRGB &binary_dither_coordinate(const BinaryDitherCandidate &candidate,
                                               ColorMetric                   metric) noexcept
{
    return color_solver_uses_oklab(metric) ? candidate.oklab : candidate.rgb;
}

std::vector<BinaryDitherCandidate> build_binary_dither_candidates(
    const std::vector<SolverColorRGB>      &component_colors,
    const TextureMappingSidewallOptions   &options,
    MixModel                               mix_model,
    const ColorMixPredictor               &predictor)
{
    std::vector<BinaryDitherCandidate> candidates;
    const size_t component_count = component_colors.size();
    if (component_count < 2 || component_count > 4)
        return candidates;

    const uint32_t mask_end = uint32_t(1) << component_count;
    candidates.reserve(size_t(mask_end - 1));
    for (uint32_t mask = 1; mask < mask_end; ++mask) {
        std::vector<float> mix_weights(component_count, 0.f);
        float total_weight = 0.f;
        for (size_t component_idx = 0; component_idx < component_count; ++component_idx) {
            const float strength = options.component_strength_factor(component_idx);
            const float minimum = options.component_minimum_offset_factor(component_idx);
            const bool active = (mask & (uint32_t(1) << component_idx)) != 0;
            mix_weights[component_idx] = clamp01(
                minimum + (active ? strength * (1.f - minimum) : 0.f));
            total_weight += mix_weights[component_idx];
        }
        if (!(total_weight > 1e-6f)) {
            for (size_t component_idx = 0; component_idx < component_count; ++component_idx)
                if ((mask & (uint32_t(1) << component_idx)) != 0)
                    mix_weights[component_idx] = 1.f;
        }

        BinaryDitherCandidate candidate;
        candidate.mask = mask;
        candidate.rgb = predictor.predict(component_colors, mix_weights, mix_model);
        if (!finite_rgb(candidate.rgb))
            return {};
        for (float &channel : candidate.rgb)
            channel = clamp01(channel);
        candidate.oklab = color_solver_oklab_from_srgb(candidate.rgb);
        if (!finite_rgb(candidate.oklab))
            return {};
        candidates.emplace_back(candidate);
    }
    return candidates;
}

BinaryDitherDecision solve_binary_dither_decision(
    const std::vector<BinaryDitherCandidate> &candidates,
    const SolverColorRGB                     &target_rgb,
    ColorMetric                               metric) noexcept
{
    BinaryDitherDecision decision;
    if (candidates.size() < 2 || !finite_rgb(target_rgb))
        return decision;

    const SolverColorRGB target = color_solver_uses_oklab(metric) ?
        color_solver_oklab_from_srgb(target_rgb) : target_rgb;
    if (!finite_rgb(target))
        return decision;

    size_t nearest_idx = std::numeric_limits<size_t>::max();
    size_t alternate_idx = std::numeric_limits<size_t>::max();
    float nearest_error = std::numeric_limits<float>::infinity();
    float alternate_error = std::numeric_limits<float>::infinity();
    for (size_t candidate_idx = 0; candidate_idx < candidates.size(); ++candidate_idx) {
        const BinaryDitherCandidate &candidate = candidates[candidate_idx];
        const float error = color_solver_distance_squared(candidate.rgb, target_rgb, metric);
        if (!std::isfinite(error))
            return {};

        const bool beats_nearest = error < nearest_error ||
            (error == nearest_error &&
             (nearest_idx >= candidates.size() || candidate.mask < candidates[nearest_idx].mask));
        if (beats_nearest) {
            alternate_idx = nearest_idx;
            alternate_error = nearest_error;
            nearest_idx = candidate_idx;
            nearest_error = error;
        } else if (error < alternate_error ||
                   (error == alternate_error &&
                    (alternate_idx >= candidates.size() ||
                     candidate.mask < candidates[alternate_idx].mask))) {
            alternate_idx = candidate_idx;
            alternate_error = error;
        }
    }
    if (nearest_idx >= candidates.size() || alternate_idx >= candidates.size())
        return decision;

    const SolverColorRGB &nearest = binary_dither_coordinate(candidates[nearest_idx], metric);
    const SolverColorRGB &alternate = binary_dither_coordinate(candidates[alternate_idx], metric);
    const SolverColorRGB axis_weights = color_solver_uses_oklab(metric) ?
        color_solver_oklab_axis_weights(target, metric) : SolverColorRGB { { 1.f, 1.f, 1.f } };
    float numerator = 0.f;
    float denominator = 0.f;
    for (size_t axis = 0; axis < target.size(); ++axis) {
        const float delta = alternate[axis] - nearest[axis];
        numerator += axis_weights[axis] * (target[axis] - nearest[axis]) * delta;
        denominator += axis_weights[axis] * delta * delta;
    }

    float alternate_fraction = 0.f;
    if (std::isfinite(numerator) && std::isfinite(denominator) && denominator > 1e-12f)
        alternate_fraction = clamp01(numerator / denominator);
    decision.nearest_mask = candidates[nearest_idx].mask;
    decision.alternate_mask = candidates[alternate_idx].mask;
    decision.alternate_fraction = alternate_fraction;
    return decision;
}

class SidewallEvaluator
{
public:
    explicit SidewallEvaluator(const TextureMappingOffsetContext &context)
        : m_context(context)
    {
        m_valid = prepare();
    }

    bool valid() const noexcept { return m_valid; }
    float maximum_inset_mm() const noexcept { return m_maximum_inset_mm; }

    std::optional<float> visibility(const TextureMappingSurfaceSample &sample,
                                    const SolverColorRGB              &target_rgb)
    {
        if (!m_valid || sample.layer_index != m_context.layer_index ||
            !finite_vec2(sample.local_position_mm) ||
            (sample.world_position_mm && !finite_vec3(*sample.world_position_mm)) ||
            !finite_rgb(target_rgb))
            return std::nullopt;

        if (m_context.component_colors.size() == 1)
            return 1.f;

        const SolverColorRGB adjusted_target = adjust_target(target_rgb);

        const RgbKey key = rgb_key(adjusted_target);
        float active_visibility = 0.f;
        if (m_context.solver_options.dithering_enabled) {
            BinaryDitherDecision decision;
            const auto cached = m_binary_dither_cache.find(key);
            if (cached != m_binary_dither_cache.end()) {
                decision = cached->second;
            } else {
                decision = solve_binary_dither_decision(
                    m_binary_dither_candidates, adjusted_target, m_context.solver_options.color_metric);
                if (!decision.valid())
                    return std::nullopt;
                if (m_binary_dither_cache.size() < kMaximumVisibilityCacheEntries)
                    m_binary_dither_cache.emplace(key, decision);
            }

            int64_t cell_x = 0;
            int64_t cell_y = 0;
            if (!bayer_cells(sample, cell_x, cell_y))
                return std::nullopt;
            const uint32_t selected_mask = color_solver_ordered_bayer_choose_alternate(
                decision.alternate_fraction, cell_x, cell_y) ?
                    decision.alternate_mask : decision.nearest_mask;
            active_visibility = (selected_mask &
                (uint32_t(1) << m_context.active_component_index)) != 0 ? 1.f : 0.f;
        } else {
            const auto weights = continuous_weights(adjusted_target);
            if (!weights)
                return std::nullopt;
            active_visibility = compact_active_visibility(*weights, m_context.component_colors.size());
        }
        return calibrated_active_visibility(active_visibility);
    }

    std::optional<std::array<float, 4>> component_weights(const SolverColorRGB &target_rgb)
    {
        if (!m_valid ||
            (m_context.component_colors.size() > 1 && m_context.solver_options.dithering_enabled) ||
            !finite_rgb(target_rgb))
            return std::nullopt;
        return continuous_weights(adjust_target(target_rgb));
    }

    std::optional<float> inset(const TextureMappingSurfaceSample &sample,
                               const TextureMappingRgbSampleResult &target)
    {
        // Old raw atlases may retain several channels after the palette shrinks.
        // With one physical material their controls are immaterial, but source
        // failures and invalid query coordinates must still be rejected.
        if (m_context.component_colors.size() == 1) {
            if (!m_valid || target.outcome != TextureMappingSampleOutcome::Hit ||
                sample.layer_index != m_context.layer_index ||
                !finite_vec2(sample.local_position_mm) ||
                (sample.world_position_mm && !finite_vec3(*sample.world_position_mm)) ||
                (target.raw_channels == 0 && target.component_channels == 0 && !finite_rgb(target.rgb)))
                return std::nullopt;
            return 0.f;
        }
        if (target.component_channels != 0) {
            if (!m_valid || target.outcome != TextureMappingSampleOutcome::Hit ||
                target.raw_channels != 0 ||
                target.component_channels != m_context.component_colors.size() ||
                m_context.active_component_index >= target.component_channels ||
                sample.layer_index != m_context.layer_index ||
                !finite_vec2(sample.local_position_mm) ||
                (sample.world_position_mm && !finite_vec3(*sample.world_position_mm)))
                return std::nullopt;
            for (size_t index = 0; index < target.component_channels; ++index) {
                const float weight = target.component_weights[index];
                if (!std::isfinite(weight) || weight < 0.f || weight > 1.f)
                    return std::nullopt;
            }
            const float active_visibility = compact_active_visibility(
                target.component_weights, target.component_channels);
            return m_maximum_inset_mm * (1.f - calibrated_active_visibility(active_visibility));
        }
        if (target.raw_channels != 0) {
            if (!m_valid || target.raw_channels != m_context.component_colors.size() ||
                m_context.active_component_index >= target.raw_channels)
                return std::nullopt;
            const float visibility = target.raw_weights[m_context.active_component_index];
            return std::isfinite(visibility) && visibility >= 0.f && visibility <= 1.f ?
                std::optional<float>(m_maximum_inset_mm *
                                     (1.f - calibrated_active_visibility(visibility))) : std::nullopt;
        }
        return inset(sample, target.rgb);
    }

    std::optional<float> inset(const TextureMappingSurfaceSample &sample,
                               const SolverColorRGB              &target_rgb)
    {
        const std::optional<float> active_visibility = visibility(sample, target_rgb);
        if (!active_visibility)
            return std::nullopt;
        const float inset_mm = m_maximum_inset_mm * (1.f - *active_visibility);
        if (!std::isfinite(inset_mm) || inset_mm < 0.f || inset_mm > m_maximum_inset_mm + 1e-6f)
            return std::nullopt;
        return std::clamp(inset_mm, 0.f, m_maximum_inset_mm);
    }

private:
    SolverColorRGB adjust_target(const SolverColorRGB &target_rgb) const noexcept
    {
        SolverColorRGB adjusted_target { {
            clamp01(target_rgb[0]),
            clamp01(target_rgb[1]),
            clamp01(target_rgb[2])
        } };
        if (std::abs(m_tone_gamma - 1.f) > 1e-6f) {
            const float inverse_gamma = 1.f / m_tone_gamma;
            for (float &channel : adjusted_target)
                channel = clamp01(std::pow(channel, inverse_gamma));
        }
        if (m_context.solver_options.dithering_enabled &&
            std::abs(m_contrast_factor - 1.f) > 1e-6f) {
            const float mean = (adjusted_target[0] + adjusted_target[1] + adjusted_target[2]) / 3.f;
            for (float &channel : adjusted_target)
                channel = clamp01(mean + (channel - mean) * m_contrast_factor);
        }
        return adjusted_target;
    }

    std::optional<std::array<float, 4>> continuous_weights(const SolverColorRGB &adjusted_target)
    {
        if (m_context.component_colors.size() == 1)
            return std::array<float, 4>{{1.f, 0.f, 0.f, 0.f}};

        const RgbKey key = rgb_key(adjusted_target);
        const auto cached = m_visibility_cache.find(key);
        if (cached != m_visibility_cache.end())
            return cached->second;

        // RGB queries and spatial weight-field construction share the same
        // complete solve. Material calibration remains a later per-path step.
        const bool shared_candidates = m_context.candidate_set_cache != nullptr &&
            m_context.mix_predictor == nullptr && m_cached_candidates != nullptr &&
            m_candidates == m_cached_candidates.get();
        const ColorSolverResult solved = shared_candidates ?
            m_context.candidate_set_cache->solve_closest_mix(
                m_cached_candidates, adjusted_target, m_context.solver_options.color_metric) :
            solve_color_solver_closest_mix(*m_candidates, adjusted_target,
                                           m_context.solver_options.color_metric);
        if (!solved.valid || solved.weights.size() != m_context.component_colors.size())
            return std::nullopt;

        std::array<float, 4> weights {};
        float mean = 0.f;
        for (size_t index = 0; index < solved.weights.size(); ++index) {
            if (!std::isfinite(solved.weights[index]))
                return std::nullopt;
            weights[index] = clamp01(solved.weights[index]);
            mean += weights[index];
        }
        mean /= float(solved.weights.size());
        if (std::abs(m_contrast_factor - 1.f) > 1e-6f) {
            for (size_t index = 0; index < solved.weights.size(); ++index)
                weights[index] = clamp01(mean + (weights[index] - mean) * m_contrast_factor);
        }

        // Keep desired component weights unnormalized for spatial interpolation.
        // Compact normalization belongs to the final path query, so its
        // strongest interpolated component remains fully visible.
        if (m_visibility_cache.size() < kMaximumVisibilityCacheEntries)
            m_visibility_cache.emplace(key, weights);
        return weights;
    }

    float compact_active_visibility(const std::array<float, 4> &weights, size_t count) const noexcept
    {
        const float maximum_weight = *std::max_element(weights.begin(), weights.begin() + count);
        const float active_weight = weights[m_context.active_component_index];
        return maximum_weight > EPSILON ? clamp01(active_weight / maximum_weight) : active_weight;
    }

    float calibrated_active_visibility(float raw_visibility) const noexcept
    {
        // Minimum visibility is a color-preview setting, not a slicing
        // threshold. The GUI applies it when predicting the displayed color.
        return m_raw_visibility_calibration->apply(raw_visibility);
    }

    bool prepare()
    {
        if (m_context.mode != TextureMappingSidewallExecutionMode::PerimeterPathV2 &&
            m_context.mode != TextureMappingSidewallExecutionMode::LineWidth)
            return false;
        if (!std::isfinite(SCALING_FACTOR) || SCALING_FACTOR <= 0.0)
            return false;
        if (m_context.component_colors.empty() || m_context.component_colors.size() > 4 ||
            m_context.active_component_index >= m_context.component_colors.size())
            return false;
        if ((m_context.solver_options.color_metric != ColorMetric::Oklab &&
             m_context.solver_options.color_metric != ColorMetric::OklabSoftCap4Dark4 &&
             m_context.solver_options.color_metric != ColorMetric::RGB) ||
            (m_context.solver_options.mix_model != MixModel::PigmentPainter &&
             m_context.solver_options.mix_model != MixModel::PrusaFdmMixer) ||
            m_context.solver_options.lookup_mode != ColorLookupMode::ClosestMix ||
            m_context.solver_options.dithering_method != ColorDitheringMethod::OrderedBayer)
            return false;
        if (!std::isfinite(m_context.base_outer_width_mm) || m_context.base_outer_width_mm <= 0.0)
            return false;
        if (m_context.mode == TextureMappingSidewallExecutionMode::PerimeterPathV2 &&
            m_context.printable_guard_distance_mm.has_value() &&
            (!std::isfinite(*m_context.printable_guard_distance_mm) ||
             *m_context.printable_guard_distance_mm <= 0.0 ||
             scale_(*m_context.printable_guard_distance_mm) > double(std::numeric_limits<float>::max())))
            return false;
        if (!std::isfinite(m_context.layer_height_mm) || m_context.layer_height_mm <= 0.0 ||
            !std::isfinite(m_context.global_strength) || m_context.global_strength < 0.0 ||
            m_context.global_strength > 1.0 ||
            !std::isfinite(m_context.maximum_outer_width_mm) ||
            !std::isfinite(m_context.minimum_outer_width_mm) ||
            m_context.minimum_outer_width_mm < 0.05 ||
            m_context.maximum_outer_width_mm > 2.0 ||
            m_context.maximum_outer_width_mm < m_context.minimum_outer_width_mm ||
            m_context.minimum_outer_width_mm <=
                m_context.layer_height_mm * (1.0 - PI / 4.0) + kGeometryEpsilonMm)
            return false;

        const TextureMappingSidewallOptions &options = m_context.sidewall_options;
        if (!std::isfinite(options.sampling_resolution_mm) ||
            options.sampling_resolution_mm < TextureMappingSidewallOptions::kMinSamplingResolutionMm ||
            options.sampling_resolution_mm > TextureMappingSidewallOptions::kMaxSamplingResolutionMm ||
            !std::isfinite(options.maximum_inset_mm) ||
            options.maximum_inset_mm < TextureMappingSidewallOptions::kMinMaximumInsetMm ||
            options.maximum_inset_mm > TextureMappingSidewallOptions::kMaxMaximumInsetMm ||
            !std::isfinite(options.filament_overhang_contrast_pct) ||
            options.filament_overhang_contrast_pct < 25.f ||
            options.filament_overhang_contrast_pct > 300.f ||
            !std::isfinite(options.tone_gamma) || options.tone_gamma < 0.5f || options.tone_gamma > 3.f)
            return false;

        // These are mandatory safety invariants for PerimeterPathV2. Persisted
        // false values cannot silently select an unsafe implementation.
        if (!options.smooth_width_transitions || !options.clip_rebuilt_geometry ||
            !options.fallback_to_original_geometry)
            return false;

        const size_t component_count = m_context.component_colors.size();
        auto valid_optional_vector_size = [component_count](const std::vector<float> &values) {
            return values.empty() || values.size() == component_count;
        };
        if (!valid_optional_vector_size(options.component_surface_offsets_mm) ||
            !valid_optional_vector_size(options.component_angles_deg) ||
            !valid_optional_vector_size(options.component_strength_pct) ||
            !valid_optional_vector_size(options.component_minimum_offset_pct) ||
            !valid_optional_vector_size(options.component_transmission_distances_mm) ||
            (m_context.previous_component_index && *m_context.previous_component_index >= component_count))
            return false;
        if (std::any_of(options.component_surface_offsets_mm.begin(),
                        options.component_surface_offsets_mm.end(),
                        [&options](float value) {
                            return !std::isfinite(value) || value < 0.f || value > options.maximum_inset_mm;
                        }) ||
            std::any_of(options.component_angles_deg.begin(), options.component_angles_deg.end(),
                        [](float value) { return !std::isfinite(value) || value < 0.f || value >= 360.f; }) ||
            std::any_of(options.component_strength_pct.begin(), options.component_strength_pct.end(),
                        [](float value) { return !std::isfinite(value) || value < 0.f || value > 100.f; }) ||
            std::any_of(options.component_minimum_offset_pct.begin(),
                        options.component_minimum_offset_pct.end(),
                        [](float value) { return !std::isfinite(value) || value < 0.f || value > 100.f; }) ||
            std::any_of(options.component_transmission_distances_mm.begin(),
                        options.component_transmission_distances_mm.end(),
                        [](float value) {
                            return !std::isfinite(value) || value < 0.f || value > 50.f ||
                                   (value > 0.f && value < 0.01f);
                        }))
            return false;
        switch (options.td_calibration_mode) {
        case TextureMappingTDCalibrationMode::None:
        case TextureMappingTDCalibrationMode::Absolute:
        case TextureMappingTDCalibrationMode::Neighbor:
            break;
        default:
            return false;
        }

        std::vector<SolverColorRGB> sanitized_colors = m_context.component_colors;
        for (SolverColorRGB &color : sanitized_colors) {
            if (!finite_rgb(color))
                return false;
            for (float &channel : color) {
                if (channel < 0.f || channel > 1.f)
                    return false;
                channel = clamp01(channel);
            }
        }

        m_maximum_inset_mm = component_count == 1 ? 0.f : float(
            (m_context.maximum_outer_width_mm - m_context.minimum_outer_width_mm) *
            m_context.global_strength);
        if (!std::isfinite(m_maximum_inset_mm) || m_maximum_inset_mm < 0.f)
            return false;
        m_raw_visibility_calibration = texture_mapping_raw_visibility_calibration(m_context);
        if (!m_raw_visibility_calibration)
            return false;
        m_contrast_factor = std::clamp(options.filament_overhang_contrast_pct / 100.f, 0.25f, 3.f);
        m_tone_gamma = std::clamp(options.tone_gamma, 0.5f, 3.f);

        // A singleton prints its sole material at full width with no inset.
        // It needs neither RGB inverse solving nor spatial dither coordinates.
        if (component_count == 1)
            return true;

        if (m_context.ordered_bayer) {
            if (m_context.ordered_bayer->coordinate_space != TextureMappingBayerCoordinateSpace::LocalXY &&
                m_context.ordered_bayer->coordinate_space != TextureMappingBayerCoordinateSpace::WorldXY)
                return false;
            const double minimum_cell_mm = std::max(SCALING_FACTOR, 1e-9);
            if (!std::isfinite(m_context.ordered_bayer->cell_size_mm) ||
                m_context.ordered_bayer->cell_size_mm < minimum_cell_mm ||
                !std::isfinite(m_context.ordered_bayer->origin_x_mm) ||
                !std::isfinite(m_context.ordered_bayer->origin_y_mm))
                return false;
        }
        if (m_context.solver_options.dithering_enabled && !m_context.ordered_bayer)
            return false;

        const ColorMixPredictor &predictor = m_context.mix_predictor != nullptr ?
            *m_context.mix_predictor : generic_color_mix_predictor();
        try {
            // A custom predictor may carry mutable calibration state, so only
            // generic production candidates participate in the phase cache.
            if (m_context.candidate_set_cache != nullptr && m_context.mix_predictor == nullptr) {
                m_cached_candidates = m_context.candidate_set_cache->resolve(
                    sanitized_colors, m_context.solver_options.mix_model);
                m_candidates = m_cached_candidates.get();
            } else {
                m_owned_candidates = build_color_solver_candidates(
                    sanitized_colors,
                    m_context.solver_options.mix_model,
                    kColorSolverTotalUnits,
                    predictor);
                m_candidates = &m_owned_candidates;
            }
            if (m_context.solver_options.dithering_enabled) {
                m_binary_dither_candidates = build_binary_dither_candidates(
                    sanitized_colors, options, m_context.solver_options.mix_model, predictor);
            }
        } catch (const std::bad_alloc &) {
            throw;
        } catch (...) {
            return false;
        }
        return m_candidates != nullptr && !m_candidates->empty() &&
               (!m_context.solver_options.dithering_enabled ||
                m_binary_dither_candidates.size() ==
                    (size_t(1) << component_count) - size_t(1));
    }

    bool bayer_cells(const TextureMappingSurfaceSample &sample, int64_t &cell_x, int64_t &cell_y) const noexcept
    {
        if (!m_context.ordered_bayer)
            return false;
        const TextureMappingOrderedBayerOptions &options = *m_context.ordered_bayer;
        const double cell_size = options.cell_size_mm;
        double x_mm = 0.0;
        double y_mm = 0.0;
        switch (options.coordinate_space) {
        case TextureMappingBayerCoordinateSpace::LocalXY:
            x_mm = sample.local_position_mm.x();
            y_mm = sample.local_position_mm.y();
            break;
        case TextureMappingBayerCoordinateSpace::WorldXY:
            if (!sample.world_position_mm)
                return false;
            x_mm = sample.world_position_mm->x();
            y_mm = sample.world_position_mm->y();
            break;
        }
        x_mm -= options.origin_x_mm;
        y_mm -= options.origin_y_mm;
        if (options.advance_y_with_layer)
            y_mm += double(sample.layer_index) * cell_size;

        int64_t raw_x = 0;
        int64_t raw_y = 0;
        if (!checked_floor_i64(x_mm / cell_size, raw_x) ||
            !checked_floor_i64(y_mm / cell_size, raw_y) ||
            !checked_add_i64(raw_x, options.phase_x, cell_x) ||
            !checked_add_i64(raw_y, options.phase_y, cell_y))
            return false;
        return true;
    }

    const TextureMappingOffsetContext &m_context;
    bool                                m_valid { false };
    float                               m_maximum_inset_mm { 0.f };
    std::optional<TextureMappingRawVisibilityCalibration> m_raw_visibility_calibration;
    float                               m_contrast_factor { 1.f };
    float                               m_tone_gamma { 1.f };
    ColorSolverCandidateSet             m_owned_candidates;
    std::shared_ptr<const ColorSolverCandidateSet> m_cached_candidates;
    const ColorSolverCandidateSet      *m_candidates { nullptr };
    std::vector<BinaryDitherCandidate>  m_binary_dither_candidates;
    std::unordered_map<RgbKey, std::array<float, 4>, RgbKeyHash> m_visibility_cache;
    std::unordered_map<RgbKey, BinaryDitherDecision, RgbKeyHash> m_binary_dither_cache;
};

struct BoundarySample {
    TextureMappingSurfaceSample query;
    float                       inset_mm { 0.f };
    float                       requested_inset_mm { 0.f };
    Vec2d                       geometry_shift_per_mm { Vec2d::Zero() };
    bool                        geometry_shift_valid { false };
    bool                        edge_start { false };
    bool                        smoothing_active { true };
};

std::optional<Vec2d> boundary_vertex_inward_miter(const Points &points,
                                                  size_t        vertex_index,
                                                  bool         *finite_sharp_corner = nullptr)
{
    if (finite_sharp_corner != nullptr)
        *finite_sharp_corner = false;
    if (points.size() < 3 || vertex_index >= points.size())
        return std::nullopt;

    const Point &current = points[vertex_index];
    const Point *previous = nullptr;
    const Point *next = nullptr;
    for (size_t step = 1; step < points.size(); ++step) {
        const Point &candidate = points[(vertex_index + points.size() - step) % points.size()];
        if (candidate != current) {
            previous = &candidate;
            break;
        }
    }
    for (size_t step = 1; step < points.size(); ++step) {
        const Point &candidate = points[(vertex_index + step) % points.size()];
        if (candidate != current) {
            next = &candidate;
            break;
        }
    }
    if (previous == nullptr || next == nullptr || previous == next)
        return std::nullopt;

    Vec2d incoming = (current - *previous).cast<double>();
    Vec2d outgoing = (*next - current).cast<double>();
    const double incoming_length = incoming.norm();
    const double outgoing_length = outgoing.norm();
    if (!std::isfinite(incoming_length) || incoming_length <= 1e-9 ||
        !std::isfinite(outgoing_length) || outgoing_length <= 1e-9)
        return std::nullopt;
    incoming /= incoming_length;
    outgoing /= outgoing_length;

    const double direction_dot = incoming.dot(outgoing);
    if (!std::isfinite(direction_dot))
        return std::nullopt;

    // Polygon contours and holes are normalized so material is on the left of
    // their traversal. Intersect the two unit-offset edge lines. The resulting
    // vector moves a vertex by exactly inset_mm from both adjacent edges.
    const Vec2d incoming_inward(-incoming.y(), incoming.x());
    const Vec2d outgoing_inward(-outgoing.y(), outgoing.x());
    const double denominator = 1.0 + direction_dot;
    if (!std::isfinite(denominator))
        return std::nullopt;
    if (denominator <= 1e-6) {
        // A finite near-reversal has no stable miter. Treat it like the
        // other sharp corners below: retain this tip at zero inset while
        // the remaining boundary samples continue to modulate.
        if (finite_sharp_corner != nullptr)
            *finite_sharp_corner = true;
        return std::nullopt;
    }

    const Vec2d miter = (incoming_inward + outgoing_inward) / denominator;
    const double miter_ratio = miter.norm();
    if (!finite_vec2(miter) || !std::isfinite(miter_ratio) ||
        incoming_inward.dot(miter) <= 0.0 ||
        outgoing_inward.dot(miter) <= 0.0)
        return std::nullopt;
    if (direction_dot <= -0.95 || miter_ratio > kPerimeterPathV2MiterLimit) {
        // This is a finite source corner, not an invalid coordinate or join.
        // Its tip may stay in place without discarding the rest of the ring.
        if (finite_sharp_corner != nullptr)
            *finite_sharp_corner = true;
        return std::nullopt;
    }
    return miter;
}

std::vector<ExPolygons> build_erode_ladder(const ExPolygon &source,
                                           float            maximum_inset_mm,
                                           float           &step_mm)
{
    if (!(maximum_inset_mm > 0.f)) {
        step_mm = 0.f;
        return { ExPolygons{ source } };
    }

    step_mm = std::clamp(maximum_inset_mm / 10.f, 0.025f, 0.08f);
    const int level_count = std::clamp(
        int(std::ceil(maximum_inset_mm / std::max(step_mm, 1e-4f))) + 1, 1, 96);
    std::vector<ExPolygons> ladder(static_cast<size_t>(level_count));
    ladder.front().push_back(source);
    for (int level = 1; level < level_count; ++level) {
        const double distance_scaled = scale_(double(step_mm) * double(level));
        if (!std::isfinite(distance_scaled) ||
            distance_scaled > double(std::numeric_limits<float>::max())) {
            ladder.resize(size_t(level));
            break;
        }
        ladder[size_t(level)] = offset_ex(source, -float(distance_scaled));
        if (ladder[size_t(level)].empty())
            break;
    }
    return ladder;
}

std::optional<float> safe_inset_for_sample(const ExPolygon              &source,
                                           const std::vector<ExPolygons> &erode_ladder,
                                           float                         erode_step_mm,
                                           const BoundarySample         &sample,
                                           float                         desired_mm,
                                           float                         maximum_inset_mm)
{
    if (!std::isfinite(desired_mm) || !std::isfinite(maximum_inset_mm) || maximum_inset_mm < 0.f)
        return std::nullopt;
    const float clamped_desired = std::clamp(desired_mm, 0.f, maximum_inset_mm);
    if (clamped_desired <= 1e-7f)
        return 0.f;

    auto point_at_inset = [&sample](float inset_mm, Point &candidate) {
        if (!std::isfinite(inset_mm) || !finite_vec2(sample.geometry_shift_per_mm))
            return false;
        const double inset_scaled = scale_(double(inset_mm));
        return checked_point(double(sample.query.local_point_scaled.x()) +
                                 sample.geometry_shift_per_mm.x() * inset_scaled,
                             double(sample.query.local_point_scaled.y()) +
                                 sample.geometry_shift_per_mm.y() * inset_scaled,
                             candidate);
    };

    auto inset_allowed = [&](float inset_mm, bool &valid) {
        Point candidate;
        if (!point_at_inset(inset_mm, candidate)) {
            valid = false;
            return false;
        }
        if (!source.contains(candidate, true))
            return false;

        const size_t last_level = erode_ladder.empty() ? 0 : erode_ladder.size() - 1;
        const double raw_level = erode_step_mm > 1e-7f ?
            std::floor(std::max(0.f, inset_mm - 0.01f) / erode_step_mm) : 0.0;
        if (!std::isfinite(raw_level)) {
            valid = false;
            return false;
        }
        const size_t level = std::min(raw_level > double(last_level) ? last_level : size_t(raw_level),
                                      last_level);
        if (level > 0) {
            if (level >= erode_ladder.size() || erode_ladder[level].empty() ||
                !expolygons_contain_point(erode_ladder[level], candidate))
                return false;
        }
        return true;
    };

    bool valid = true;
    if (inset_allowed(clamped_desired, valid))
        return clamped_desired;
    if (!valid)
        return std::nullopt;

    float low = 0.f;
    float high = clamped_desired;
    for (int iteration = 0; iteration < kSafeInsetBinarySearchSteps; ++iteration) {
        const float middle = 0.5f * (low + high);
        if (inset_allowed(middle, valid))
            low = middle;
        else
            high = middle;
        if (!valid)
            return std::nullopt;
    }
    return low;
}

bool fill_world_position(const TextureMappingOffsetContext &context,
                         TextureMappingSurfaceSample       &sample)
{
    if (!context.local_to_world)
        return true;
    try {
        sample.world_position_mm = context.local_to_world(sample.local_position_mm, sample.layer_index);
    } catch (const std::bad_alloc &) {
        throw;
    } catch (const CanceledException &) {
        throw;
    } catch (...) {
        return false;
    }
    return sample.world_position_mm && finite_vec3(*sample.world_position_mm);
}

TextureMappingProtectionDecision protection_decision(
    const TextureMappingOffsetContext &context,
    const TextureMappingProtection    &protection,
    const TextureMappingSurfaceSample &sample,
    const Point                       &top_query)
{
    bool protected_sample = false;
    if (context.sidewall_options.protect_seams) {
        // The polygon start is not the final print seam. Keep modulation
        // continuous around the closed boundary; only an explicit seam mask
        // may protect samples here, before the actual seam is placed.
        protected_sample = point_in_optional_mask(protection.seam_mask, sample.local_point_scaled);
    }
    if (!protected_sample && context.sidewall_options.protect_small_perimeters) {
        protected_sample = point_in_optional_mask(protection.small_perimeter_mask, sample.local_point_scaled);
        if (!protected_sample && std::isfinite(protection.small_perimeter_threshold_mm) &&
            protection.small_perimeter_threshold_mm > 0.0 &&
            sample.boundary_length_mm <= protection.small_perimeter_threshold_mm)
            protected_sample = true;
    }
    if (!protected_sample && context.sidewall_options.protect_top_visible_walls)
        protected_sample = protection.top_visible_wall_mask != nullptr &&
            std::any_of(protection.top_visible_wall_mask->begin(), protection.top_visible_wall_mask->end(),
                [&top_query](const ExPolygon &mask) {
                    return expolygon_contains_with_integer_rounding(mask, top_query);
                });

    if (protection.predicate) {
        TextureMappingProtectionDecision callback_decision = TextureMappingProtectionDecision::Invalid;
        try {
            callback_decision = protection.predicate(sample);
        } catch (const std::bad_alloc &) {
            throw;
        } catch (const CanceledException &) {
            throw;
        } catch (...) {
            return TextureMappingProtectionDecision::Invalid;
        }
        if (callback_decision != TextureMappingProtectionDecision::Allow &&
            callback_decision != TextureMappingProtectionDecision::Protect)
            return TextureMappingProtectionDecision::Invalid;
        if (callback_decision == TextureMappingProtectionDecision::Protect)
            protected_sample = true;
    }
    return protected_sample ? TextureMappingProtectionDecision::Protect :
                              TextureMappingProtectionDecision::Allow;
}

double boundary_length_scaled(const Polygon &polygon)
{
    double total = 0.0;
    const Points &points = polygon.points;
    for (size_t idx = 0; idx < points.size(); ++idx) {
        const Point &a = points[idx];
        const Point &b = points[(idx + 1) % points.size()];
        const double dx = double(b.x()) - double(a.x());
        const double dy = double(b.y()) - double(a.y());
        const double length = std::hypot(dx, dy);
        if (!std::isfinite(length))
            return std::numeric_limits<double>::quiet_NaN();
        total += length;
        if (!std::isfinite(total))
            return std::numeric_limits<double>::quiet_NaN();
    }
    return total;
}

struct BoundaryEdgeDomain {
    Point  start_join;
    Point  end_join;
    Vec2d  origin { Vec2d::Zero() };
    Vec2d  tangent { Vec2d::Zero() };
    double start_projection { 0.0 };
    double end_projection { 0.0 };
    double source_length { 0.0 };
};

bool shifted_boundary_point(const BoundarySample &sample, Point &moved,
                            bool requested = false)
{
    const float inset_mm = requested ? sample.requested_inset_mm : sample.inset_mm;
    if (!sample.geometry_shift_valid ||
        !finite_vec2(sample.geometry_shift_per_mm) ||
        !std::isfinite(inset_mm) || inset_mm < 0.f)
        return false;
    const double inset_scaled = scale_(double(inset_mm));
    return checked_point(double(sample.query.local_point_scaled.x()) +
                             sample.geometry_shift_per_mm.x() * inset_scaled,
                         double(sample.query.local_point_scaled.y()) +
                             sample.geometry_shift_per_mm.y() * inset_scaled,
                         moved);
}

bool collect_boundary_edge_starts(const std::vector<BoundarySample> &samples,
                                  std::vector<size_t>               &edge_starts,
                                  const TextureMappingOffsetContext &context)
{
    edge_starts.clear();
    edge_starts.reserve(samples.size());
    for (size_t sample_idx = 0; sample_idx < samples.size(); ++sample_idx) {
        check_cancellation(context, sample_idx);
        const BoundarySample &sample = samples[sample_idx];
        if (!sample.geometry_shift_valid ||
            !finite_vec2(sample.geometry_shift_per_mm) ||
            !finite_vec2(sample.query.inward_unit) ||
            !std::isfinite(sample.inset_mm))
            return false;
        if (sample.edge_start)
            edge_starts.emplace_back(sample_idx);
    }
    return edge_starts.size() >= 3;
}

bool make_boundary_edge_domain(const BoundarySample &start,
                               const BoundarySample &end,
                               BoundaryEdgeDomain   &domain,
                               bool                  requested = false)
{
    if (!shifted_boundary_point(start, domain.start_join, requested) ||
        !shifted_boundary_point(end, domain.end_join, requested))
        return false;

    domain.tangent = Vec2d(start.query.inward_unit.y(),
                           -start.query.inward_unit.x());
    domain.origin = start.query.local_point_scaled.cast<double>();
    if (!finite_vec2(domain.tangent) || !finite_vec2(domain.origin))
        return false;
    domain.start_projection =
        (domain.start_join.cast<double>() - domain.origin).dot(domain.tangent);
    domain.end_projection =
        (domain.end_join.cast<double>() - domain.origin).dot(domain.tangent);
    domain.source_length =
        (end.query.local_point_scaled.cast<double>() - domain.origin).dot(domain.tangent);
    return std::isfinite(domain.start_projection) &&
           std::isfinite(domain.end_projection) &&
           std::isfinite(domain.source_length) && domain.source_length > 0.0;
}

double boundary_edge_minimum_gap(const BoundaryEdgeDomain &domain)
{
    // Keep a positive fraction of an existing tiny edge instead of requiring
    // it to grow to the absolute simplification tolerance.
    return std::min(2.0 * std::max(scale_(kGeometryEpsilonMm), 1.0),
                    0.25 * domain.source_length);
}

bool boundary_edge_domain_valid(const BoundaryEdgeDomain &domain)
{
    return domain.end_projection >
        domain.start_projection + boundary_edge_minimum_gap(domain);
}

struct BoundaryOffsetEdge {
    BoundaryEdgeDomain domain;
    BoundaryEdgeDomain requested_domain;
    Point start_support;
    Point end_support;
    size_t previous { 0 };
    size_t next { 0 };
    bool active { true };
    bool start_join_rebuilt { false };
};

bool build_boundary_offset_edges(const std::vector<BoundarySample> &samples,
                                 const std::vector<size_t> &edge_starts,
                                 std::vector<BoundaryOffsetEdge> &edges,
                                 const TextureMappingOffsetContext &context)
{
    const size_t edge_count = edge_starts.size();
    edges.assign(edge_count, BoundaryOffsetEdge{});
    std::vector<size_t> pending;
    std::vector<bool> queued(edge_count, false);
    const auto enqueue = [&](size_t edge_idx) {
        if (!queued[edge_idx]) {
            pending.push_back(edge_idx);
            queued[edge_idx] = true;
        }
    };
    for (size_t edge_idx = 0; edge_idx < edge_count; ++edge_idx) {
        check_cancellation(context, edge_idx);
        BoundaryOffsetEdge &edge = edges[edge_idx];
        edge.previous = (edge_idx + edge_count - 1) % edge_count;
        edge.next = (edge_idx + 1) % edge_count;
        const size_t start_idx = edge_starts[edge_idx];
        const size_t end_idx = edge_starts[edge.next];
        if (!make_boundary_edge_domain(samples[start_idx], samples[end_idx], edge.domain) ||
            !make_boundary_edge_domain(samples[start_idx], samples[end_idx], edge.requested_domain, true))
            return false;
        edge.start_support = edge.domain.start_join;
        edge.end_support = edge.domain.end_join;
        bool saw_normal = false;
        bool saw_unclipped_normal = false;
        size_t sample_idx = (start_idx + 1) % samples.size();
        while (sample_idx != end_idx) {
            check_cancellation(context, sample_idx);
            Point point;
            if (!shifted_boundary_point(samples[sample_idx], point))
                return false;
            if (!samples[sample_idx].smoothing_active) {
                sample_idx = (sample_idx + 1) % samples.size();
                continue;
            }
            if (!saw_normal) {
                edge.start_support = point;
                saw_normal = true;
            }
            if (!saw_unclipped_normal)
                edge.end_support = point;
            // The disappearing vertex can have a small safe inset even for a
            // uniform target. Reconnect using the surviving normal run, favoring
            // samples whose requested offset was not clipped or blurred down.
            if (std::abs(samples[sample_idx].inset_mm -
                         samples[sample_idx].requested_inset_mm) <= kGeometryEpsilonMm) {
                if (!saw_unclipped_normal)
                    edge.start_support = point;
                edge.end_support = point;
                saw_unclipped_normal = true;
            }
            sample_idx = (sample_idx + 1) % samples.size();
        }
        if (!boundary_edge_domain_valid(edge.domain) ||
            !boundary_edge_domain_valid(edge.requested_domain))
            enqueue(edge_idx);
    }

    const auto cross = [](const Vec2d &a, const Vec2d &b) {
        return a.x() * b.y() - a.y() * b.x();
    };
    const auto update_projections = [](BoundaryEdgeDomain &domain) {
        domain.start_projection =
            (domain.start_join.cast<double>() - domain.origin).dot(domain.tangent);
        domain.end_projection =
            (domain.end_join.cast<double>() - domain.origin).dot(domain.tangent);
        return std::isfinite(domain.start_projection) && std::isfinite(domain.end_projection);
    };
    size_t active_count = edge_count;
    // An inward offset may legitimately consume a short source edge. Remove
    // that offset edge and reconnect its surviving neighbors; do not erase
    // their sampled color by restoring the source edge at zero inset.
    // Every edge is consumed at most once and queues at most two neighbors.
    for (size_t item = 0; item < pending.size(); ++item) {
        check_cancellation(context, item);
        if (item >= 3 * edge_count)
            return false;
        const size_t edge_idx = pending[item];
        queued[edge_idx] = false;
        BoundaryOffsetEdge &edge = edges[edge_idx];
        if (!edge.active || (boundary_edge_domain_valid(edge.domain) &&
                             boundary_edge_domain_valid(edge.requested_domain)))
            continue;
        if (active_count <= 3)
            return false;
        BoundaryOffsetEdge &previous = edges[edge.previous];
        BoundaryOffsetEdge &next = edges[edge.next];
        const Vec2d a = previous.end_support.cast<double>();
        const Vec2d b = next.start_support.cast<double>();
        const double denominator = cross(previous.domain.tangent, next.domain.tangent);
        if (!std::isfinite(denominator))
            return false;
        Vec2d intersection;
        if (std::abs(denominator) > 1e-10) {
            const double distance = cross(b - a, next.domain.tangent) / denominator;
            if (!std::isfinite(distance))
                return false;
            intersection = a + previous.domain.tangent * distance;
        } else {
            // Parallel surviving supports have no finite miter. Join with a
            // bounded local bevel instead of extrapolating an unstable ray.
            intersection = 0.5 * (a + b);
        }
        Point join;
        if (!checked_point(intersection.x(), intersection.y(), join))
            return false;
        previous.domain.end_join = join;
        next.domain.start_join = join;
        next.start_join_rebuilt = true;
        previous.requested_domain.end_join = join;
        next.requested_domain.start_join = join;
        if (!update_projections(previous.domain) || !update_projections(next.domain) ||
            !update_projections(previous.requested_domain) || !update_projections(next.requested_domain))
            return false;
        previous.next = edge.next;
        next.previous = edge.previous;
        edge.active = false;
        --active_count;
        if (!boundary_edge_domain_valid(previous.domain) ||
            !boundary_edge_domain_valid(previous.requested_domain))
            enqueue(edge.previous);
        if (!boundary_edge_domain_valid(next.domain) ||
            !boundary_edge_domain_valid(next.requested_domain))
            enqueue(edge.next);
    }

    return true;
}

bool mark_boundary_smoothing_domain(std::vector<BoundarySample> &samples,
                                    const TextureMappingOffsetContext &context)
{
    std::vector<size_t> edge_starts;
    std::vector<BoundaryOffsetEdge> edges;
    if (!collect_boundary_edge_starts(samples, edge_starts, context) ||
        !build_boundary_offset_edges(samples, edge_starts, edges, context))
        return false;

    std::vector<bool> active(samples.size(), false);
    const double projection_epsilon_scaled =
        std::max(scale_(kGeometryEpsilonMm), 1.0);
    for (size_t edge_idx = 0; edge_idx < edge_starts.size(); ++edge_idx) {
        check_cancellation(context, edge_idx);
        const BoundaryOffsetEdge &edge = edges[edge_idx];
        if (!edge.active)
            continue;
        const size_t start_idx = edge_starts[edge_idx];
        const size_t end_idx = edge_starts[(edge_idx + 1) % edge_starts.size()];
        // A consumed neighbor replaces this source vertex with a new join.
        // Its old safe inset must not lower the surviving offset run.
        active[start_idx] = !edge.start_join_rebuilt;
        size_t sample_idx = (start_idx + 1) % samples.size();
        while (sample_idx != end_idx) {
            check_cancellation(context, sample_idx);
            Point point;
            if (!shifted_boundary_point(samples[sample_idx], point, true))
                return false;
            const double projection =
                (point.cast<double>() - edge.requested_domain.origin).dot(
                    edge.requested_domain.tangent);
            if (!std::isfinite(projection))
                return false;
            active[sample_idx] =
                projection > edge.requested_domain.start_projection + projection_epsilon_scaled &&
                projection < edge.requested_domain.end_projection - projection_epsilon_scaled;
            sample_idx = (sample_idx + 1) % samples.size();
        }
    }
    if (std::count(active.begin(), active.end(), true) < 3)
        return false;
    for (size_t idx = 0; idx < samples.size(); ++idx)
        samples[idx].smoothing_active = active[idx];
    return true;
}

bool trim_boundary_samples_to_miter_domains(std::vector<BoundarySample> &samples,
                                           const TextureMappingOffsetContext &context)
{
    std::vector<size_t> edge_starts;
    if (!collect_boundary_edge_starts(samples, edge_starts, context))
        return false;

    const double projection_epsilon_scaled =
        std::max(scale_(kGeometryEpsilonMm), 1.0);
    std::vector<BoundarySample> trimmed;
    trimmed.reserve(samples.size());
    for (size_t edge_idx = 0; edge_idx < edge_starts.size(); ++edge_idx) {
        check_cancellation(context, edge_idx);
        const size_t start_idx = edge_starts[edge_idx];
        const size_t end_idx = edge_starts[(edge_idx + 1) % edge_starts.size()];
        BoundaryEdgeDomain domain;
        if (!make_boundary_edge_domain(samples[start_idx], samples[end_idx], domain))
            return false;
        const bool keep_offset_edge = boundary_edge_domain_valid(domain);

        trimmed.emplace_back(samples[start_idx]);
        size_t sample_idx = (start_idx + 1) % samples.size();
        while (sample_idx != end_idx) {
            check_cancellation(context, sample_idx);
            Point moved;
            if (!shifted_boundary_point(samples[sample_idx], moved))
                return false;
            const double projection =
                (moved.cast<double>() - domain.origin).dot(domain.tangent);
            if (!std::isfinite(projection))
                return false;
            // A consumed offset edge is resolved during reconstruction. Keep
            // its sampled colors here instead of restoring its source shape.
            if (!keep_offset_edge || (projection >
                    domain.start_projection + projection_epsilon_scaled &&
                projection <
                    domain.end_projection - projection_epsilon_scaled))
                trimmed.emplace_back(samples[sample_idx]);
            sample_idx = (sample_idx + 1) % samples.size();
        }
    }

    if (trimmed.size() < 3)
        return false;
    samples.swap(trimmed);
    return true;
}

bool sample_polygon_boundary(
    const Polygon                    &polygon,
    TextureMappingBoundaryKind       boundary_kind,
    size_t                           boundary_index,
    const ExPolygon                 &source,
    const std::vector<ExPolygons>   &erode_ladder,
    float                            erode_step_mm,
    const TextureMappingOffsetContext &context,
    SidewallEvaluator               &evaluator,
    const TextureMappingRgbSampler  &rgb_sampler,
    const TextureMappingProtection  &protection,
    size_t                           &total_sample_count,
    std::vector<BoundarySample>     &samples)
{
    samples.clear();
    const Points &points = polygon.points;
    if (points.size() < 3)
        return false;

    const double ring_length_scaled = boundary_length_scaled(polygon);
    if (!std::isfinite(ring_length_scaled) || ring_length_scaled <= 0.0)
        return false;
    const double ring_length_mm = unscale<double>(ring_length_scaled);
    if (!std::isfinite(ring_length_mm) || ring_length_mm <= 0.0)
        return false;

    const double requested_pitch_mm = context.sidewall_options.high_resolution_sampling ?
        0.5 * double(context.sidewall_options.sampling_resolution_mm) :
        double(context.sidewall_options.sampling_resolution_mm);
    const double expressible_pitch_mm = std::max(SCALING_FACTOR, 1e-9);
    const double pitch_mm = std::max(requested_pitch_mm, expressible_pitch_mm);
    const double pitch_scaled = std::max(scale_(pitch_mm), 1.0);
    if (!std::isfinite(pitch_scaled))
        return false;

    const bool use_top_centerline = context.sidewall_options.protect_top_visible_walls &&
        protection.top_visible_wall_mask != nullptr &&
        !protection.top_visible_wall_mask->empty() &&
        protection.top_visible_wall_centerline_offset_mm > 0.0;
    const double top_offset_scaled = use_top_centerline ?
        scale_(protection.top_visible_wall_centerline_offset_mm) : 0.0;

    double distance_before_scaled = 0.0;
    for (size_t idx = 0; idx < points.size(); ++idx) {
        check_cancellation(context, idx);
        const Point &a = points[idx];
        const Point &b = points[(idx + 1) % points.size()];
        const double dx = double(b.x()) - double(a.x());
        const double dy = double(b.y()) - double(a.y());
        const double length = std::hypot(dx, dy);
        if (!std::isfinite(length))
            return false;
        if (length <= 0.0)
            continue;

        const Vec2d inward(-dy / length, dx / length);
        if (!finite_vec2(inward))
            return false;
        bool finite_sharp_corner = false;
        const std::optional<Vec2d> vertex_miter =
            boundary_vertex_inward_miter(points, idx, &finite_sharp_corner);
        std::optional<std::pair<double, double>> top_edge_domain;
        if (use_top_centerline && vertex_miter) {
            const auto next_miter = boundary_vertex_inward_miter(points, (idx + 1) % points.size());
            if (next_miter) {
                const Vec2d tangent(dx / length, dy / length);
                const double start = vertex_miter->dot(tangent) * top_offset_scaled;
                const double end = length + next_miter->dot(tangent) * top_offset_scaled;
                if (std::isfinite(start) && std::isfinite(end) && end >= start)
                    top_edge_domain = std::make_pair(start, end);
            }
        }
        const double raw_sample_count = std::ceil(length / pitch_scaled);
        if (!std::isfinite(raw_sample_count) || raw_sample_count < 1.0)
            return false;
        const auto throw_resource_limit = [&]() -> void {
            BOOST_LOG_TRIVIAL(error)
                << "Texture Mapping V2 sampling budget exceeded: layer=" << context.layer_index
                << ", boundary=" << boundary_index << ", edge=" << idx
                << ", edge_length_mm=" << unscale<double>(length)
                << ", sampling_pitch_mm=" << unscale<double>(pitch_scaled)
                << ", requested_samples=" << raw_sample_count
                << ", accumulated_samples=" << total_sample_count
                << ", sample_budget=" << kMaximumSamplesPerExPolygon;
            TextureMappingSurfaceSample query;
            query.local_point_scaled = a;
            query.local_position_mm = Vec2d(unscale<double>(a.x()), unscale<double>(a.y()));
            query.inward_unit = inward;
            query.distance_along_boundary_mm = unscale<double>(distance_before_scaled);
            query.boundary_length_mm = ring_length_mm;
            query.layer_index = context.layer_index;
            query.boundary_index = boundary_index;
            query.sample_index = samples.size();
            query.boundary_kind = boundary_kind;
            throw_sampling_error(context, query, TextureMappingSampleError::ResourceLimitExceeded);
        };

        // Long edges share the same contour-and-holes budget as short edges.
        // Check before converting to size_t or subtracting the requested count,
        // which may itself exceed the entire budget.
        if (total_sample_count > kMaximumSamplesPerExPolygon ||
            raw_sample_count > double(kMaximumSamplesPerExPolygon - total_sample_count))
            throw_resource_limit();
        const size_t sample_count = size_t(raw_sample_count);
        for (size_t sample_idx = 0; sample_idx < sample_count; ++sample_idx) {
            check_cancellation(context, sample_idx);
            const double t = double(sample_idx) / double(sample_count);
            Point point;
            if (!checked_point(double(a.x()) + dx * t, double(a.y()) + dy * t, point))
                return false;

            BoundarySample boundary_sample;
            TextureMappingSurfaceSample &query = boundary_sample.query;
            query.local_point_scaled = point;
            query.local_position_mm = Vec2d(unscale<double>(point.x()), unscale<double>(point.y()));
            query.inward_unit = inward;
            query.distance_along_boundary_mm = unscale<double>(distance_before_scaled + length * t);
            query.boundary_length_mm = ring_length_mm;
            query.layer_index = context.layer_index;
            query.boundary_index = boundary_index;
            query.sample_index = samples.size();
            query.boundary_kind = boundary_kind;
            boundary_sample.edge_start = sample_idx == 0;
            boundary_sample.geometry_shift_per_mm =
                sample_idx == 0 && vertex_miter ? *vertex_miter : inward;
            boundary_sample.geometry_shift_valid =
                sample_idx != 0 || vertex_miter.has_value();
            if (!finite_vec2(query.local_position_mm) ||
                !std::isfinite(query.distance_along_boundary_mm) ||
                !fill_world_position(context, query))
                throw_sampling_error(context, query, TextureMappingSampleError::InvalidQuery);

            Point top_query = point;
            if (use_top_centerline) {
                Vec2d reference;
                if (sample_idx == 0 && vertex_miter) {
                    reference = a.cast<double>() + *vertex_miter * top_offset_scaled;
                } else if (top_edge_domain) {
                    // Near convex corners a normal-offset sample can lie past
                    // the reference centerline join. Clamp it to that edge's
                    // miter domain, independently of the color's target inset.
                    const double along = std::clamp(length * t,
                        top_edge_domain->first, top_edge_domain->second);
                    reference = a.cast<double>() + Vec2d(dx / length, dy / length) * along +
                        inward * top_offset_scaled;
                } else {
                    // Degenerate reference joins retain the existing geometry
                    // fallback; they must not introduce a color-sampling error.
                    reference = point.cast<double>() +
                        boundary_sample.geometry_shift_per_mm * top_offset_scaled;
                }
                if (!checked_point(reference.x(), reference.y(), top_query))
                    return false;
            }
            const TextureMappingProtectionDecision decision =
                protection_decision(context, protection, query, top_query);
            if (decision == TextureMappingProtectionDecision::Invalid)
                throw_sampling_error(context, query, TextureMappingSampleError::CallbackFailure);

            float desired_inset_mm = 0.f;
            if (decision != TextureMappingProtectionDecision::Protect) {
                TextureMappingRgbSampleResult target;
                try {
                    target = rgb_sampler(query);
                } catch (const std::bad_alloc &) {
                    throw;
                } catch (const CanceledException &) {
                    throw;
                } catch (...) {
                    throw_sampling_error(context, query, TextureMappingSampleError::CallbackFailure);
                }
                if (target.outcome == TextureMappingSampleOutcome::Error)
                    throw_sampling_error(context, query, target.error);
                if (target.outcome == TextureMappingSampleOutcome::Hit) {
                    if (!finite_rgb(target.rgb))
                        throw_sampling_error(context, query, TextureMappingSampleError::NonFiniteColor);
                    const std::optional<float> requested_inset = evaluator.inset(query, target);
                    if (!requested_inset)
                        throw_sampling_error(context, query, TextureMappingSampleError::SolverFailed);
                    desired_inset_mm = *requested_inset;
                } else if (target.outcome != TextureMappingSampleOutcome::Miss) {
                    throw_sampling_error(context, query, TextureMappingSampleError::CallbackFailure);
                }
            }

            const std::optional<float> safe_inset = safe_inset_for_sample(source,
                                                                           erode_ladder,
                                                                           erode_step_mm,
                                                                           boundary_sample,
                                                                           desired_inset_mm,
                                                                           evaluator.maximum_inset_mm());
            if (!safe_inset)
                return false;
            boundary_sample.inset_mm = *safe_inset;
            boundary_sample.requested_inset_mm = desired_inset_mm;
            if (sample_idx == 0 && finite_sharp_corner) {
                // Query the color first, including all source/error checks.
                // Only geometry falls back: this finite sharp tip stays at its
                // original coordinate while nearby samples retain their colors.
                boundary_sample.inset_mm = 0.f;
                boundary_sample.geometry_shift_per_mm = Vec2d::Zero();
                boundary_sample.geometry_shift_valid = true;
            }
            samples.emplace_back(std::move(boundary_sample));
            ++total_sample_count;
        }
        distance_before_scaled += length;
    }

    if (samples.size() < 3)
        return false;

    // Dense edge-normal samples next to a corner may sit behind that corner's
    // miter join. They are not part of the reconstructed contour, so remove
    // them before they can artificially lower the join during smoothing.
    // Offset edges consumed by their neighboring joins are resolved later,
    // without reducing sampled insets or preventing complete hole sampling.
    // Invalid joins still reach the final geometry rejection after hole queries.
    (void)trim_boundary_samples_to_miter_domains(samples, context);
    // Color queries are complete. Exclude geometric samples which belong to
    // consumed edges or lie past their reconstructed joins from inset filters.
    // They remain available for validation and complete-sampling accounting.
    (void)mark_boundary_smoothing_domain(samples, context);
    std::vector<size_t> smoothing_indices;
    smoothing_indices.reserve(samples.size());
    for (size_t idx = 0; idx < samples.size(); ++idx)
        if (samples[idx].smoothing_active)
            smoothing_indices.emplace_back(idx);

    auto sample_distance_mm = [](const BoundarySample &lhs, const BoundarySample &rhs) {
        const double dx = double(lhs.query.local_point_scaled.x()) - double(rhs.query.local_point_scaled.x());
        const double dy = double(lhs.query.local_point_scaled.y()) - double(rhs.query.local_point_scaled.y());
        return unscale<double>(std::hypot(dx, dy));
    };

    auto smooth_insets = [&samples, &smoothing_indices, &sample_distance_mm, &context](double radius_mm) {
        if (smoothing_indices.size() < 3)
            return;
        radius_mm = std::clamp(radius_mm, 0.05, 1.5);
        std::vector<float> smoothed(smoothing_indices.size(), 0.f);
        for (size_t idx = 0; idx < smoothing_indices.size(); ++idx) {
            check_cancellation(context, idx);
            double weighted_sum = samples[smoothing_indices[idx]].inset_mm;
            double weight_sum = 1.0;
            double distance_mm = 0.0;
            for (size_t step = 1; step < smoothing_indices.size(); ++step) {
                check_cancellation(context, step);
                const size_t previous = (idx + smoothing_indices.size() - step) % smoothing_indices.size();
                const size_t next_previous = (previous + 1) % smoothing_indices.size();
                distance_mm += sample_distance_mm(samples[smoothing_indices[previous]], samples[smoothing_indices[next_previous]]);
                if (!std::isfinite(distance_mm) || distance_mm > radius_mm)
                    break;
                const double weight = 1.0 - distance_mm / radius_mm;
                weighted_sum += double(samples[smoothing_indices[previous]].inset_mm) * weight;
                weight_sum += weight;
            }
            distance_mm = 0.0;
            for (size_t step = 1; step < smoothing_indices.size(); ++step) {
                check_cancellation(context, step);
                const size_t next = (idx + step) % smoothing_indices.size();
                const size_t previous_next = next == 0 ? smoothing_indices.size() - 1 : next - 1;
                distance_mm += sample_distance_mm(samples[smoothing_indices[previous_next]], samples[smoothing_indices[next]]);
                if (!std::isfinite(distance_mm) || distance_mm > radius_mm)
                    break;
                const double weight = 1.0 - distance_mm / radius_mm;
                weighted_sum += double(samples[smoothing_indices[next]].inset_mm) * weight;
                weight_sum += weight;
            }
            const double averaged = weight_sum > 1e-9 ? weighted_sum / weight_sum : samples[smoothing_indices[idx]].inset_mm;
            smoothed[idx] = float(std::min<double>(samples[smoothing_indices[idx]].inset_mm, averaged));
        }
        for (size_t idx = 0; idx < smoothing_indices.size(); ++idx) {
            check_cancellation(context, idx);
            samples[smoothing_indices[idx]].inset_mm = smoothed[idx];
        }
    };

    smooth_insets(std::max(0.30, 1.15 * context.base_outer_width_mm));
    for (int pass = 0; pass < 4; ++pass) {
        for (size_t idx = 0; idx < smoothing_indices.size(); ++idx) {
            check_cancellation(context, idx);
            const size_t previous = idx == 0 ? smoothing_indices.size() - 1 : idx - 1;
            const double limit = sample_distance_mm(samples[smoothing_indices[idx]], samples[smoothing_indices[previous]]) * 0.35 + 0.015;
            if (!std::isfinite(limit))
                return false;
            if (samples[smoothing_indices[idx]].inset_mm > samples[smoothing_indices[previous]].inset_mm + limit)
                samples[smoothing_indices[idx]].inset_mm = float(samples[smoothing_indices[previous]].inset_mm + limit);
        }
        for (size_t idx = smoothing_indices.size(); idx-- > 0;) {
            check_cancellation(context, idx);
            const size_t next = (idx + 1) % smoothing_indices.size();
            const double limit = sample_distance_mm(samples[smoothing_indices[idx]], samples[smoothing_indices[next]]) * 0.35 + 0.015;
            if (!std::isfinite(limit))
                return false;
            if (samples[smoothing_indices[idx]].inset_mm > samples[smoothing_indices[next]].inset_mm + limit)
                samples[smoothing_indices[idx]].inset_mm = float(samples[smoothing_indices[next]].inset_mm + limit);
        }
    }
    smooth_insets(std::max(0.20, 0.45 * context.base_outer_width_mm));
    for (size_t idx = 0; idx < samples.size(); ++idx) {
        check_cancellation(context, idx);
        const BoundarySample &sample = samples[idx];
        if (!std::isfinite(sample.inset_mm) || sample.inset_mm < 0.f ||
            sample.inset_mm > evaluator.maximum_inset_mm() + 1e-6f ||
            !finite_vec2(sample.geometry_shift_per_mm))
            return false;
    }
    return true;
}

bool moved_polygon_from_samples(const std::vector<BoundarySample> &samples, Polygon &polygon,
                                const TextureMappingOffsetContext &context)
{
    polygon.points.clear();
    polygon.points.reserve(samples.size());

    std::vector<size_t> edge_starts;
    if (!collect_boundary_edge_starts(samples, edge_starts, context))
        return false;

    std::vector<BoundaryOffsetEdge> edges;
    if (!build_boundary_offset_edges(samples, edge_starts, edges, context))
        return false;
    const size_t edge_count = edge_starts.size();

    const auto append_distinct = [&polygon](const Point &point) {
        if (polygon.points.empty() || polygon.points.back() != point)
            polygon.points.emplace_back(point);
    };
    // Preserve each surviving edge's miter joins and only the normal samples
    // inside its updated interval. Samples were all queried before this local
    // geometric consumption; clipping still validates the complete candidate.
    const double projection_epsilon_scaled =
        std::max(scale_(kGeometryEpsilonMm), 1.0);
    for (size_t edge_idx = 0; edge_idx < edge_count; ++edge_idx) {
        check_cancellation(context, edge_idx);
        const BoundaryOffsetEdge &edge = edges[edge_idx];
        if (!edge.active)
            continue;
        const BoundaryEdgeDomain &domain = edge.domain;
        if (!boundary_edge_domain_valid(domain))
            return false;
        append_distinct(domain.start_join);
        const size_t start_idx = edge_starts[edge_idx];
        const size_t end_idx = edge_starts[(edge_idx + 1) % edge_count];
        size_t sample_idx = (start_idx + 1) % samples.size();
        while (sample_idx != end_idx) {
            check_cancellation(context, sample_idx);
            Point moved;
            if (!shifted_boundary_point(samples[sample_idx], moved))
                return false;
            const double projection =
                (moved.cast<double>() - domain.origin).dot(domain.tangent);
            if (!std::isfinite(projection))
                return false;
            if (samples[sample_idx].smoothing_active &&
                projection > domain.start_projection + projection_epsilon_scaled &&
                projection < domain.end_projection - projection_epsilon_scaled)
                append_distinct(moved);
            sample_idx = (sample_idx + 1) % samples.size();
        }
    }

    if (polygon.points.size() > 1 && polygon.points.front() == polygon.points.back())
        polygon.points.pop_back();
    remove_same_neighbor(polygon);
    return polygon.points.size() >= 3;
}

bool result_geometry_and_range_valid(const ExPolygon &source, const ExPolygons &result)
{
    if (result.empty())
        return false;
    // Simplification and clipping may split an inset contour into multiple
    // printable regions, as in ImageMap. Validate every resulting region;
    // a change in region or hole count alone must not erase the whole layer's
    // color modulation. Clipping already preserves the source material boundary.
    for (const ExPolygon &output : result) {
        if (!output.is_valid() || output.empty() || !std::isfinite(output.area()) || output.area() <= 0.0)
            return false;
        for (const Point &point : output.contour.points)
            if (!expolygon_contains_with_integer_rounding(source, point))
                return false;
        for (const Polygon &hole : output.holes) {
            if (!hole.is_valid() || hole.is_counter_clockwise())
                return false;
            for (const Point &point : hole.points)
                if (!expolygon_contains_with_integer_rounding(source, point))
                    return false;
        }
    }
    return true;
}

bool normalize_clipped_result(const ExPolygon &source, ExPolygons &result,
                              const TextureMappingOffsetContext &context)
{
    if (result_geometry_and_range_valid(source, result))
        return true;

    // Integer boolean joins may leave a near-collinear, backtracking spike.
    // Remove it from the affected ring, rather than accepting an outside point
    // or discarding modulation on the entire surface. Keep the range tolerance.
    constexpr double cleanup_distance_scaled = 2.0;
    ExPolygons cleaned = result;
    double affected_length_scaled = 0.0;
    const auto clean_ring = [&](Polygon &ring) {
        if (std::all_of(ring.points.begin(), ring.points.end(), [&source](const Point &point) {
                return expolygon_contains_with_integer_rounding(source, point);
            }))
            return;
        affected_length_scaled += boundary_length_scaled(ring);
        ClipperLib::CleanPolygon(ring.points, cleanup_distance_scaled);
    };
    try {
        for (ExPolygon &output : cleaned) {
            check_cancellation(context);
            if (!output.is_valid() || output.empty() || !std::isfinite(output.area()) || output.area() <= 0.0)
                return false;
            clean_ring(output.contour);
            for (Polygon &hole : output.holes) {
                if (!hole.is_valid() || hole.is_counter_clockwise())
                    return false;
                clean_ring(hole);
            }
        }
        if (!std::isfinite(affected_length_scaled) || affected_length_scaled <= 0.0)
            return false;
        cleaned = intersection_ex(cleaned, ExPolygons{ source });
        remove_same_neighbor(cleaned);
        if (!result_geometry_and_range_valid(source, cleaned))
            return false;
        // Bound the actual edit by a strip only two integer units wide on
        // each side of the affected boundary. Substantial geometry loss must
        // still reject the candidate, even if its cleaned points are inside.
        const double changed_area = area(diff_ex(result, cleaned)) + area(diff_ex(cleaned, result));
        const double maximum_changed_area = 2.0 * cleanup_distance_scaled * affected_length_scaled;
        if (!std::isfinite(changed_area) || changed_area < 0.0 ||
            changed_area > maximum_changed_area)
            return false;
    } catch (const CanceledException &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (...) {
        return false;
    }
    result = std::move(cleaned);
    return true;
}

TextureMappingExPolygonResult fallback_result(const ExPolygon &source,
                                              TextureMappingGeometryOutcome outcome,
                                              size_t sampled_point_count)
{
    TextureMappingExPolygonResult result;
    result.expolygons.emplace_back(source);
    result.report.outcome = outcome;
    result.report.input_surface_count = 1;
    result.report.fallback_surface_count = 1;
    result.report.sampled_point_count = sampled_point_count;
    return result;
}

TextureMappingExPolygonResult unchanged_result(const ExPolygon &source, size_t sampled_point_count)
{
    TextureMappingExPolygonResult result;
    result.expolygons.emplace_back(source);
    result.report.outcome = TextureMappingGeometryOutcome::Unchanged;
    result.report.input_surface_count = 1;
    result.report.unchanged_surface_count = 1;
    result.report.sampled_point_count = sampled_point_count;
    return result;
}

struct ThinRegionRecovery {
    ExPolygons material;
    bool entire_source { false };
};

ThinRegionRecovery prepare_thin_region_recovery(const ExPolygon &source,
                                                 const ExPolygons &candidate,
                                                 double guard_distance_mm,
                                                 double maximum_effective_inset_mm)
{
    ThinRegionRecovery recovery;
    const double radius_scaled = scale_(guard_distance_mm + maximum_effective_inset_mm);
    const double recovery_radius_scaled = scale_(2.0 * guard_distance_mm + maximum_effective_inset_mm);
    if (!std::isfinite(radius_scaled) || radius_scaled <= 0.0 ||
        radius_scaled > double(std::numeric_limits<float>::max()) ||
        !std::isfinite(recovery_radius_scaled) || recovery_radius_scaled <= 0.0 ||
        recovery_radius_scaled > double(std::numeric_limits<float>::max()))
        return recovery;
    const float guard = float(scale_(guard_distance_mm));
    const float radius = float(radius_scaled);
    const double arc_tolerance = std::max(scale_(0.25 * kMinimumSimplifyToleranceMm), 1.0);
    const ExPolygons source_material { source };
    const ExPolygons source_centers = offset_ex(source_material, -guard);
    const ExPolygons candidate_centers = offset_ex(candidate, -guard);
    const ExPolygons wide_material = opening_ex(source_material, radius, ClipperLib::jtMiter, DefaultMiterLimit);
    if (wide_material.empty()) {
        // A narrow island that still has a printable candidate needs no repair.
        // Islands too small for Wmax remain available to native nominal flow.
        if (candidate_centers.empty() && !diff_ex(source_material, candidate).empty()) {
            recovery.material = source_material;
            recovery.entire_source = true;
        }
        return recovery;
    }
    if (source_centers.empty())
        return recovery;
    ExPolygons thin_material = diff_ex(source_material, wide_material);
    if (thin_material.empty())
        return recovery;
    thin_material = opening_ex(thin_material,
        float(std::max(scale_(kMinimumSimplifyToleranceMm), 1.0)), ClipperLib::jtRound, arc_tolerance);
    if (thin_material.empty())
        return recovery;
    // Opening alone also finds unprintable surface roughness. Restore only
    // vulnerable source centers actually lost by this sampled candidate.
    const ExPolygons lost_centers = diff_ex(intersection_ex(source_centers, thin_material),
                                            candidate_centers);
    if (lost_centers.empty())
        return recovery;
    recovery.material = intersection_ex(offset_ex(lost_centers, float(recovery_radius_scaled),
        ClipperLib::jtRound, arc_tolerance), source_material);
    recovery.entire_source = !recovery.material.empty() &&
        diff_ex(source_material, recovery.material).empty();
    return recovery;
}

TextureMappingExPolygonResult modulate_expolygon(
    const ExPolygon                   &source,
    const TextureMappingOffsetContext &context,
    SidewallEvaluator                 &evaluator,
    const TextureMappingRgbSampler    &rgb_sampler,
    const TextureMappingProtection    &protection)
{
    check_cancellation(context);
    if (source.empty() || !source.is_valid() || source.contour.points.size() < 3)
        throw_v2_pre_sampling_geometry_error(
            context, "source validation", "source ExPolygon is empty or invalid");
    const double source_area = source.area();
    if (!std::isfinite(source_area) || source_area <= 0.0)
        throw_v2_pre_sampling_geometry_error(
            context, "source validation", "source ExPolygon area is not finite and positive");
    ThinRegionRecovery thin_recovery;
    if (context.inherited_thin_recovery != nullptr && !context.inherited_thin_recovery->empty()) {
        try {
            thin_recovery.material = intersection_ex(*context.inherited_thin_recovery, ExPolygons{ source });
        } catch (const CanceledException &) {
            throw;
        } catch (const std::bad_alloc &) {
            throw;
        } catch (...) {
            return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, 0);
        }
    }
    if (evaluator.maximum_inset_mm() <= 1e-7f)
        return unchanged_result(source, 0);

    float erode_step_mm = 0.f;
    std::vector<ExPolygons> erode_ladder;
    try {
        erode_ladder = build_erode_ladder(source, evaluator.maximum_inset_mm(), erode_step_mm);
    } catch (const CanceledException &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (const SlicingError &) {
        throw;
    } catch (const std::exception &error) {
        throw_v2_pre_sampling_geometry_error(
            context, "erode-ladder construction", error.what());
    } catch (...) {
        throw_v2_pre_sampling_geometry_error(
            context, "erode-ladder construction", "unknown geometry exception");
    }
    if (erode_ladder.empty())
        throw_v2_pre_sampling_geometry_error(
            context, "erode-ladder construction", "erode ladder is empty");

    size_t total_sample_count = 0;
    std::vector<BoundarySample> contour_samples;
    const auto sample_boundary = [&](const Polygon &boundary, TextureMappingBoundaryKind kind,
                                     size_t index, std::vector<BoundarySample> &samples) {
        if (!sample_polygon_boundary(boundary, kind, index, source, erode_ladder, erode_step_mm,
                                     context, evaluator, rgb_sampler, protection, total_sample_count, samples))
            throw_v2_pre_sampling_geometry_error(context, "boundary sampling",
                kind == TextureMappingBoundaryKind::Contour ?
                    "contour preparation failed before complete sampling" :
                    "hole preparation failed before complete sampling");
    };
    sample_boundary(source.contour, TextureMappingBoundaryKind::Contour, 0, contour_samples);
    std::vector<std::vector<BoundarySample>> hole_samples(source.holes.size());
    for (size_t hole_idx = 0; hole_idx < source.holes.size(); ++hole_idx)
        sample_boundary(source.holes[hole_idx], TextureMappingBoundaryKind::Hole,
                        hole_idx + 1, hole_samples[hole_idx]);

    bool has_meaningful_inset = std::any_of(contour_samples.begin(), contour_samples.end(),
        [](const BoundarySample &sample) { return sample.inset_mm > kMeaningfulInsetMm; });
    for (const std::vector<BoundarySample> &samples : hole_samples)
        has_meaningful_inset = has_meaningful_inset ||
            std::any_of(samples.begin(), samples.end(),
                [](const BoundarySample &sample) { return sample.inset_mm > kMeaningfulInsetMm; });
    if (!has_meaningful_inset)
        return unchanged_result(source, total_sample_count);

    ExPolygon moved;
    if (!moved_polygon_from_samples(contour_samples, moved.contour, context))
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
    moved.contour.make_counter_clockwise();
    moved.holes.reserve(hole_samples.size());
    for (const std::vector<BoundarySample> &samples : hole_samples) {
        Polygon hole;
        if (!moved_polygon_from_samples(samples, hole, context))
            return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
        hole.make_clockwise();
        moved.holes.emplace_back(std::move(hole));
    }
    if (!moved.is_valid())
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);

    const double tolerance_scaled = std::max(scale_(kMinimumSimplifyToleranceMm), 1.0);
    ExPolygons simplified;
    ExPolygons clipped;
    try {
        check_cancellation(context);
        simplified = moved.simplify(tolerance_scaled);
        if (simplified.empty())
            return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
        check_cancellation(context);
        clipped = intersection_ex(simplified, ExPolygons{ source });
        check_cancellation(context);
    } catch (const CanceledException &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (...) {
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
    }
    if (clipped.empty())
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
    remove_same_neighbor(clipped);

    if (context.printable_guard_distance_mm.has_value()) {
        double maximum_effective_inset_mm = 0.0;
        const auto observe_insets = [&](const std::vector<BoundarySample> &samples) {
            for (const BoundarySample &sample : samples)
                maximum_effective_inset_mm = std::max(maximum_effective_inset_mm, double(sample.inset_mm));
        };
        observe_insets(contour_samples);
        for (const auto &samples : hole_samples)
            observe_insets(samples);
        if (maximum_effective_inset_mm > kMeaningfulInsetMm) {
            try {
                ThinRegionRecovery local_recovery = prepare_thin_region_recovery(source, clipped,
                    *context.printable_guard_distance_mm, maximum_effective_inset_mm);
                thin_recovery.entire_source = local_recovery.entire_source;
                if (thin_recovery.material.empty())
                    thin_recovery.material = std::move(local_recovery.material);
                else if (!local_recovery.material.empty())
                    thin_recovery.material = union_ex(thin_recovery.material, local_recovery.material);
            } catch (const CanceledException &) {
                throw;
            } catch (const std::bad_alloc &) {
                throw;
            } catch (...) {
                return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
            }
        }
    }
    if (!normalize_clipped_result(source, clipped, context))
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
    const ExPolygons candidate = clipped;
    const double clipped_area = area(clipped);
    if (!std::isfinite(clipped_area) ||
        (clipped_area <= source_area * kMinimumRemainingAreaRatio && !thin_recovery.entire_source) ||
        clipped_area > source_area * kMaximumRemainingAreaRatio)
        return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);

    // Only a detected whole-island printability loss may override the small
    // candidate area check. Incoming support cannot rescue an invalid candidate.
    ExPolygons repair_additions;
    if (!thin_recovery.material.empty()) {
        try {
            clipped = intersection_ex(union_ex(clipped, thin_recovery.material), ExPolygons{ source });
            remove_same_neighbor(clipped);
            if (clipped.size() > candidate.size() && context.printable_guard_distance_mm &&
                context.inherited_thin_recovery != nullptr) {
                // Actual upper-layer additions may be two skins separated by
                // material that its candidate already provided. If a different
                // lower candidate lacks that middle strip, reconnect only the
                // new support component, without growing an inherited mask.
                const ExPolygons missing_support = diff_ex(intersection_ex(
                    *context.inherited_thin_recovery, ExPolygons{ source }), candidate);
                if (!missing_support.empty()) {
                    check_cancellation(context);
                    const float guard = float(scale_(*context.printable_guard_distance_mm));
                    const ExPolygons connected = intersection_ex(closing_ex(clipped, guard,
                        ClipperLib::jtMiter, DefaultMiterLimit), ExPolygons{ source });
                    ExPolygons connections = intersection_ex(diff_ex(connected, clipped),
                        offset_ex(missing_support, guard, ClipperLib::jtRound));
                    if (!connections.empty()) {
                        clipped = intersection_ex(union_ex(clipped, connections), ExPolygons{ source });
                        remove_same_neighbor(clipped);
                    }
                }
            }
            if (!normalize_clipped_result(source, clipped, context))
                return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
            const double recovered_area = area(clipped);
            if (!std::isfinite(recovered_area) ||
                recovered_area <= source_area * kMinimumRemainingAreaRatio ||
                recovered_area > source_area * kMaximumRemainingAreaRatio)
                return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
            // Propagate the actual repair, not its full preparation mask. A
            // lower candidate that already contains it ends this obligation.
            repair_additions = diff_ex(clipped, candidate);
        } catch (const CanceledException &) {
            throw;
        } catch (const std::bad_alloc &) {
            throw;
        } catch (...) {
            return fallback_result(source, TextureMappingGeometryOutcome::GeometryRejected, total_sample_count);
        }
    }
    check_cancellation(context);
    TextureMappingExPolygonResult result;
    result.expolygons = std::move(clipped);
    result.report.outcome = result.expolygons.size() == 1 && result.expolygons.front() == source ?
        TextureMappingGeometryOutcome::Unchanged : TextureMappingGeometryOutcome::Modulated;
    result.report.input_surface_count = 1;
    result.report.sampled_point_count = total_sample_count;
    result.report.recovered_surface_count = repair_additions.empty() ? 0 : 1;
    result.thin_recovery_material = std::move(repair_additions);
    if (result.report.outcome == TextureMappingGeometryOutcome::Modulated)
        result.report.modulated_surface_count = 1;
    else
        result.report.unchanged_surface_count = 1;
    return result;
}

} // namespace

struct TextureMappingMaterialWeightResolver::Impl {
    static TextureMappingOffsetContext owned_context(
        const TextureMappingOffsetContext &source, TextureMappingCandidateSetCache &cache)
    {
        TextureMappingOffsetContext result = source;
        // Borrow an export-phase cache only while preparing shared immutable
        // candidates. SidewallEvaluator retains ownership of the selected set.
        result.candidate_set_cache = source.candidate_set_cache != nullptr ?
            source.candidate_set_cache : &cache;
        // Weight resolution does not query path/world coordinates. Do not keep
        // integration callbacks that may capture a shorter-lived caller.
        result.local_to_world = {};
        result.throw_if_canceled = {};
        // Geometry-only borrowed data must not outlive its synchronous call.
        result.inherited_thin_recovery = nullptr;
        return result;
    }

    explicit Impl(const TextureMappingOffsetContext &source)
        : context(owned_context(source, candidate_cache)), evaluator(context)
    {
        // All later solves use retained candidate ownership and local caches.
        // Neither integration-owned pointer may outlive construction here.
        context.candidate_set_cache = nullptr;
        context.mix_predictor = nullptr;
    }

    TextureMappingCandidateSetCache candidate_cache;
    TextureMappingOffsetContext context;
    SidewallEvaluator evaluator;
};

TextureMappingMaterialWeightResolver::TextureMappingMaterialWeightResolver(
    const TextureMappingOffsetContext &context)
    : m_impl(std::make_unique<Impl>(context))
{
}

TextureMappingMaterialWeightResolver::~TextureMappingMaterialWeightResolver() = default;
TextureMappingMaterialWeightResolver::TextureMappingMaterialWeightResolver(
    TextureMappingMaterialWeightResolver &&) noexcept = default;
TextureMappingMaterialWeightResolver &TextureMappingMaterialWeightResolver::operator=(
    TextureMappingMaterialWeightResolver &&) noexcept = default;

bool TextureMappingMaterialWeightResolver::valid() const noexcept
{
    return m_impl != nullptr && m_impl->evaluator.valid();
}

TextureMappingRgbSampleResult TextureMappingMaterialWeightResolver::resolve(
    const TextureMappingRgbSampleResult &sample) const
{
    if (sample.outcome != TextureMappingSampleOutcome::Hit)
        return sample;
    if (m_impl != nullptr && m_impl->context.component_colors.size() == 1) {
        if (!valid())
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
        if (sample.raw_channels == 0 && sample.component_channels == 0 && !finite_rgb(sample.rgb))
            return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
        return TextureMappingRgbSampleResult::component_hit({{1.f, 0.f, 0.f, 0.f}}, 1);
    }
    if (sample.raw_channels != 0 || sample.component_channels != 0)
        return sample;
    if (!valid())
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SamplerNotReady);
    if (m_impl->context.solver_options.dithering_enabled)
        return sample;
    if (!finite_rgb(sample.rgb))
        return TextureMappingRgbSampleResult::failure(TextureMappingSampleError::NonFiniteColor);
    const auto weights = m_impl->evaluator.component_weights(sample.rgb);
    return weights ? TextureMappingRgbSampleResult::component_hit(
        *weights, uint8_t(m_impl->context.component_colors.size())) :
        TextureMappingRgbSampleResult::failure(TextureMappingSampleError::SolverFailed);
}

float TextureMappingRawVisibilityCalibration::apply(float raw_visibility) const noexcept
{
    if (!std::isfinite(raw_visibility))
        return std::numeric_limits<float>::quiet_NaN();
    const float calibrated = clamp01(clamp01(raw_visibility) *
                                     std::clamp(td_width_factor, 0.f, 2.f));
    return clamp01(minimum_component_visibility +
                   calibrated * component_strength * (1.f - minimum_component_visibility));
}

std::optional<TextureMappingRawVisibilityCalibration> texture_mapping_raw_visibility_calibration(
    const TextureMappingOffsetContext &context) noexcept
{
    const size_t count = context.component_colors.size();
    const size_t active = context.active_component_index;
    const TextureMappingSidewallOptions &options = context.sidewall_options;
    if (count < 1 || count > 4 || active >= count ||
        (context.previous_component_index && *context.previous_component_index >= count) ||
        (options.td_calibration_mode != TextureMappingTDCalibrationMode::None &&
         options.td_calibration_mode != TextureMappingTDCalibrationMode::Absolute &&
         options.td_calibration_mode != TextureMappingTDCalibrationMode::Neighbor))
        return std::nullopt;
    const auto valid_size = [count](const std::vector<float> &values) {
        return values.empty() || values.size() == count;
    };
    if (!valid_size(options.component_strength_pct) ||
        !valid_size(options.component_minimum_offset_pct) ||
        !valid_size(options.component_transmission_distances_mm) ||
        std::any_of(context.component_colors.begin(), context.component_colors.end(),
                    [](const SolverColorRGB &rgb) {
                        return !finite_rgb(rgb) ||
                            std::any_of(rgb.begin(), rgb.end(),
                                        [](float value) { return value < 0.f || value > 1.f; });
                    }) ||
        std::any_of(options.component_strength_pct.begin(), options.component_strength_pct.end(),
                    [](float value) { return !std::isfinite(value) || value < 0.f || value > 100.f; }) ||
        std::any_of(options.component_minimum_offset_pct.begin(), options.component_minimum_offset_pct.end(),
                    [](float value) { return !std::isfinite(value) || value < 0.f || value > 100.f; }) ||
        std::any_of(options.component_transmission_distances_mm.begin(),
                    options.component_transmission_distances_mm.end(),
                    [](float value) {
                        return !std::isfinite(value) || value < 0.f || value > 50.f ||
                               (value > 0.f && value < 0.01f);
                    }))
        return std::nullopt;
    // Calibration cannot hide the only printable material. Stale multi-channel
    // raw controls are ignored by the singleton inset and weight resolver.
    if (count == 1)
        return TextureMappingRawVisibilityCalibration{1.f, 0.f, 1.f};
    const float td_factor = transmission_distance_width_factor(context);
    if (!std::isfinite(td_factor))
        return std::nullopt;
    return TextureMappingRawVisibilityCalibration{
        td_factor, options.component_strength_factor(active),
        options.component_minimum_offset_factor(active)
    };
}

std::shared_ptr<const ColorSolverCandidateSet> TextureMappingCandidateSetCache::resolve(
    const std::vector<SolverColorRGB> &component_colors,
    MixModel                           mix_model)
{
    const auto found = std::find_if(m_entries.begin(), m_entries.end(),
        [&component_colors, mix_model](const Entry &entry) {
            return entry.mix_model == mix_model && entry.component_colors == component_colors;
        });
    if (found != m_entries.end())
        return found->candidates;

    auto candidates = std::make_shared<const ColorSolverCandidateSet>(
        build_color_solver_candidates(component_colors, mix_model));
    m_entries.push_back({ component_colors, mix_model, candidates });
    return candidates;
}

ColorSolverResult TextureMappingCandidateSetCache::solve_closest_mix(
    const std::shared_ptr<const ColorSolverCandidateSet> &candidates,
    const SolverColorRGB                                &target_rgb,
    ColorMetric                                          metric)
{
    if (candidates == nullptr)
        return {};
    if (m_last_candidates.get() == candidates.get() && m_last_metric == metric &&
        std::memcmp(m_last_target_rgb.data(), target_rgb.data(),
                    target_rgb.size() * sizeof(float)) == 0)
        return m_last_result;

    ColorSolverResult result = solve_color_solver_closest_mix(*candidates, target_rgb, metric);
    m_last_result = std::move(result);
    m_last_candidates = candidates;
    m_last_metric = metric;
    m_last_target_rgb = target_rgb;
    return m_last_result;
}

std::optional<float> texture_mapping_active_component_visibility(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const SolverColorRGB              &target_rgb)
{
    SidewallEvaluator evaluator(context);
    TextureMappingSurfaceSample resolved_sample = sample;
    if (!resolved_sample.world_position_mm && !fill_world_position(context, resolved_sample))
        return std::nullopt;
    return evaluator.visibility(resolved_sample, target_rgb);
}

std::optional<float> texture_mapping_surface_inset_mm(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const SolverColorRGB              &target_rgb)
{
    SidewallEvaluator evaluator(context);
    TextureMappingSurfaceSample resolved_sample = sample;
    if (!resolved_sample.world_position_mm && !fill_world_position(context, resolved_sample))
        return std::nullopt;
    return evaluator.inset(resolved_sample, target_rgb);
}

std::optional<float> texture_mapping_surface_inset_mm(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const TextureMappingRgbSampleResult &target)
{
    SidewallEvaluator evaluator(context);
    TextureMappingSurfaceSample resolved_sample = sample;
    if (!resolved_sample.world_position_mm && !fill_world_position(context, resolved_sample))
        return std::nullopt;
    return evaluator.inset(resolved_sample, target);
}

TextureMappingExPolygonResult texture_mapping_modulate_expolygon_perimeter_path_v2(
    const ExPolygon                   &source,
    const TextureMappingOffsetContext &context,
    const TextureMappingRgbSampler    &rgb_sampler,
    const TextureMappingProtection    &protection)
{
    if (context.mode != TextureMappingSidewallExecutionMode::PerimeterPathV2)
        return fallback_result(source, TextureMappingGeometryOutcome::ReservedMode, 0);
    if (!rgb_sampler || !valid_protection(protection))
        return fallback_result(source, TextureMappingGeometryOutcome::InvalidContext, 0);

    SidewallEvaluator evaluator(context);
    if (!evaluator.valid())
        return fallback_result(source, TextureMappingGeometryOutcome::InvalidContext, 0);
    return modulate_expolygon(source, context, evaluator, rgb_sampler, protection);
}

TextureMappingSurfaceCollectionResult texture_mapping_modulate_surfaces_perimeter_path_v2(
    const SurfaceCollection            &source,
    const TextureMappingOffsetContext  &context,
    const TextureMappingRgbSampler     &rgb_sampler,
    const TextureMappingProtection     &protection)
{
    TextureMappingSurfaceCollectionResult result;
    result.report.input_surface_count = source.surfaces.size();
    result.surfaces.surfaces.reserve(source.surfaces.size());
    if (source.surfaces.empty()) {
        result.report.outcome = TextureMappingGeometryOutcome::Unchanged;
        return result;
    }

    if (context.mode != TextureMappingSidewallExecutionMode::PerimeterPathV2 ||
        !rgb_sampler || !valid_protection(protection)) {
        result.surfaces = source;
        result.report.outcome = context.mode != TextureMappingSidewallExecutionMode::PerimeterPathV2 ?
            TextureMappingGeometryOutcome::ReservedMode : TextureMappingGeometryOutcome::InvalidContext;
        result.report.fallback_surface_count = source.surfaces.size();
        return result;
    }

    SidewallEvaluator evaluator(context);
    if (!evaluator.valid()) {
        result.surfaces = source;
        result.report.outcome = TextureMappingGeometryOutcome::InvalidContext;
        result.report.fallback_surface_count = source.surfaces.size();
        return result;
    }

    TextureMappingGeometryOutcome first_fallback = TextureMappingGeometryOutcome::Unchanged;
    for (const Surface &surface : source.surfaces) {
        TextureMappingExPolygonResult surface_result =
            modulate_expolygon(surface.expolygon, context, evaluator, rgb_sampler, protection);
        result.report.sampled_point_count += surface_result.report.sampled_point_count;
        result.report.recovered_surface_count += surface_result.report.recovered_surface_count;
        // Each mask is clipped to its original source material, so collection
        // propagation retains source holes and never invents fallback material.
        for (ExPolygon &material : surface_result.thin_recovery_material)
            result.thin_recovery_material.emplace_back(std::move(material));
        if (surface_result.report.fallback_surface_count != 0) {
            result.surfaces.surfaces.emplace_back(surface);
            ++result.report.fallback_surface_count;
            if (first_fallback == TextureMappingGeometryOutcome::Unchanged)
                first_fallback = surface_result.report.outcome;
            continue;
        }
        if (surface_result.report.outcome == TextureMappingGeometryOutcome::Unchanged) {
            result.surfaces.surfaces.emplace_back(surface);
            ++result.report.unchanged_surface_count;
            continue;
        }
        for (const ExPolygon &expolygon : surface_result.expolygons)
            result.surfaces.surfaces.emplace_back(surface, expolygon);
        ++result.report.modulated_surface_count;
    }

    if (result.report.fallback_surface_count != 0)
        result.report.outcome = first_fallback;
    else if (result.report.modulated_surface_count != 0)
        result.report.outcome = TextureMappingGeometryOutcome::Modulated;
    else
        result.report.outcome = TextureMappingGeometryOutcome::Unchanged;
    return result;
}

} // namespace Slic3r
