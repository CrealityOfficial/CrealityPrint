#ifndef slic3r_ExtrusionProcessor_hpp_
#define slic3r_ExtrusionProcessor_hpp_

// This algorithm is copied from PrusaSlicer, original author is Pavel Mikus(pavel.mikus.mail@seznam.cz)

#include "../AABBTreeLines.hpp"
//#include "../SupportSpotsGenerator.hpp"
#include "../libslic3r.h"
#include "../ExtrusionEntity.hpp"
#include "../Layer.hpp"
#include "../Point.hpp"
#include "../SVG.hpp"
#include "../BoundingBox.hpp"
#include "../Polygon.hpp"
#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../Config.hpp"

#include <algorithm>
#include <array>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Slic3r {

namespace MultiDiameter {
// The shadow stores native paths only on their actual terminal layer. Footprints
// therefore exclude future coarse bands and native travel-only connections.
inline void append_execution_footprint(const ExtrusionEntity &entity, Polygons &out)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (!path->is_force_no_extrusion())
            path->polygons_covered_by_width(out, 0.f);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            append_execution_footprint(path, out);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multi->paths)
            append_execution_footprint(path, out);
    } else if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            append_execution_footprint(*child, out);
    }
}

inline ExPolygons execution_layer_footprint(const Layer &layer)
{
    Polygons paths;
    for (const LayerRegion *region : layer.regions()) {
        append_execution_footprint(region->perimeters, paths);
        append_execution_footprint(region->thin_fills, paths);
        append_execution_footprint(region->fills, paths);
    }
    return union_ex(paths);
}
} // namespace MultiDiameter

struct ExtendedPoint
{
    Vec2d position;
    float distance;
    float curvature;
};

// One segment can add p0 and p1, in that order. Own the results until the
// caller concatenates segments in source order; workers never append to points.
struct ExtendedPointSegmentResult
{
    std::array<ExtendedPoint, 2> points{{
        {Vec2d::Zero(), 0.f, 0.f}, {Vec2d::Zero(), 0.f, 0.f}
    }};
    size_t count = 0;
};

class ExtendedPointGeometry
{
public:
    // Scheduling gate only, not a measured performance crossover.
    static constexpr size_t parallel_min_points = 128;

    template<bool SIGNED_DISTANCE, typename L>
    static ExtendedPointSegmentResult subdivide(
        const ExtendedPoint& curr, const ExtendedPoint& next,
        const AABBTreeLines::LinesDistancer<L>& unscaled_prev_layer,
        float boundary_offset, float min_distance, double min_spacing)
    {
        using AABBScalar = typename AABBTreeLines::LinesDistancer<L>::Scalar;
        ExtendedPointSegmentResult result;
        if ((curr.distance > -boundary_offset && curr.distance < boundary_offset + 2.0f) ||
            (next.distance > -boundary_offset && next.distance < boundary_offset + 2.0f)) {
            double line_len = (next.position - curr.position).norm();
            // ORCA: Segment path to smaller lines by adding additional points only if the path has an overhang that
            // will trigger a slowdown and the path is also reasonably large, i.e. 2mm in length or more
            // If there is no overhang in the start/end point, dont segment it.
            // Ignore this check if the control of segmentation for overhangs is disabled (min_distance=-1)
            if ((min_distance > 0 && ((std::abs(curr.distance) > min_distance) || (std::abs(next.distance) > min_distance)) &&
                 line_len >= 2.f) || (min_distance <= 0 && line_len > 4.0f)) {
                double a0 = std::clamp((curr.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                double a1 = std::clamp(1.0f - (next.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                double t0 = std::min(a0, a1);
                double t1 = std::max(a0, a1);

                if (t0 < 1.0) {
                    Vec2d p0    = curr.position + t0 * (next.position - curr.position);
                    auto [p0_dist, p0_near_l,
                          p0_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p0.cast<AABBScalar>());
                    ExtendedPoint new_p{};
                    new_p.position = p0;
                    new_p.distance = float(p0_dist + boundary_offset);
                    // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed
                    // change or if this option is disabled (min_distance<=0)
                    if ((std::abs(p0_dist) > min_distance) || (min_distance <= 0)) {
                        // ORCA: also filter out points that are introduced to the start of the path when their distance from the start
                        // point is not meaningful
                        if ((p0 - curr.position).norm() > min_spacing && (next.position - p0).norm() > min_spacing) {
                            result.points[result.count++] = new_p;
                        }
                    }
                }
                if (t1 > 0.0) {
                    Vec2d p1    = curr.position + t1 * (next.position - curr.position);
                    auto [p1_dist, p1_near_l,
                          p1_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p1.cast<AABBScalar>());
                    ExtendedPoint new_p{};
                    new_p.position = p1;
                    new_p.distance = float(p1_dist + boundary_offset);
                    // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed
                    // change or if this option is disabled (min_distance<=0)
                    if ((std::abs(p1_dist) > min_distance) || (min_distance <= 0)) {
                        // ORCA: filter out points that are introduced to the end of the path when their distance from the end point is
                        // not meaningful
                        if ((p1 - curr.position).norm() > min_spacing && (next.position - p1).norm() > min_spacing) {
                            result.points[result.count++] = new_p;
                        }
                    }
                }
            }
        }
        return result;
    }
};

template<bool SCALED_INPUT, bool ADD_INTERSECTIONS, bool PREV_LAYER_BOUNDARY_OFFSET, bool SIGNED_DISTANCE, typename POINTS, typename L>
std::vector<ExtendedPoint> estimate_points_properties(const POINTS                           &input_points,
                                                      const AABBTreeLines::LinesDistancer<L> &unscaled_prev_layer,
                                                      float                                   flow_width,
                                                      float                                   max_line_length = -1.0f,
                                                      float                                   min_distance    = -1.0f,
                                                      bool                                    parallel_geometry = false,
                                                      bool                                    compute_curvature = true)
{
    if (input_points.empty())
        return {};
    bool   looped     = input_points.front() == input_points.back();
    std::function<size_t(size_t,size_t)> get_prev_index = [](size_t idx, size_t count) {
        if (idx > 0) {
            return idx - 1;
        } else
            return idx;
    };
    if (looped) {
        get_prev_index = [](size_t idx, size_t count) {
            if (idx == 0)
                idx = count;
            return --idx;
        };
    };
    std::function<size_t(size_t,size_t)> get_next_index = [](size_t idx, size_t size) {
        if (idx + 1 < size) {
            return idx + 1;
        } else
            return idx;
    };
    if (looped) {
        get_next_index = [](size_t idx, size_t count) {
            if (++idx == count)
                idx = 0;
            return idx;
        };
    };

    using P = typename POINTS::value_type;
    // ORCA:
    // minimum spacing threshold for any newly generated points
    // Setting the minimum spacing to be 25% of the flow width ensures the points are spaced far enough apart
    // to avoid micro stutters while the movement of the print head is still fine-grained enough to maintain
    // print quality.
    double min_spacing = flow_width * 0.25;

    using AABBScalar = typename AABBTreeLines::LinesDistancer<L>::Scalar;
    float boundary_offset = PREV_LAYER_BOUNDARY_OFFSET ? 0.5 * flow_width : 0.0f;
    auto  maybe_unscale   = [](const P &p) { return SCALED_INPUT ? unscaled(p) : p.template cast<double>(); };

    // Only the export caller opts in. The tree and original points stay fixed
    // until parallel_for joins; support analysis retains the serial query path.
    std::vector<ExtendedPoint> sampled_points;
    if (parallel_geometry && input_points.size() >= ExtendedPointGeometry::parallel_min_points) {
        sampled_points.resize(input_points.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, input_points.size(), 64),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    ExtendedPoint point{maybe_unscale(input_points[i])};
                    auto [distance, nearest_line, x] = unscaled_prev_layer.template
                        distance_from_lines_extra<SIGNED_DISTANCE>(point.position.cast<AABBScalar>());
                    point.distance = distance + boundary_offset;
                    sampled_points[i] = point;
                }
            });
    }

    std::vector<ExtendedPoint> points;
    points.reserve(input_points.size() * (ADD_INTERSECTIONS ? 1.5 : 1));

    {
        ExtendedPoint start_point{maybe_unscale(input_points.front())};
        if (!sampled_points.empty()) {
            start_point = sampled_points.front();
        } else {
            auto [distance, nearest_line, x] = unscaled_prev_layer.template
                distance_from_lines_extra<SIGNED_DISTANCE>(start_point.position.cast<AABBScalar>());
            start_point.distance = distance + boundary_offset;
        }
        points.push_back(start_point);
    }
    for (size_t i = 1; i < input_points.size(); i++) {
        ExtendedPoint next_point{maybe_unscale(input_points[i])};
        if (!sampled_points.empty()) {
            next_point = sampled_points[i];
        } else {
            auto [distance, nearest_line, x] = unscaled_prev_layer.template
                distance_from_lines_extra<SIGNED_DISTANCE>(next_point.position.cast<AABBScalar>());
            next_point.distance = distance + boundary_offset;
        }

        // Intersection handling
        if (ADD_INTERSECTIONS &&
            ((points.back().distance > boundary_offset + EPSILON) != (next_point.distance > boundary_offset + EPSILON))) {
            const ExtendedPoint &prev_point    = points.back();
            auto                 intersections = unscaled_prev_layer.template intersections_with_line<true>(
                L{prev_point.position.cast<AABBScalar>(), next_point.position.cast<AABBScalar>()});
            for (const auto &intersection : intersections) {
                ExtendedPoint p{};
                p.position = intersection.first.template cast<double>();
                p.distance = boundary_offset;
                // ORCA: Filter out points that are introduced at intersections if their distance from the previous or next point is not meaningful
                if ((p.position - prev_point.position).norm() > min_spacing && (next_point.position - p.position).norm() > min_spacing) {
                    points.push_back(p);
                }
            }
        }
        points.push_back(next_point);
    }

    // Segmentation handling
    if (PREV_LAYER_BOUNDARY_OFFSET && ADD_INTERSECTIONS) {
        std::vector<ExtendedPoint> new_points;
        const size_t segment_count = points.size() - 1;
        if (parallel_geometry && segment_count >= ExtendedPointGeometry::parallel_min_points) {
            std::vector<size_t> candidates;
            for (size_t i = 0; i < segment_count; ++i) {
                const auto& curr = points[i];
                const auto& next = points[i + 1];
                if ((curr.distance > -boundary_offset && curr.distance < boundary_offset + 2.0f) ||
                    (next.distance > -boundary_offset && next.distance < boundary_offset + 2.0f)) {
                    const double line_len = (next.position - curr.position).norm();
                    if ((min_distance > 0 && ((std::abs(curr.distance) > min_distance) || (std::abs(next.distance) > min_distance)) &&
                         line_len >= 2.f) || (min_distance <= 0 && line_len > 4.0f))
                        candidates.push_back(i);
                }
            }
            if (candidates.empty()) {
                // No inserted points: retain the original sequence without copying it.
                new_points = std::move(points);
            } else if (candidates.size() < ExtendedPointGeometry::parallel_min_points) {
                new_points.reserve(points.size() * 2);
                new_points.push_back(points.front());
                size_t candidate = 0;
                for (size_t i = 0; i < segment_count; ++i) {
                    if (candidate < candidates.size() && candidates[candidate] == i) {
                        const auto segment = ExtendedPointGeometry::subdivide<SIGNED_DISTANCE>(
                            points[i], points[i + 1], unscaled_prev_layer,
                            boundary_offset, min_distance, min_spacing);
                        for (size_t j = 0; j < segment.count; ++j)
                            new_points.push_back(segment.points[j]);
                        ++candidate;
                    }
                    new_points.push_back(points[i + 1]);
                }
            } else {
                new_points.reserve(points.size() * 2);
                new_points.push_back(points.front());
                std::vector<ExtendedPointSegmentResult> segments(candidates.size());
                tbb::parallel_for(tbb::blocked_range<size_t>(0, candidates.size(), 64),
                    [&](const tbb::blocked_range<size_t>& range) {
                        for (size_t k = range.begin(); k != range.end(); ++k) {
                            const size_t i = candidates[k];
                            segments[k] = ExtendedPointGeometry::subdivide<SIGNED_DISTANCE>(
                                points[i], points[i + 1], unscaled_prev_layer,
                                boundary_offset, min_distance, min_spacing);
                        }
                    });
                size_t candidate = 0;
                for (size_t i = 0; i < segment_count; ++i) {
                    if (candidate < candidates.size() && candidates[candidate] == i) {
                        const auto& segment = segments[candidate++];
                        for (size_t j = 0; j < segment.count; ++j)
                            new_points.push_back(segment.points[j]);
                    }
                    new_points.push_back(points[i + 1]);
                }
            }
        } else {
            new_points.reserve(points.size() * 2);
            new_points.push_back(points.front());
            for (int point_idx = 0; point_idx < int(points.size()) - 1; ++point_idx) {
                const ExtendedPoint &curr = points[point_idx];
                const ExtendedPoint &next = points[point_idx + 1];

                if ((curr.distance > -boundary_offset && curr.distance < boundary_offset + 2.0f) ||
                    (next.distance > -boundary_offset && next.distance < boundary_offset + 2.0f)) {
                    double line_len = (next.position - curr.position).norm();
                    // ORCA: Segment path to smaller lines by adding additional points only if the path has an overhang that
                    // will trigger a slowdown and the path is also reasonably large, i.e. 2mm in length or more
                    // If there is no overhang in the start/end point, dont segment it.
                    // Ignore this check if the control of segmentation for overhangs is disabled (min_distance=-1)
                    if ((min_distance > 0 && ((std::abs(curr.distance) > min_distance) || (std::abs(next.distance) > min_distance)) &&
                         line_len >= 2.f) || (min_distance <= 0 && line_len > 4.0f)) {
                        double a0 = std::clamp((curr.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                        double a1 = std::clamp(1.0f - (next.distance + 3 * boundary_offset) / line_len, 0.0, 1.0);
                        double t0 = std::min(a0, a1);
                        double t1 = std::max(a0, a1);

                        if (t0 < 1.0) {
                            Vec2d p0    = curr.position + t0 * (next.position - curr.position);
                            auto [p0_dist, p0_near_l,
                                  p0_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p0.cast<AABBScalar>());
                            ExtendedPoint new_p{};
                            new_p.position = p0;
                            new_p.distance = float(p0_dist + boundary_offset);
                            // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed
                            // change or if this option is disabled (min_distance<=0)
                            if ((std::abs(p0_dist) > min_distance) || (min_distance <= 0)) {
                                // ORCA: also filter out points that are introduced to the start of the path when their distance from the start
                                // point is not meaningful
                                if ((p0 - curr.position).norm() > min_spacing && (next.position - p0).norm() > min_spacing) {
                                    new_points.push_back(new_p);
                                }
                            }
                        }
                        if (t1 > 0.0) {
                            Vec2d p1    = curr.position + t1 * (next.position - curr.position);
                            auto [p1_dist, p1_near_l,
                                  p1_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(p1.cast<AABBScalar>());
                            ExtendedPoint new_p{};
                            new_p.position = p1;
                            new_p.distance = float(p1_dist + boundary_offset);
                            // ORCA: only create a new point in the path if the new point overhang distance will be used to generate a speed
                            // change or if this option is disabled (min_distance<=0)
                            if ((std::abs(p1_dist) > min_distance) || (min_distance <= 0)) {
                                // ORCA: filter out points that are introduced to the end of the path when their distance from the end point is
                                // not meaningful
                                if ((p1 - curr.position).norm() > min_spacing && (next.position - p1).norm() > min_spacing) {
                                    new_points.push_back(new_p);
                                }
                            }
                        }
                    }
                }
                new_points.push_back(next);
            }
        }
        points = std::move(new_points);
    }

    // Maximum line length handling
    if (max_line_length > 0) {
        std::vector<ExtendedPoint> new_points;
        new_points.reserve(points.size() * 2);
        {
            for (size_t i = 0; i + 1 < points.size(); i++) {
                const ExtendedPoint &curr = points[i];
                const ExtendedPoint &next = points[i + 1];
                new_points.push_back(curr);
                double len             = (next.position - curr.position).squaredNorm();
                double t               = sqrt((max_line_length * max_line_length) / len);
                size_t new_point_count = 1.0 / t;
                for (size_t j = 1; j < new_point_count + 1; j++) {
                    Vec2d pos  = curr.position * (1.0 - j * t) + next.position * (j * t);
                    auto [p_dist, p_near_l,
                          p_x] = unscaled_prev_layer.template distance_from_lines_extra<SIGNED_DISTANCE>(pos.cast<AABBScalar>());
                    ExtendedPoint new_p{};
                    new_p.position = pos;
                    new_p.distance = float(p_dist + boundary_offset);
                    // ORCA: Filter out points that are introduced if their distance from the previous or next point is not meaningful
                    if ((pos - curr.position).norm() > min_spacing && (next.position - pos).norm() > min_spacing) {
                        new_points.push_back(new_p);
                    }
                }
            }
            new_points.push_back(points.back());
        }
        points = std::move(new_points);
    }

    // Export quality consumes only position and distance; support callers retain curvature.
    if (!compute_curvature)
        return points;

    // Curvature calculation
    float accumulated_distance = 0;
    std::vector<float> distances_for_curvature(points.size());
    for (size_t point_idx = 0; point_idx < points.size(); ++point_idx) {
        const ExtendedPoint &a = points[point_idx];
        const ExtendedPoint &b = points[get_prev_index(point_idx, points.size())];

        distances_for_curvature[point_idx] = (b.position - a.position).norm();
        accumulated_distance += distances_for_curvature[point_idx];
    }

    if (accumulated_distance > EPSILON)
        for (float window_size : {3.0f, 9.0f, 16.0f}) {
            for (int point_idx = 0; point_idx < int(points.size()); ++point_idx) {
                ExtendedPoint &current = points[point_idx];

                Vec2d back_position = current.position;
                {
                    size_t back_point_index = point_idx;
                    float  dist_backwards   = 0;
                    while (dist_backwards < window_size * 0.5 && back_point_index != get_prev_index(back_point_index, points.size())) {
                        float line_dist = distances_for_curvature[get_prev_index(back_point_index, points.size())];
                        if (dist_backwards + line_dist > window_size * 0.5) {
                            back_position = points[back_point_index].position +
                                            (window_size * 0.5 - dist_backwards) *
                                                (points[get_prev_index(back_point_index, points.size())].position -
                                                 points[back_point_index].position)
                                                    .normalized();
                            dist_backwards += window_size * 0.5 - dist_backwards + EPSILON;
                        } else {
                            dist_backwards += line_dist;
                            back_point_index = get_prev_index(back_point_index, points.size());
                        }
                    }
                }

                Vec2d front_position = current.position;
                {
                    size_t front_point_index = point_idx;
                    float  dist_forwards     = 0;
                    while (dist_forwards < window_size * 0.5 && front_point_index != get_next_index(front_point_index, points.size())) {
                        float line_dist = distances_for_curvature[front_point_index];
                        if (dist_forwards + line_dist > window_size * 0.5) {
                            front_position = points[front_point_index].position +
                                             (window_size * 0.5 - dist_forwards) *
                                                 (points[get_next_index(front_point_index, points.size())].position -
                                                  points[front_point_index].position)
                                                     .normalized();
                            dist_forwards += window_size * 0.5 - dist_forwards + EPSILON;
                        } else {
                            dist_forwards += line_dist;
                            front_point_index = get_next_index(front_point_index, points.size());
                        }
                    }
                }

                float new_curvature = angle(current.position - back_position, front_position - current.position) / window_size;
                if (abs(current.curvature) < abs(new_curvature)) {
                    current.curvature = new_curvature;
                }
            }
        }

    return points;
}

struct ProcessedPoint
{
    Point p;
    float speed = 1.0f;
    float overlap = 1.0f;
};

class ExtrusionQualityEstimator
{
    // The print owns these immutable layers throughout generation. Skipped and
    // replayed layers must advance the window but need no spatial index.
    struct Window {
        const Layer* previous = nullptr;
        const Layer* current = nullptr;
        std::optional<AABBTreeLines::LinesDistancer<Linef>> boundaries;
        std::optional<AABBTreeLines::LinesDistancer<CurledLine>> curled;
    };
    std::unordered_map<const PrintObject *, Window> windows;
    const PrintObject* current_object = nullptr;

public:
    void set_current_object(const PrintObject *object) { current_object = object; }

    void prepare_for_new_layer(const PrintObject * obj, const Layer *layer)
    {
        if (layer == nullptr) return;
        auto& window = windows[obj];
        window.previous = window.current;
        window.current = layer;
        window.boundaries.reset();
        window.curled.reset();
    }

    const Layer* previous_layer() const
    {
        const auto it = windows.find(current_object);
        return it == windows.end() ? nullptr : it->second.previous;
    }

    // Explicit actual support for merged-band export. No fine-layer cache advance.
    // Curled-edge predictions from the original fine grid are not transferable.
    void prepare_for_support_geometry(const PrintObject *object, const ExPolygons &support)
    {
        auto& window = windows[object];
        // An explicit footprint has no fine-layer identity for motion reuse.
        window.previous = nullptr;
        window.boundaries.emplace(to_unscaled_linesf(support));
        window.curled.emplace();
    }

    std::vector<ProcessedPoint> estimate_extrusion_quality(const ExtrusionPath                &path,
                                                           const ConfigOptionPercents         &overlaps,
                                                           const ConfigOptionFloatsOrPercents &speeds,
                                                           float                               ext_perimeter_speed,
                                                           float                               original_speed,
                                                           bool								   slowdown_for_curled_edges)
    {
        size_t                               speed_sections_count = std::min(overlaps.values.size(), speeds.values.size());
        std::vector<std::pair<float, float>> speed_sections;
        
        
        
        for (size_t i = 0; i < speed_sections_count; i++) {
            float distance = path.width * (1.0 - (overlaps.get_at(i) / 100.0));
            float speed    = speeds.get_at(i).percent ? (ext_perimeter_speed * speeds.get_at(i).value / 100.0) : speeds.get_at(i).value;
            speed_sections.push_back({distance, speed});
        }
        std::sort(speed_sections.begin(), speed_sections.end(),
                  [](const std::pair<float, float> &a, const std::pair<float, float> &b) { 
                    if (a.first == b.first) {
                        return a.second > b.second;
                    }
                    return a.first < b.first; });

        std::pair<float, float> last_section{INFINITY, 0};
        for (auto &section : speed_sections) {
            if (section.first == last_section.first) {
                section.second = last_section.second;
            } else {
                last_section = section;
            }
        }

        // Orca: Find the smallest overhang distance where speed adjustments begin
        float smallest_distance_with_lower_speed = std::numeric_limits<float>::infinity(); // Initialize to a large value
        bool  found                              = false;
        for (const auto& section : speed_sections) {
            if (section.second <= original_speed) {
                if (section.first < smallest_distance_with_lower_speed) {
                    smallest_distance_with_lower_speed = section.first;
                    found                              = true;
                }
            }
        }

        // If a meaningful (i.e. needing slowdown) overhang distance was not found, then we shouldn't split the lines
        if (!found)
            smallest_distance_with_lower_speed = -1.f;

        // Orca: Pass to the point properties estimator the smallest ovehang distance that triggers a slowdown (smallest_distance_with_lower_speed)
        // Resolve maps on the caller thread before workers borrow read-only trees.
        auto& window = windows[current_object];
        if (!window.boundaries) {
            if (window.previous) window.boundaries.emplace(to_unscaled_linesf(window.previous->lslices));
            else window.boundaries.emplace();
        }
        if (slowdown_for_curled_edges && !window.curled) {
            if (window.previous) window.curled.emplace(window.previous->curled_lines);
            else window.curled.emplace();
        }
        const auto& boundary_tree = *window.boundaries;
        const auto* curled_tree = slowdown_for_curled_edges ? &*window.curled : nullptr;
        std::vector<ExtendedPoint> extended_points =
            estimate_points_properties<true, true, true, true>(path.polyline.points, boundary_tree, path.width, -1, smallest_distance_with_lower_speed, true, false);
        const auto width_inv = 1.0f / path.width;
        std::vector<ProcessedPoint> processed_points(extended_points.size());
        const auto process_points = [&](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i != range.end(); ++i) {
            const ExtendedPoint &curr = extended_points[i];
            const ExtendedPoint &next = extended_points[i + 1 < extended_points.size() ? i + 1 : i];
            
            float artificial_distance_to_curled_lines = 0.0;
            if(slowdown_for_curled_edges) {
                // The following code artifically increases the distance to provide slowdown for extrusions that are over curled lines
                const double dist_limit = 10.0 * path.width;
				{
				Vec2d middle = 0.5 * (curr.position + next.position);
				auto line_indices = curled_tree->all_lines_in_radius(Point::new_scale(middle), scale_(dist_limit));
					if (!line_indices.empty()) {
						double len   = (next.position - curr.position).norm();
						// For long lines, there is a problem with the additional slowdown. If by accident, there is small curled line near the middle of this long line
                        //  The whole segment gets slower unnecesarily. For these long lines, we do additional check whether it is worth slowing down.
                        // NOTE that this is still quite rough approximation, e.g. we are still checking lines only near the middle point
                        // TODO maybe split the lines into smaller segments before running this alg? but can be demanding, and GCode will be huge
                        if (len > 2) {
                            Vec2d dir   = Vec2d(next.position - curr.position) / len;
                            Vec2d right = Vec2d(-dir.y(), dir.x());

                            Polygon box_of_influence = {
                                scaled(Vec2d(curr.position + right * dist_limit)),
                                scaled(Vec2d(next.position + right * dist_limit)),
                                scaled(Vec2d(next.position - right * dist_limit)),
                                scaled(Vec2d(curr.position - right * dist_limit)),
                            };

                            double projected_lengths_sum = 0;
                            for (size_t idx : line_indices) {
                                const CurledLine &line   = curled_tree->get_line(idx);
                                Lines             inside = intersection_ln({{line.a, line.b}}, {box_of_influence});
                                if (inside.empty())
                                    continue;
                                double projected_length = abs(dir.dot(unscaled(Vec2d((inside.back().b - inside.back().a).cast<double>()))));
                                projected_lengths_sum += projected_length;
                            }
                            if (projected_lengths_sum < 0.4 * len) {
                                line_indices.clear();
                            }
                        }
                    
                        for (size_t idx : line_indices) {
                            const CurledLine &line                 = curled_tree->get_line(idx);
                            float             distance_from_curled = unscaled(line_alg::distance_to(line, Point::new_scale(middle)));
                            float             dist                 = path.width * (1.0 - (distance_from_curled / dist_limit)) *
                                     (1.0 - (distance_from_curled / dist_limit)) *
                                     (line.curled_height / (path.height * 10.0f)); // max_curled_height_factor from SupportSpotGenerator
                            artificial_distance_to_curled_lines = std::max(artificial_distance_to_curled_lines, dist);
                        }
					}
				}
			}	

            auto calculate_speed = [&speed_sections, &original_speed](float distance) {
                float final_speed;
                if (distance <= speed_sections.front().first) {
                    final_speed = original_speed;
                } else if (distance >= speed_sections.back().first) {
                    final_speed = speed_sections.back().second;
                } else {
                    size_t section_idx = 0;
                    while (distance > speed_sections[section_idx + 1].first) {
                        section_idx++;
                    }
                    float t = (distance - speed_sections[section_idx].first) /
                              (speed_sections[section_idx + 1].first - speed_sections[section_idx].first);
                    t           = std::clamp(t, 0.0f, 1.0f);
                    final_speed = (1.0f - t) * speed_sections[section_idx].second + t * speed_sections[section_idx + 1].second;
                }
                return round(final_speed);
            };
            
            float extrusion_speed = std::min(calculate_speed(curr.distance), calculate_speed(next.distance));
            if(slowdown_for_curled_edges) {
                float curled_speed = calculate_speed(artificial_distance_to_curled_lines);
                extrusion_speed       = std::min(curled_speed, extrusion_speed); // adjust extrusion speed based on what is smallest - the calculated overhang speed or the artificial curled speed
            }
            
            float overlap = std::min(1 - (curr.distance+artificial_distance_to_curled_lines) * width_inv, 1 - (next.distance+artificial_distance_to_curled_lines) * width_inv);
			
            processed_points[i] = { scaled(curr.position), extrusion_speed, overlap };
        }
        };
        if (!slowdown_for_curled_edges || extended_points.size() < ExtendedPointGeometry::parallel_min_points)
            process_points(tbb::blocked_range<size_t>(0, extended_points.size()));
        else
            tbb::parallel_for(tbb::blocked_range<size_t>(0, extended_points.size(), 64), process_points);
        // Keep path boundaries exact: the floating-point round trip may truncate
        // a coordinate and break continuity with the adjacent extrusion path.
        if (!processed_points.empty()) {
            processed_points.front().p = path.first_point();
            processed_points.back().p = path.last_point();
        }
        return processed_points;
    }
};

} // namespace Slic3r

#endif // slic3r_ExtrusionProcessor_hpp_
