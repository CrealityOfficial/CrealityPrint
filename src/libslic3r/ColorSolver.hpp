// ColorSolver
// Copyright (C) 2026 sentientstardust

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.

// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

#ifndef slic3r_ColorSolver_hpp_
#define slic3r_ColorSolver_hpp_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace Slic3r {

using SolverColorRGB = std::array<float, 3>;

enum class ColorMetric : uint8_t {
    Oklab,
    RGB,
    OklabSoftCap4Dark4
};

enum class MixModel : uint8_t {
    PigmentPainter,
    PrusaFdmMixer
};

enum class ColorLookupMode : uint8_t {
    ClosestMix
};

// The sidewall milestone deliberately exposes only the deterministic ordered
// method. Other ImageMap dither algorithms remain outside the executable API.
enum class ColorDitheringMethod : uint8_t {
    OrderedBayer
};

constexpr int kColorSolverTotalUnits = 40;

const char *color_metric_token(ColorMetric metric) noexcept;
const char *mix_model_token(MixModel model) noexcept;
const char *color_lookup_mode_token(ColorLookupMode mode) noexcept;
const char *color_dithering_method_token(ColorDitheringMethod method) noexcept;

std::optional<ColorMetric> parse_color_metric_token(std::string_view token) noexcept;
std::optional<MixModel> parse_mix_model_token(std::string_view token) noexcept;
std::optional<ColorLookupMode> parse_color_lookup_mode_token(std::string_view token) noexcept;
std::optional<ColorDitheringMethod> parse_color_dithering_method_token(std::string_view token) noexcept;

// Integration boundary for the Pigment Painter and Prusa FDM Mixer
// implementations used by Orca ImageMap. The default predictor uses those
// production backends; callers may still inject a predictor for tests or
// calibrated material models.
class ColorMixPredictor
{
public:
    virtual ~ColorMixPredictor() = default;

    virtual SolverColorRGB predict(const std::vector<SolverColorRGB> &component_colors,
                             const std::vector<float>    &normalized_weights,
                             MixModel                    model) const = 0;
};

const ColorMixPredictor &generic_color_mix_predictor() noexcept;

SolverColorRGB color_solver_oklab_from_srgb(const SolverColorRGB &rgb) noexcept;
SolverColorRGB color_solver_srgb_from_oklab(const SolverColorRGB &oklab) noexcept;
bool color_solver_uses_oklab(ColorMetric metric) noexcept;
// The perceptual weights depend on the target's chroma. RGB returns unit weights.
SolverColorRGB color_solver_oklab_axis_weights(const SolverColorRGB &target_oklab,
                                               ColorMetric           metric) noexcept;
// Candidate first, target second: perceptual errors are target-dependent and
// SoftCap4Dark4 additionally penalizes candidates darker than the target.
float color_solver_distance_squared(const SolverColorRGB &candidate_rgb,
                                     const SolverColorRGB &target_rgb,
                                     ColorMetric           metric) noexcept;

struct ColorMixCandidate {
    std::vector<float> weights;
    SolverColorRGB           rgb { { 0.f, 0.f, 0.f } };
    SolverColorRGB           oklab { { 0.f, 0.f, 0.f } };
};

struct ColorSolverNearestIndex;

struct ColorSolverCandidateSet {
    size_t                         component_count { 0 };
    int                            total_units { 0 };
    MixModel                       mix_model { MixModel::PigmentPainter };
    std::vector<SolverColorRGB>          component_colors;
    std::vector<ColorMixCandidate> candidates;
    std::shared_ptr<const ColorSolverNearestIndex> rgb_nearest_index;
    std::shared_ptr<const ColorSolverNearestIndex> oklab_nearest_index;

    bool empty() const noexcept
    {
        return component_count == 0 || component_colors.size() != component_count || candidates.empty();
    }
};

struct ColorSolverResult {
    bool               valid { false };
    bool               used_single_component_fallback { false };
    size_t             candidate_index { std::numeric_limits<size_t>::max() };
    std::vector<float> weights;
    SolverColorRGB           predicted_rgb { { 0.f, 0.f, 0.f } };
    float              distance_squared { std::numeric_limits<float>::infinity() };
};

// Supports one to four components; a sole component has one exact candidate.
size_t color_solver_candidate_count(size_t component_count,
                                    int    total_units = kColorSolverTotalUnits) noexcept;

ColorSolverCandidateSet build_color_solver_candidates(
    const std::vector<SolverColorRGB> &component_colors,
    MixModel                    mix_model,
    int                         total_units = kColorSolverTotalUnits,
    const ColorMixPredictor    &predictor = generic_color_mix_predictor());

ColorSolverResult solve_color_solver_closest_mix(const ColorSolverCandidateSet &candidate_set,
                                                  const SolverColorRGB                &target_rgb,
                                                  ColorMetric                    metric);

// Convenience entry point. If candidate generation is impossible, it follows
// the design's safe algorithmic fallback and selects the nearest single input
// component. It never manufactures a virtual tool identifier.
ColorSolverResult solve_color_solver_closest_mix(
    const std::vector<SolverColorRGB> &component_colors,
    const SolverColorRGB              &target_rgb,
    ColorMetric                  metric = ColorMetric::OklabSoftCap4Dark4,
    MixModel                    mix_model = MixModel::PigmentPainter,
    const ColorMixPredictor    &predictor = generic_color_mix_predictor());

// Coordinates are caller-supplied stable surface-cell coordinates. Therefore
// the result is independent of traversal order, worker count, and random state.
float color_solver_ordered_bayer_threshold_8x8(int64_t surface_cell_x,
                                               int64_t surface_cell_y) noexcept;
bool  color_solver_ordered_bayer_choose_alternate(float   alternate_fraction,
                                                   int64_t surface_cell_x,
                                                   int64_t surface_cell_y) noexcept;

} // namespace Slic3r

#endif /* slic3r_ColorSolver_hpp_ */
