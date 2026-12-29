#ifndef slic3r_SurfaceColorPreviewColor_hpp_
#define slic3r_SurfaceColorPreviewColor_hpp_

#include "libslic3r/Color.hpp"
#include "libslic3r/TextureMappingOffset.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Slic3r {

struct SurfaceColorPreviewSpecification
{
    bool                          ready { false };
    bool                          simulate_result_colors { false };
    bool                          simulation_parameters_valid { false };
    bool                          object_bound_target_colors { false };
    std::optional<SolverColorRGB> base_target_rgb;
    unsigned int                  default_base_runtime_id { 1 };
    uint64_t                      signature { 0 };
    TextureMappingSolverOptions   solver_options;
    TextureMappingSidewallOptions sidewall_options;
    std::vector<SolverColorRGB>   component_colors;
    double                        base_outer_width_mm { 0.0 };
    double                        layer_height_mm { 0.0 };
    double                        global_strength { 0.0 };
    double                        maximum_outer_width_mm { 0.0 };
    double                        minimum_outer_width_mm { 0.0 };
    Vec2d                         bayer_origin_local_mm { Vec2d::Zero() };
};

// One evaluator belongs to one CPU preview build. It owns an immutable snapshot
// of the settings and caches only colors computed from that snapshot.
class SurfaceColorPreviewColorEvaluator
{
public:
    explicit SurfaceColorPreviewColorEvaluator(const SurfaceColorPreviewSpecification &specification)
        : m_specification(specification)
    {
        if (!m_specification.simulate_result_colors || m_specification.component_colors.size() == 1)
            return;

        m_context.mode =
            m_specification.sidewall_options.modulation_mode == TextureMappingModulationMode::PerimeterPathV2 ?
                TextureMappingSidewallExecutionMode::PerimeterPathV2 : TextureMappingSidewallExecutionMode::LineWidth;
        m_context.sidewall_options = m_specification.sidewall_options;
        m_context.solver_options = m_specification.solver_options;
        m_context.component_colors = m_specification.component_colors;
        m_context.base_outer_width_mm = m_specification.base_outer_width_mm;
        m_context.layer_height_mm = m_specification.layer_height_mm;
        m_context.global_strength = m_specification.global_strength;
        m_context.maximum_outer_width_mm = m_specification.maximum_outer_width_mm;
        m_context.minimum_outer_width_mm = m_specification.minimum_outer_width_mm;
        m_context.candidate_set_cache = &m_candidate_cache;
        if (m_specification.solver_options.dithering_enabled) {
            TextureMappingOrderedBayerOptions bayer;
            bayer.coordinate_space = TextureMappingBayerCoordinateSpace::LocalXY;
            bayer.cell_size_mm =
                double(m_specification.sidewall_options.sampling_resolution_mm) *
                (m_specification.sidewall_options.high_resolution_sampling ? 0.5 : 1.0);
            bayer.origin_x_mm = m_specification.bayer_origin_local_mm.x();
            bayer.origin_y_mm = m_specification.bayer_origin_local_mm.y();
            bayer.phase_x = 0;
            bayer.phase_y = 0;
            bayer.advance_y_with_layer = false;
            m_context.ordered_bayer = bayer;
        }

        const size_t component_count = m_specification.component_colors.size();
        if (component_count >= 2 && component_count <= 4) {
            m_raw_calibrations.reserve(component_count);
            for (size_t index = 0; index < component_count; ++index) {
                m_context.active_component_index = index;
                m_context.previous_component_index.reset();
                if (m_specification.sidewall_options.td_calibration_mode ==
                        TextureMappingTDCalibrationMode::Neighbor && index > 0)
                    m_context.previous_component_index = index - 1;
                const auto calibration = texture_mapping_raw_visibility_calibration(m_context);
                if (!calibration) {
                    m_raw_calibrations.clear();
                    break;
                }
                m_raw_calibrations.push_back(*calibration);
            }
        }
    }

    // The context points at this evaluator's candidate cache.
    SurfaceColorPreviewColorEvaluator(const SurfaceColorPreviewColorEvaluator &) = delete;
    SurfaceColorPreviewColorEvaluator &operator=(const SurfaceColorPreviewColorEvaluator &) = delete;
    SurfaceColorPreviewColorEvaluator(SurfaceColorPreviewColorEvaluator &&) = delete;
    SurfaceColorPreviewColorEvaluator &operator=(SurfaceColorPreviewColorEvaluator &&) = delete;

    std::optional<ColorRGBA> color(const ColorRGBA &target, const Vec3f &local_position)
    {
        if (!m_specification.simulate_result_colors)
            return target;
        if (!std::isfinite(target.r()) || !std::isfinite(target.g()) || !std::isfinite(target.b()))
            return std::nullopt;
        if (m_specification.component_colors.size() == 1)
            return single_component_color();
        if (!m_specification.simulation_parameters_valid)
            return std::nullopt;

        const auto to_byte = [](float value) {
            return uint64_t(std::lround(std::clamp(value, 0.f, 1.f) * 255.f));
        };
        uint64_t key = (to_byte(target.r()) << 16) | (to_byte(target.g()) << 8) | to_byte(target.b());
        const auto cell = dither_cell(local_position);
        if (!cell)
            return std::nullopt;
        if (m_specification.solver_options.dithering_enabled)
            key |= bayer_phase_key((*cell)[0], (*cell)[1]);
        const auto found = m_color_cache.find(key);
        if (found != m_color_cache.end())
            return found->second;

        try {
            std::vector<float> visibility_weights;
            visibility_weights.reserve(m_specification.component_colors.size());
            // Prepare has no sliced layer schedule. Simulate the first complete
            // zone cycle: component i is active on layer i; Neighbor sees i-1,
            // while the first component has a neutral previous-layer multiplier.
            for (size_t component_index = 0; component_index < m_specification.component_colors.size(); ++component_index) {
                m_context.active_component_index = component_index;
                m_context.layer_index = component_index;
                m_context.previous_component_index.reset();
                if (m_specification.sidewall_options.td_calibration_mode == TextureMappingTDCalibrationMode::Neighbor &&
                    component_index > 0)
                    m_context.previous_component_index = component_index - 1;

                TextureMappingSurfaceSample sample;
                sample.local_position_mm = Vec2d(double(local_position.x()), double(local_position.y()));
                sample.layer_index = component_index;
                const auto visibility = texture_mapping_active_component_visibility(
                    m_context, sample, SolverColorRGB { { target.r(), target.g(), target.b() } });
                if (!visibility || !std::isfinite(*visibility))
                    return std::nullopt;

                visibility_weights.emplace_back(preview_visibility(*visibility));
            }
            if (visibility_weights.size() != m_specification.component_colors.size())
                return std::nullopt;

            // A zero-total sample is valid; both backends select the first component.
            const SolverColorRGB simulated = generic_color_mix_predictor().predict(
                m_specification.component_colors, visibility_weights, m_specification.solver_options.mix_model);
            if (!std::all_of(simulated.begin(), simulated.end(), [](float value) { return std::isfinite(value); }))
                return std::nullopt;

            const ColorRGBA result(std::clamp(simulated[0], 0.f, 1.f),
                                   std::clamp(simulated[1], 0.f, 1.f),
                                   std::clamp(simulated[2], 0.f, 1.f), 1.f);
            if (m_color_cache.size() >= kMaximumCachedColors)
                m_color_cache.clear();
            m_color_cache.emplace(key, result);
            return result;
        } catch (...) {
            // Never disguise a failed simulation as the original texture color.
            return std::nullopt;
        }
    }

    // Atlas bytes already select component visibility. Predict their mixture
    // directly; interpreting the first three controls as target RGB would run
    // the inverse solver again and lose the fourth component.
    std::optional<ColorRGBA> color_raw(const uint8_t *controls, size_t channels)
    {
        if (m_specification.simulate_result_colors && m_specification.component_colors.size() == 1) {
            if (controls == nullptr || channels == 0 || channels > 4)
                return std::nullopt;
            return single_component_color();
        }
        if (!m_specification.simulate_result_colors || controls == nullptr ||
            channels != m_specification.component_colors.size() ||
            m_raw_calibrations.size() != channels)
            return std::nullopt;

        uint32_t key = 0;
        for (size_t index = 0; index < channels; ++index)
            key |= uint32_t(controls[index]) << (8 * index);
        if (m_last_raw_color && m_last_raw_key == key)
            return m_last_raw_color;
        const auto found = m_raw_color_cache.find(key);
        if (found != m_raw_color_cache.end()) {
            m_last_raw_key = key;
            m_last_raw_color = found->second;
            return found->second;
        }

        try {
            std::vector<float> weights;
            weights.reserve(channels);
            for (size_t index = 0; index < channels; ++index) {
                const float visibility = m_raw_calibrations[index].apply(float(controls[index]) / 255.f);
                if (!std::isfinite(visibility))
                    return std::nullopt;
                weights.push_back(preview_visibility(visibility));
            }
            const SolverColorRGB simulated = generic_color_mix_predictor().predict(
                m_specification.component_colors, weights, m_specification.solver_options.mix_model);
            if (!std::all_of(simulated.begin(), simulated.end(),
                             [](float value) { return std::isfinite(value); }))
                return std::nullopt;
            const ColorRGBA result(std::clamp(simulated[0], 0.f, 1.f),
                                   std::clamp(simulated[1], 0.f, 1.f),
                                   std::clamp(simulated[2], 0.f, 1.f), 1.f);
            if (m_raw_color_cache.size() >= kMaximumCachedColors)
                m_raw_color_cache.clear();
            m_raw_color_cache.emplace(key, result);
            m_last_raw_key = key;
            m_last_raw_color = result;
            return result;
        } catch (...) {
            return std::nullopt;
        }
    }

private:
    static constexpr size_t kMaximumCachedColors = 65536;

    std::optional<ColorRGBA> single_component_color() const
    {
        const SolverColorRGB &rgb = m_specification.component_colors.front();
        if (!std::all_of(rgb.begin(), rgb.end(), [](float value) { return std::isfinite(value); }))
            return std::nullopt;
        return ColorRGBA(std::clamp(rgb[0], 0.f, 1.f), std::clamp(rgb[1], 0.f, 1.f),
                         std::clamp(rgb[2], 0.f, 1.f), 1.f);
    }

    float preview_visibility(float visibility) const noexcept
    {
        if (!m_specification.sidewall_options.minimum_visibility_enabled)
            return visibility;
        const float threshold = std::clamp(
            m_specification.sidewall_options.minimum_visibility_pct / 100.f, 0.f, 1.f);
        return visibility <= threshold || threshold >= 1.f ?
            0.f : std::clamp((visibility - threshold) / (1.f - threshold), 0.f, 1.f);
    }

    static constexpr uint64_t positive_mod_8(int64_t value) noexcept
    {
        const int64_t phase = value % 8;
        return uint64_t(phase < 0 ? phase + 8 : phase);
    }

    static constexpr uint64_t bayer_phase_key(int64_t cell_x, int64_t cell_y) noexcept
    {
        return (positive_mod_8(cell_x) << 24) | (positive_mod_8(cell_y) << 27);
    }

    std::optional<std::array<int64_t, 2>> dither_cell(const Vec3f &local_position) const
    {
        if (!m_specification.solver_options.dithering_enabled)
            return std::array<int64_t, 2> { { 0, 0 } };
        const double pitch_mm =
            double(m_specification.sidewall_options.sampling_resolution_mm) *
            (m_specification.sidewall_options.high_resolution_sampling ? 0.5 : 1.0);
        if (!std::isfinite(pitch_mm) || pitch_mm <= 0.0 ||
            !std::isfinite(local_position.x()) || !std::isfinite(local_position.y()))
            return std::nullopt;
        const long double cell_x = std::floor(
            (static_cast<long double>(local_position.x()) -
             static_cast<long double>(m_specification.bayer_origin_local_mm.x())) /
            static_cast<long double>(pitch_mm));
        const long double cell_y = std::floor(
            (static_cast<long double>(local_position.y()) -
             static_cast<long double>(m_specification.bayer_origin_local_mm.y())) /
            static_cast<long double>(pitch_mm));
        if (!std::isfinite(cell_x) || !std::isfinite(cell_y) ||
            cell_x < static_cast<long double>(std::numeric_limits<int64_t>::lowest()) ||
            cell_x > static_cast<long double>(std::numeric_limits<int64_t>::max()) ||
            cell_y < static_cast<long double>(std::numeric_limits<int64_t>::lowest()) ||
            cell_y > static_cast<long double>(std::numeric_limits<int64_t>::max()))
            return std::nullopt;
        return std::array<int64_t, 2> { { int64_t(cell_x), int64_t(cell_y) } };
    }

    const SurfaceColorPreviewSpecification m_specification;
    TextureMappingCandidateSetCache       m_candidate_cache;
    TextureMappingOffsetContext           m_context;
    std::unordered_map<uint64_t, ColorRGBA> m_color_cache;
    std::vector<TextureMappingRawVisibilityCalibration> m_raw_calibrations;
    std::unordered_map<uint32_t, ColorRGBA> m_raw_color_cache;
    uint32_t m_last_raw_key { 0 };
    std::optional<ColorRGBA> m_last_raw_color;
};

} // namespace Slic3r

#endif // slic3r_SurfaceColorPreviewColor_hpp_
