#ifndef slic3r_GUI_ColorBandLOD_hpp_
#define slic3r_GUI_ColorBandLOD_hpp_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

namespace Slic3r::GUI::ColorBandLOD {
using Color = std::array<float, 4>;
constexpr float epsilon = 1e-4f;
constexpr float target_band_pixels = 4.f;
constexpr float target_mixed_filament_cycle_pixels = 5.f;
constexpr float target_sublayer_cycle_pixels = 6.f;
constexpr float sublayer_filter_extra = 0.30f;
constexpr float gradient_ratio_tolerance = 0.01f;
// Exported Z is rounded to 0.001 mm while HEIGHT retains more precision.
constexpr float gradient_z_tolerance = 0.0011f;
constexpr size_t max_gradient_pieces = 128;
constexpr size_t max_periodic_pairs = 16;
constexpr int unresolved_object_id = -2;

struct ObjectBounds
{
    std::array<float, 2> min, max;
    int object_id;
    float min_z = -std::numeric_limits<float>::infinity();
    float max_z = std::numeric_limits<float>::infinity();
};

inline int object_for_segment(const std::vector<ObjectBounds>& objects,
                             const std::array<float, 2>& start, const std::array<float, 2>& end, float z = 0.f)
{
    if (!std::isfinite(z))
        return unresolved_object_id;
    std::array<float, 2> min, max;
    for (size_t axis = 0; axis < 2; ++axis) {
        if (!std::isfinite(start[axis]) || !std::isfinite(end[axis]))
            return unresolved_object_id;
        min[axis] = std::min(start[axis], end[axis]);
        max[axis] = std::max(start[axis], end[axis]);
    }
    int object_id = unresolved_object_id;
    for (const auto& object : objects) {
        if (z < object.min_z || z > object.max_z)
            continue;
        bool intersects = true, contains = true;
        for (size_t axis = 0; axis < 2; ++axis) {
            intersects = intersects && max[axis] >= object.min[axis] && min[axis] <= object.max[axis];
            contains = contains && min[axis] >= object.min[axis] && max[axis] <= object.max[axis];
        }
        if (intersects) {
            // Ambiguous or crossing paths retain their physical colors.
            if (!contains || object_id != unresolved_object_id)
                return unresolved_object_id;
            object_id = object.object_id;
        }
    }
    return object_id;
}

constexpr bool enabled_for_slice(bool gradient, bool mixed_sublayer)
{
    return !gradient || mixed_sublayer;
}
constexpr float color_cycle_scale(bool mixed_sublayer)
{
    return (mixed_sublayer ? target_sublayer_cycle_pixels : target_mixed_filament_cycle_pixels) / target_band_pixels;
}

// Slider indices are inclusive. Only the half-open interior may use synthetic
// colors and expand walls; a cut must expose the actual filament at any zoom.
struct BandLayers
{
    size_t begin, end;
    bool contains(size_t layer) const { return begin <= layer && layer < end; }
};

inline BandLayers band_layers(bool protect_cuts, size_t lower, size_t upper, size_t count)
{
    if (lower > upper || upper >= count)
        return {0, 0};
    if (!protect_cuts)
        return {lower, upper + 1};
    if (lower == upper)
        return {lower, lower};
    return {lower == 0 ? 0 : lower + 1, upper + 1 == count ? count : upper};
}

template<class Move>
inline bool arc_points_are_planar(const Move& move, float z)
{
    if (!move.is_arc_move_with_interpolation_points())
        return true;
    return std::all_of(move.interpolation_points.begin(), move.interpolation_points.end(), [z](const auto& point) {
        return std::isfinite(point.z()) && std::abs(point.z() - z) <= epsilon;
    });
}

// One descriptor per homogeneous toolpath, never one per generated triangle.
struct Sample
{
    float z, height;
    Color color;
    int object_id, role;
};

// Recognize only homogeneous, contiguous, repeated two-material Z runs.
// Lateral paint, gaps and different objects/roles retain their physical
// boundaries. Sublayers can opt into variable two-material runs using their
// actual heights, even when imported G-code lacks model-derived gradient state.
// No camera state participates here.
struct Pattern
{
    Color                first{}, second{};
    std::array<float, 4> band{};
    // Reference Z, first-material fraction there, fraction/mm, narrowest
    // physical band. A zero slope also represents an averaged multi-pair cycle;
    // a zero last component selects the original single-pair periodic mode.
    std::array<float, 4> gradient{};
};

struct Cache
{
    std::vector<Pattern> patterns{Pattern{}};
    std::vector<unsigned int> ids;
};

inline Cache recognize(const std::vector<Sample>& segments, bool variable_sublayers = false)
{
    Cache result;
    result.ids.resize(segments.size());
    std::vector<size_t>      order;
    order.reserve(segments.size());
    for (size_t i = 0; i < segments.size(); ++i)
        if (std::isfinite(segments[i].z) && std::isfinite(segments[i].height) && segments[i].height > epsilon)
            order.push_back(i);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const auto& x = segments[a];
        const auto& y = segments[b];
        if (x.object_id != y.object_id)
            return x.object_id < y.object_id;
        if (x.role != y.role)
            return x.role < y.role;
        return x.z < y.z;
    });
    struct Run
    {
        float  bottom, top;
        Color  color;
        size_t begin, end;
        bool   uniform;
    };
    std::vector<Run> runs;
    const float continuity_tolerance = variable_sublayers ? gradient_z_tolerance : epsilon;
    auto process_gradient = [&](size_t begin, size_t end) {
        struct Pair { float bottom, top, fraction, narrow; };
        std::vector<Pair> pairs;
        for (size_t r = begin; r < end; r += 2) {
            const float ha = runs[r].top - runs[r].bottom;
            const float hb = runs[r + 1].top - runs[r + 1].bottom;
            pairs.push_back({runs[r].bottom, runs[r + 1].top, ha / (ha + hb), std::min(ha, hb)});
        }
        // Fit endpoints come from interpolated pair-boundary fractions;
        // duplicate paths at a Z never add weight.
        std::vector<float> knots(pairs.size() + 1);
        knots.front() = pairs.front().fraction;
        knots.back() = pairs.back().fraction;
        for (size_t k = 1; k < pairs.size(); ++k) {
            const auto& a = pairs[k - 1];
            const auto& b = pairs[k];
            const float ca = 0.5f * (a.bottom + a.top), cb = 0.5f * (b.bottom + b.top);
            knots[k] = a.fraction + (b.fraction - a.fraction) * (b.bottom - ca) / (cb - ca);
        }
        float narrow = pairs.front().narrow;
        for (const auto& pair : pairs)
            narrow = std::min(narrow, pair.narrow);
        struct Piece { size_t begin, end; float fraction, slope; };
        std::vector<Piece> pieces;
        std::vector<std::pair<size_t, size_t>> pending{{0, pairs.size()}};
        while (!pending.empty()) {
            const auto range = pending.back();
            pending.pop_back();
            const size_t first = range.first, last = range.second;
            const float bottom = pairs[first].bottom, top = pairs[last - 1].top;
            const float slope = (knots[last] - knots[first]) / (top - bottom);
            float error = 0.f;
            for (size_t k = first; k < last; ++k) {
                const float center = 0.5f * (pairs[k].bottom + pairs[k].top);
                error = std::max(error, std::abs(knots[first] + slope * (center - bottom) - pairs[k].fraction));
            }
            if (error > gradient_ratio_tolerance && last - first > 1) {
                const size_t middle = first + (last - first) / 2;
                pending.emplace_back(middle, last);
                pending.emplace_back(first, middle);
            } else {
                const bool single = last - first == 1;
                pieces.push_back({first, last, single ? pairs[first].fraction : knots[first], single ? 0.f : slope});
            }
            // Bound LegacyRenderer draw fragmentation for irregular/noisy input.
            if (pieces.size() + pending.size() > max_gradient_pieces)
                return;
        }
        const float bottom = pairs.front().bottom, top = pairs.back().top;
        const float reference_period = (top - bottom) / float(pairs.size());
        for (const auto& piece : pieces) {
            Pattern pattern{runs[begin].color, runs[begin + 1].color,
                {bottom, reference_period, piece.fraction, top},
                {pairs[piece.begin].bottom, piece.fraction, piece.slope, narrow}};
            const auto id = static_cast<unsigned int>(result.patterns.size());
            result.patterns.push_back(pattern);
            for (size_t r = begin + 2 * piece.begin; r < begin + 2 * piece.end; ++r)
                for (size_t k = runs[r].begin; k < runs[r].end; ++k)
                    result.ids[order[k]] = id;
        }
    };
    auto process_repeated_pairs = [&](size_t begin, size_t regular_end) {
        size_t best_end = regular_end, best_pairs = 0, best_complete_end = begin;
        auto same_height = [](float a, float b) {
            return std::abs(a - b) <= std::max(epsilon, b * 0.005f);
        };
        // Whole-layer mixing may repeat several AB pairs: 30/70 can be
        // A1 B3 A1 B2 A1 B2, rather than one identical AB pair each time.
        // Require three complete repeats and keep the search bounded.
        const size_t limit = std::min(max_periodic_pairs, (runs.size() - begin) / 6);
        for (size_t pairs = 2; pairs <= limit; ++pairs) {
            const size_t cycle_runs = 2 * pairs;
            size_t end = begin;
            bool varied = false;
            for (; end < begin + cycle_runs; ++end) {
                const Run& r = runs[end];
                const Run& first = runs[begin + (end - begin) % 2];
                if (!r.uniform || r.color != first.color ||
                    (end > begin && std::abs(r.bottom - runs[end - 1].top) > epsilon))
                    break;
                varied = varied || !same_height(r.top - r.bottom, first.top - first.bottom);
            }
            if (end != begin + cycle_runs || !varied)
                continue;
            for (; end < runs.size(); ++end) {
                const Run& r = runs[end];
                const Run& reference = runs[begin + (end - begin) % cycle_runs];
                if (!r.uniform || r.color != reference.color ||
                    std::abs(r.bottom - runs[end - 1].top) > epsilon ||
                    !same_height(r.top - r.bottom, reference.top - reference.bottom))
                    break;
            }
            const size_t repeats = (end - begin) / cycle_runs;
            if (repeats >= 3 && end > best_end) {
                best_end = end;
                best_pairs = pairs;
                best_complete_end = begin + repeats * cycle_runs;
            }
        }
        if (best_pairs == 0)
            return begin;

        double first_height = 0.0, total_height = 0.0;
        float narrow = std::numeric_limits<float>::infinity();
        for (size_t r = begin; r < best_complete_end; ++r) {
            const float height = runs[r].top - runs[r].bottom;
            total_height += height;
            if ((r - begin) % 2 == 0)
                first_height += height;
            narrow = std::min(narrow, height);
        }
        const float duty = float(first_height / total_height);
        const float average_period = float(total_height / double((best_complete_end - begin) / 2));
        const float bottom = runs[begin].bottom;
        // Use the existing constant-slope filtered band path. Keep the actual
        // narrowest run for the near/far transition, not its averaged width.
        const Pattern pattern{runs[begin].color, runs[begin + 1].color,
            {bottom, average_period, duty, runs[best_end - 1].top}, {bottom, duty, 0.f, narrow}};
        const auto id = static_cast<unsigned int>(result.patterns.size());
        result.patterns.push_back(pattern);
        for (size_t r = begin; r < best_end; ++r)
            for (size_t k = runs[r].begin; k < runs[r].end; ++k)
                result.ids[order[k]] = id;
        return best_end;
    };
    auto process = [&]() {
        for (size_t i = 0; i + 5 < runs.size();) {
            const Run& a = runs[i];
            const Run& b = runs[i + 1];
            if (!a.uniform || !b.uniform || a.color == b.color || std::abs(a.top - b.bottom) > continuity_tolerance) {
                ++i;
                continue;
            }
            const float ha = a.top - a.bottom, hb = b.top - b.bottom;
            size_t      end = i + 2;
            bool periodic = std::abs(a.top - b.bottom) <= epsilon;
            while (end < runs.size()) {
                const Run&  r        = runs[end];
                const bool  first    = (end - i) % 2 == 0;
                const float expected = first ? ha : hb;
                if (!r.uniform || r.color != (first ? a.color : b.color) || std::abs(r.bottom - runs[end - 1].top) > continuity_tolerance ||
                    (!variable_sublayers && std::abs(r.top - r.bottom - expected) > std::max(epsilon, expected * 0.005f)))
                    break;
                periodic = periodic && std::abs(r.bottom - runs[end - 1].top) <= epsilon &&
                    std::abs(r.top - r.bottom - expected) <= std::max(epsilon, expected * 0.005f);
                ++end;
            }

            if ((!variable_sublayers && end < runs.size()) || (variable_sublayers && !periodic)) {
                size_t repeated_end = process_repeated_pairs(i, variable_sublayers ? i : end);
                // A model/base boundary can clip the first run. On a gradient
                // plate, recover the repeating tail before fitting a gradient.
                if (variable_sublayers && repeated_end == i && i + 6 < end)
                    repeated_end = process_repeated_pairs(i + 1, i + 1);
                if (repeated_end > i + 1) {
                    i = repeated_end;
                    continue;
                }
            }
            end = i + ((end - i) / 2) * 2;
            if (end - i < 6) {
                ++i;
                continue;
            }
            if (variable_sublayers && !periodic) {
                process_gradient(i, end);
                i = end;
                continue;
            }
            const Pattern pattern{a.color, b.color, {a.bottom, ha + hb, ha / (ha + hb), runs[end - 1].top}};
            const auto id = static_cast<unsigned int>(result.patterns.size());
            result.patterns.push_back(pattern);
            for (size_t r = i; r < end; ++r)
                for (size_t k = runs[r].begin; k < runs[r].end; ++k)
                    result.ids[order[k]] = id;
            i = end;
        }
        runs.clear();
    };
    for (size_t begin = 0; begin < order.size();) {
        const Sample& first = segments[order[begin]];
        if (begin > 0) {
            const Sample& previous = segments[order[begin - 1]];
            if (first.object_id != previous.object_id || first.role != previous.role)
                process();
        }
        size_t end     = begin + 1;
        bool   uniform = true;
        while (end < order.size()) {
            const Sample& s = segments[order[end]];
            if (s.object_id != first.object_id || s.role != first.role || std::abs(s.z - first.z) >= epsilon)
                break;
            uniform = uniform && s.color == first.color && std::abs(s.height - first.height) < epsilon;
            ++end;
        }
        const float bottom = first.z - first.height;
        if (!runs.empty() && uniform && runs.back().uniform && runs.back().color == first.color &&
            std::abs(runs.back().top - bottom) < continuity_tolerance) {
            runs.back().top = first.z;
            runs.back().end = end;
        } else
            runs.push_back({bottom, first.z, first.color, begin, end, uniform});
        begin = end;
    }
    process();
    return result;
}

}
#endif
