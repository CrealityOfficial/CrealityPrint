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

#include "ColorSolver.hpp"

#include "ColorMixing/pigment-painter/pigment_painter_mixer.hpp"
#include "ColorMixing/prusa-fdm-mixer/prusa_fdm_mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <string>
#include <utility>

namespace Slic3r {

struct ColorSolverNearestIndex
{
    static constexpr size_t no_node = std::numeric_limits<size_t>::max();

    struct Node {
        SolverColorRGB coordinate { { 0.f, 0.f, 0.f } };
        SolverColorRGB minimum { { 0.f, 0.f, 0.f } };
        SolverColorRGB maximum { { 0.f, 0.f, 0.f } };
        size_t         candidate_index { no_node };
        size_t         left { no_node };
        size_t         right { no_node };
        uint8_t        axis { 0 };
    };

    std::vector<Node> nodes;
    size_t            root { no_node };
    size_t            candidate_count { 0 };
    size_t            component_count { 0 };
    ColorMetric       metric { ColorMetric::RGB };
};

namespace {

constexpr float kOklabSoftCap4Dark4MinLWeight = 1.f;
constexpr float kOklabSoftCap4Dark4MaxABWeight = 4.f;
constexpr float kOklabSoftCap4Dark4DarkPenalty = 4.f;
constexpr float kOklabSoftCap4Dark4DarkTolerance = 0.04f;

float clamp01(float value) noexcept
{
    return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0.f;
}

SolverColorRGB sanitize_rgb(const SolverColorRGB &rgb) noexcept
{
    return { { clamp01(rgb[0]), clamp01(rgb[1]), clamp01(rgb[2]) } };
}

float srgb_to_linear(float value) noexcept
{
    const float x = clamp01(value);
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

float linear_to_srgb(float value) noexcept
{
    const float x = clamp01(value);
    return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f;
}

std::string srgb_color_to_hex(const SolverColorRGB &rgb)
{
    const int r = std::clamp(int(std::lround(clamp01(rgb[0]) * 255.f)), 0, 255);
    const int g = std::clamp(int(std::lround(clamp01(rgb[1]) * 255.f)), 0, 255);
    const int b = std::clamp(int(std::lround(clamp01(rgb[2]) * 255.f)), 0, 255);
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", unsigned(r), unsigned(g), unsigned(b));
    return std::string(buf);
}

SolverColorRGB mix_prusa_fdm_components(const std::vector<SolverColorRGB> &component_colors,
                                        const std::vector<float>          &weights)
{
    const size_t count = std::min(component_colors.size(), weights.size());
    if (count == 0)
        return { { 0.f, 0.f, 0.f } };

    float total_weight = 0.f;
    for (size_t idx = 0; idx < count; ++idx)
        if (std::isfinite(weights[idx]) && weights[idx] > 0.f)
            total_weight += weights[idx];
    if (!(total_weight > 0.f))
        return sanitize_rgb(component_colors.front());

    std::vector<prusa_fdm_mixer::Part> parts;
    parts.reserve(count);
    const double inv_total_weight = 1.0 / double(total_weight);
    for (size_t idx = 0; idx < count; ++idx) {
        const float weight = weights[idx];
        if (!std::isfinite(weight) || weight <= 0.f)
            continue;
        parts.push_back({ srgb_color_to_hex(component_colors[idx]),
                          double(weight) * inv_total_weight });
    }
    if (parts.empty())
        return sanitize_rgb(component_colors.front());

    const prusa_fdm_mixer::RGB rgb = prusa_fdm_mixer::mix_rgb(parts);
    return { {
        float(rgb.r) / 255.f,
        float(rgb.g) / 255.f,
        float(rgb.b) / 255.f
    } };
}

class GenericColorMixPredictor final : public ColorMixPredictor
{
public:
    SolverColorRGB predict(const std::vector<SolverColorRGB> &component_colors,
                           const std::vector<float>          &normalized_weights,
                           MixModel                           model) const override
    {
        if (component_colors.empty() || component_colors.size() != normalized_weights.size())
            return { { 0.f, 0.f, 0.f } };

        // A sole physical material has no mixing model or quantization step.
        if (component_colors.size() == 1)
            return sanitize_rgb(component_colors.front());

        // Match Orca ImageMap's float overload: invalid values become zero and
        // each component is capped before the selected backend normalizes.
        std::vector<float> safe_weights;
        safe_weights.reserve(normalized_weights.size());
        for (float weight : normalized_weights)
            safe_weights.emplace_back(std::isfinite(weight) ? std::clamp(weight, 0.f, 1.f) : 0.f);

        return model == MixModel::PrusaFdmMixer ?
            mix_prusa_fdm_components(component_colors, safe_weights) :
            pigment_painter::mix_srgb(component_colors, safe_weights);
    }
};

ColorSolverResult nearest_single_component(const std::vector<SolverColorRGB> &component_colors,
                                            const SolverColorRGB              &target_rgb,
                                            ColorMetric                  metric)
{
    ColorSolverResult result;
    if (component_colors.empty())
        return result;

    size_t best_idx = 0;
    float  best_distance = std::numeric_limits<float>::infinity();
    for (size_t idx = 0; idx < component_colors.size(); ++idx) {
        const float distance = color_solver_distance_squared(component_colors[idx], target_rgb, metric);
        if (distance < best_distance) {
            best_distance = distance;
            best_idx = idx;
        }
    }

    result.valid = std::isfinite(best_distance);
    result.used_single_component_fallback = true;
    result.weights.assign(component_colors.size(), 0.f);
    result.weights[best_idx] = 1.f;
    result.predicted_rgb = sanitize_rgb(component_colors[best_idx]);
    result.distance_squared = best_distance;
    return result;
}

struct NearestCandidateMatch {
    size_t candidate_index { std::numeric_limits<size_t>::max() };
    float  distance_squared { std::numeric_limits<float>::infinity() };

    bool valid() const noexcept
    {
        return candidate_index != std::numeric_limits<size_t>::max() &&
               std::isfinite(distance_squared);
    }
};

const SolverColorRGB &candidate_coordinate(const ColorMixCandidate &candidate,
                                           ColorMetric              metric) noexcept
{
    return color_solver_uses_oklab(metric) ? candidate.oklab : candidate.rgb;
}

bool finite_coordinate(const SolverColorRGB &coordinate) noexcept
{
    return std::isfinite(coordinate[0]) &&
           std::isfinite(coordinate[1]) &&
           std::isfinite(coordinate[2]);
}

float oklab_chroma_factor(const SolverColorRGB &target_oklab) noexcept
{
    const float chroma = std::hypot(target_oklab[1], target_oklab[2]);
    return std::clamp((chroma - 0.015f) / 0.13f, 0.f, 1.f);
}

struct ColorDistanceWeights {
    SolverColorRGB axes { { 1.f, 1.f, 1.f } };
    float dark_penalty { 0.f };
};

ColorDistanceWeights color_distance_weights(const SolverColorRGB &target_coordinate,
                                            ColorMetric           metric) noexcept
{
    ColorDistanceWeights weights;
    weights.axes = color_solver_oklab_axis_weights(target_coordinate, metric);
    if (metric == ColorMetric::OklabSoftCap4Dark4)
        weights.dark_penalty = kOklabSoftCap4Dark4DarkPenalty * oklab_chroma_factor(target_coordinate);
    return weights;
}

float coordinate_distance_squared(const SolverColorRGB       &candidate,
                                  const SolverColorRGB       &target,
                                  const ColorDistanceWeights &weights) noexcept
{
    const float d0 = candidate[0] - target[0];
    const float d1 = candidate[1] - target[1];
    const float d2 = candidate[2] - target[2];
    float error = weights.axes[0] * d0 * d0 + weights.axes[1] * d1 * d1 + weights.axes[2] * d2 * d2;
    if (weights.dark_penalty > 0.f) {
        const float under_l = std::max(0.f, target[0] - candidate[0] - kOklabSoftCap4Dark4DarkTolerance);
        error += weights.dark_penalty * under_l * under_l;
    }
    return error;
}

NearestCandidateMatch nearest_candidate_linear(const ColorSolverCandidateSet &candidate_set,
                                                const SolverColorRGB          &target_coordinate,
                                                ColorMetric                   metric) noexcept
{
    NearestCandidateMatch best;
    const ColorDistanceWeights weights = color_distance_weights(target_coordinate, metric);
    for (size_t idx = 0; idx < candidate_set.candidates.size(); ++idx) {
        const ColorMixCandidate &candidate = candidate_set.candidates[idx];
        if (candidate.weights.size() != candidate_set.component_count)
            continue;
        const float distance = coordinate_distance_squared(candidate_coordinate(candidate, metric),
                                                           target_coordinate, weights);
        if (std::isfinite(distance) && distance < best.distance_squared) {
            best.distance_squared = distance;
            best.candidate_index = idx;
        }
    }
    return best;
}

std::shared_ptr<const ColorSolverNearestIndex> build_nearest_index(
    const ColorSolverCandidateSet &candidate_set,
    ColorMetric                    metric)
{
    auto index = std::make_shared<ColorSolverNearestIndex>();
    index->candidate_count = candidate_set.candidates.size();
    index->component_count = candidate_set.component_count;
    index->metric = metric;

    std::vector<size_t> candidate_indices;
    candidate_indices.reserve(candidate_set.candidates.size());
    for (size_t candidate_idx = 0; candidate_idx < candidate_set.candidates.size(); ++candidate_idx) {
        const ColorMixCandidate &candidate = candidate_set.candidates[candidate_idx];
        if (candidate.weights.size() == candidate_set.component_count &&
            finite_coordinate(candidate_coordinate(candidate, metric)))
            candidate_indices.emplace_back(candidate_idx);
    }
    if (candidate_indices.empty())
        return {};

    index->nodes.reserve(candidate_indices.size());
    std::function<size_t(size_t, size_t, uint8_t)> build =
        [&](size_t begin, size_t end, uint8_t axis) -> size_t {
            if (begin == end)
                return ColorSolverNearestIndex::no_node;

            const size_t middle = begin + (end - begin) / 2;
            std::nth_element(candidate_indices.begin() + begin,
                             candidate_indices.begin() + middle,
                             candidate_indices.begin() + end,
                             [&](size_t lhs_idx, size_t rhs_idx) {
                const float lhs = candidate_coordinate(candidate_set.candidates[lhs_idx], metric)[axis];
                const float rhs = candidate_coordinate(candidate_set.candidates[rhs_idx], metric)[axis];
                return lhs < rhs || (lhs == rhs && lhs_idx < rhs_idx);
            });

            const size_t candidate_idx = candidate_indices[middle];
            const size_t node_idx = index->nodes.size();
            ColorSolverNearestIndex::Node node;
            node.coordinate = candidate_coordinate(candidate_set.candidates[candidate_idx], metric);
            node.minimum = node.coordinate;
            node.maximum = node.coordinate;
            node.candidate_index = candidate_idx;
            node.axis = axis;
            index->nodes.emplace_back(node);

            const uint8_t next_axis = uint8_t((axis + 1) % 3);
            index->nodes[node_idx].left = build(begin, middle, next_axis);
            index->nodes[node_idx].right = build(middle + 1, end, next_axis);
            ColorSolverNearestIndex::Node &completed = index->nodes[node_idx];
            for (const size_t child_idx : { completed.left, completed.right }) {
                if (child_idx == ColorSolverNearestIndex::no_node)
                    continue;
                const ColorSolverNearestIndex::Node &child = index->nodes[child_idx];
                for (size_t coordinate = 0; coordinate < 3; ++coordinate) {
                    completed.minimum[coordinate] = std::min(completed.minimum[coordinate], child.minimum[coordinate]);
                    completed.maximum[coordinate] = std::max(completed.maximum[coordinate], child.maximum[coordinate]);
                }
            }
            return node_idx;
        };
    index->root = build(0, candidate_indices.size(), 0);
    return index;
}

bool query_nearest_index(const ColorSolverNearestIndex &index,
                         const ColorSolverCandidateSet &candidate_set,
                         const SolverColorRGB          &target_coordinate,
                         ColorMetric                   metric,
                         NearestCandidateMatch         &best)
{
    if (color_solver_uses_oklab(index.metric) != color_solver_uses_oklab(metric) ||
        index.candidate_count != candidate_set.candidates.size() ||
        index.component_count != candidate_set.component_count ||
        index.nodes.empty() || index.root >= index.nodes.size())
        return false;

    const ColorDistanceWeights weights = color_distance_weights(target_coordinate, metric);
    size_t visited_nodes = 0;
    std::function<bool(size_t)> visit = [&](size_t node_idx) {
        if (node_idx == ColorSolverNearestIndex::no_node)
            return true;
        if (node_idx >= index.nodes.size() || ++visited_nodes > index.nodes.size())
            return false;

        const ColorSolverNearestIndex::Node &node = index.nodes[node_idx];
        if (node.axis >= 3 || node.candidate_index >= candidate_set.candidates.size())
            return false;
        const ColorMixCandidate &candidate = candidate_set.candidates[node.candidate_index];
        const SolverColorRGB &current_coordinate = candidate_coordinate(candidate, metric);
        if (candidate.weights.size() != candidate_set.component_count ||
            current_coordinate != node.coordinate ||
            !finite_coordinate(node.minimum) || !finite_coordinate(node.maximum))
            return false;

        // A whole-subtree bound rejects distant boxes in all three dimensions,
        // unlike a split plane which is weak for narrow filament gamuts. The
        // target projected onto the box minimizes the weighted squared terms
        // and the dark penalty together: below target L, both decrease as L
        // approaches the target; at or above target L the dark penalty is zero.
        SolverColorRGB nearest;
        for (size_t axis = 0; axis < nearest.size(); ++axis) {
            if (node.minimum[axis] > node.maximum[axis] ||
                node.coordinate[axis] < node.minimum[axis] ||
                node.coordinate[axis] > node.maximum[axis])
                return false;
            nearest[axis] = std::clamp(target_coordinate[axis], node.minimum[axis], node.maximum[axis]);
        }
        const float lower_bound = coordinate_distance_squared(nearest, target_coordinate, weights);
        if (std::isfinite(lower_bound) && lower_bound > best.distance_squared) {
            // Leave a small roundoff margin rather than pruning a numerical
            // tie. Equal-distance candidates must still reach the index tie rule.
            const float roundoff = 16.f * std::numeric_limits<float>::epsilon() *
                std::max(lower_bound, std::numeric_limits<float>::min());
            if (lower_bound - best.distance_squared > roundoff)
                return true;
        }

        const float distance = coordinate_distance_squared(node.coordinate, target_coordinate, weights);
        if (std::isfinite(distance) &&
            (distance < best.distance_squared ||
             (distance == best.distance_squared && node.candidate_index < best.candidate_index))) {
            best.distance_squared = distance;
            best.candidate_index = node.candidate_index;
        }

        const float delta = target_coordinate[node.axis] - node.coordinate[node.axis];
        const size_t near_child = delta < 0.f ? node.left : node.right;
        const size_t far_child = delta < 0.f ? node.right : node.left;
        // Each child checks its own box against the best match after visiting
        // the nearer branch; no approximation or candidate-count reduction.
        return visit(near_child) && visit(far_child);
    };

    return visit(index.root) && best.valid();
}

size_t positive_mod_8(int64_t value) noexcept
{
    const int64_t remainder = value % 8;
    return size_t(remainder < 0 ? remainder + 8 : remainder);
}

} // namespace

const char *color_metric_token(ColorMetric metric) noexcept
{
    if (metric == ColorMetric::OklabSoftCap4Dark4)
        return "oklab_soft_cap4_dark4";
    return metric == ColorMetric::RGB ? "rgb" : "oklab";
}

const char *mix_model_token(MixModel model) noexcept
{
    return model == MixModel::PrusaFdmMixer ? "prusa_fdm_mixer" : "pigment_painter";
}

const char *color_lookup_mode_token(ColorLookupMode) noexcept
{
    return "closest_mix";
}

const char *color_dithering_method_token(ColorDitheringMethod) noexcept
{
    return "ordered_bayer";
}

std::optional<ColorMetric> parse_color_metric_token(std::string_view token) noexcept
{
    if (token == "oklab")
        return ColorMetric::Oklab;
    if (token == "rgb")
        return ColorMetric::RGB;
    if (token == "oklab_soft_cap4_dark4")
        return ColorMetric::OklabSoftCap4Dark4;
    return std::nullopt;
}

std::optional<MixModel> parse_mix_model_token(std::string_view token) noexcept
{
    if (token == "pigment_painter")
        return MixModel::PigmentPainter;
    if (token == "prusa_fdm_mixer")
        return MixModel::PrusaFdmMixer;
    return std::nullopt;
}

std::optional<ColorLookupMode> parse_color_lookup_mode_token(std::string_view token) noexcept
{
    return token == "closest_mix" ? std::optional<ColorLookupMode>(ColorLookupMode::ClosestMix) : std::nullopt;
}

std::optional<ColorDitheringMethod> parse_color_dithering_method_token(std::string_view token) noexcept
{
    return token == "ordered_bayer" ?
        std::optional<ColorDitheringMethod>(ColorDitheringMethod::OrderedBayer) : std::nullopt;
}

const ColorMixPredictor &generic_color_mix_predictor() noexcept
{
    static const GenericColorMixPredictor predictor;
    return predictor;
}

SolverColorRGB color_solver_oklab_from_srgb(const SolverColorRGB &rgb) noexcept
{
    const float r = srgb_to_linear(rgb[0]);
    const float g = srgb_to_linear(rgb[1]);
    const float b = srgb_to_linear(rgb[2]);

    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);

    return { {
        0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
        1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
        0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s
    } };
}

SolverColorRGB color_solver_srgb_from_oklab(const SolverColorRGB &oklab) noexcept
{
    const float l_root = oklab[0] + 0.3963377774f * oklab[1] + 0.2158037573f * oklab[2];
    const float m_root = oklab[0] - 0.1055613458f * oklab[1] - 0.0638541728f * oklab[2];
    const float s_root = oklab[0] - 0.0894841775f * oklab[1] - 1.2914855480f * oklab[2];
    const float l = l_root * l_root * l_root;
    const float m = m_root * m_root * m_root;
    const float s = s_root * s_root * s_root;

    return { {
        linear_to_srgb(4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s),
        linear_to_srgb(-1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s),
        linear_to_srgb(-0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s)
    } };
}

bool color_solver_uses_oklab(ColorMetric metric) noexcept
{
    return metric == ColorMetric::Oklab || metric == ColorMetric::OklabSoftCap4Dark4;
}

SolverColorRGB color_solver_oklab_axis_weights(const SolverColorRGB &target_oklab,
                                               ColorMetric           metric) noexcept
{
    if (!color_solver_uses_oklab(metric))
        return { { 1.f, 1.f, 1.f } };

    const float chroma_factor = oklab_chroma_factor(target_oklab);
    SolverColorRGB weights { {
        1.f + (0.25f - 1.f) * chroma_factor,
        1.25f + (8.f - 1.25f) * chroma_factor,
        1.25f + (8.f - 1.25f) * chroma_factor
    } };
    if (metric == ColorMetric::OklabSoftCap4Dark4) {
        weights[0] = std::max(weights[0], kOklabSoftCap4Dark4MinLWeight);
        weights[1] = std::min(weights[1], kOklabSoftCap4Dark4MaxABWeight);
        weights[2] = std::min(weights[2], kOklabSoftCap4Dark4MaxABWeight);
    }
    return weights;
}

float color_solver_distance_squared(const SolverColorRGB &candidate_rgb,
                                     const SolverColorRGB &target_rgb,
                                     ColorMetric           metric) noexcept
{
    const SolverColorRGB candidate = color_solver_uses_oklab(metric) ?
        color_solver_oklab_from_srgb(candidate_rgb) : sanitize_rgb(candidate_rgb);
    const SolverColorRGB target = color_solver_uses_oklab(metric) ?
        color_solver_oklab_from_srgb(target_rgb) : sanitize_rgb(target_rgb);
    return coordinate_distance_squared(candidate, target, color_distance_weights(target, metric));
}

size_t color_solver_candidate_count(size_t component_count, int total_units) noexcept
{
    if (component_count < 1 || component_count > 4 || total_units <= 0 ||
        total_units > kColorSolverTotalUnits)
        return 0;

    const size_t n = size_t(total_units) + component_count - 1;
    size_t       k = std::min(component_count - 1, n - (component_count - 1));
    size_t       result = 1;
    for (size_t idx = 1; idx <= k; ++idx) {
        const size_t factor = n - k + idx;
        if (result > std::numeric_limits<size_t>::max() / factor)
            return 0;
        result = (result * factor) / idx;
    }
    return result;
}

ColorSolverCandidateSet build_color_solver_candidates(const std::vector<SolverColorRGB> &component_colors,
                                                       MixModel                    mix_model,
                                                       int                         total_units,
                                                       const ColorMixPredictor     &predictor)
{
    ColorSolverCandidateSet result;
    const size_t count = color_solver_candidate_count(component_colors.size(), total_units);
    if (count == 0)
        return result;

    result.component_count = component_colors.size();
    result.total_units = total_units;
    result.mix_model = mix_model;
    result.component_colors.reserve(component_colors.size());
    for (const SolverColorRGB &color : component_colors)
        result.component_colors.emplace_back(sanitize_rgb(color));
    result.candidates.reserve(count);

    std::vector<int> units(component_colors.size(), 0);
    std::function<void(size_t, int)> enumerate = [&](size_t component_idx, int remaining_units) {
        if (component_idx + 1 == units.size()) {
            units[component_idx] = remaining_units;
            ColorMixCandidate candidate;
            candidate.weights.reserve(units.size());
            for (int value : units)
                candidate.weights.emplace_back(float(value) / float(total_units));
            candidate.rgb = result.component_count == 1 ? result.component_colors.front() :
                sanitize_rgb(predictor.predict(result.component_colors, candidate.weights, mix_model));
            candidate.oklab = color_solver_oklab_from_srgb(candidate.rgb);
            result.candidates.emplace_back(std::move(candidate));
            return;
        }

        // Descending enumeration makes an exact tie prefer the earliest
        // component in the user-controlled stable component order.
        for (int unit = remaining_units; unit >= 0; --unit) {
            units[component_idx] = unit;
            enumerate(component_idx + 1, remaining_units - unit);
        }
    };
    enumerate(0, total_units);
    result.rgb_nearest_index = build_nearest_index(result, ColorMetric::RGB);
    result.oklab_nearest_index = build_nearest_index(result, ColorMetric::Oklab);
    return result;
}

ColorSolverResult solve_color_solver_closest_mix(const ColorSolverCandidateSet &candidate_set,
                                                  const SolverColorRGB                &target_rgb,
                                                  ColorMetric                    metric)
{
    if (candidate_set.empty())
        return nearest_single_component(candidate_set.component_colors, target_rgb, metric);

    const SolverColorRGB target = sanitize_rgb(target_rgb);
    const SolverColorRGB target_coordinate = color_solver_uses_oklab(metric) ?
        color_solver_oklab_from_srgb(target) : target;

    NearestCandidateMatch match;
    const std::shared_ptr<const ColorSolverNearestIndex> &index =
        color_solver_uses_oklab(metric) ? candidate_set.oklab_nearest_index :
                                         candidate_set.rgb_nearest_index;
    if (!index || !query_nearest_index(*index, candidate_set, target_coordinate, metric, match))
        match = nearest_candidate_linear(candidate_set, target_coordinate, metric);

    if (!match.valid())
        return nearest_single_component(candidate_set.component_colors, target_rgb, metric);

    ColorSolverResult result;
    result.valid = true;
    result.candidate_index = match.candidate_index;
    result.weights = candidate_set.candidates[match.candidate_index].weights;
    result.predicted_rgb = candidate_set.candidates[match.candidate_index].rgb;
    result.distance_squared = match.distance_squared;
    return result;
}

ColorSolverResult solve_color_solver_closest_mix(const std::vector<SolverColorRGB> &component_colors,
                                                  const SolverColorRGB              &target_rgb,
                                                  ColorMetric                  metric,
                                                  MixModel                    mix_model,
                                                  const ColorMixPredictor     &predictor)
{
    ColorSolverCandidateSet candidates =
        build_color_solver_candidates(component_colors, mix_model, kColorSolverTotalUnits, predictor);
    if (candidates.empty())
        return nearest_single_component(component_colors, target_rgb, metric);
    return solve_color_solver_closest_mix(candidates, target_rgb, metric);
}

float color_solver_ordered_bayer_threshold_8x8(int64_t surface_cell_x,
                                               int64_t surface_cell_y) noexcept
{
    static constexpr uint8_t kBayer8x8[8][8] = {
        { 0, 48, 12, 60, 3, 51, 15, 63 },
        { 32, 16, 44, 28, 35, 19, 47, 31 },
        { 8, 56, 4, 52, 11, 59, 7, 55 },
        { 40, 24, 36, 20, 43, 27, 39, 23 },
        { 2, 50, 14, 62, 1, 49, 13, 61 },
        { 34, 18, 46, 30, 33, 17, 45, 29 },
        { 10, 58, 6, 54, 9, 57, 5, 53 },
        { 42, 26, 38, 22, 41, 25, 37, 21 }
    };
    const size_t x = positive_mod_8(surface_cell_x);
    const size_t y = positive_mod_8(surface_cell_y);
    return (float(kBayer8x8[y][x]) + 0.5f) / 64.f;
}

bool color_solver_ordered_bayer_choose_alternate(float   alternate_fraction,
                                                  int64_t surface_cell_x,
                                                  int64_t surface_cell_y) noexcept
{
    return clamp01(alternate_fraction) >
           color_solver_ordered_bayer_threshold_8x8(surface_cell_x, surface_cell_y);
}

} // namespace Slic3r
