#include "TextureMappingLineWidthGeometry.hpp"

#include "AABBTreeLines.hpp"
#include "Int128.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

namespace Slic3r {
namespace {
constexpr size_t invalid_index = size_t(-1);

double cross(const Vec2d &a, const Vec2d &b)
{
    return a.x() * b.y() - a.y() * b.x();
}

std::optional<Point> quantize(const Vec2d &point)
{
    const Vec2d scaled = point / SCALING_FACTOR;
    if (!scaled.allFinite() || scaled.minCoeff() < double(std::numeric_limits<coord_t>::lowest()) ||
        scaled.maxCoeff() > double(std::numeric_limits<coord_t>::max()))
        return std::nullopt;
    return Point(coord_t(std::llround(scaled.x())), coord_t(std::llround(scaled.y())));
}

Vec2d direction_mm(const Point &a, const Point &b)
{
    return (b.cast<double>() - a.cast<double>()) * SCALING_FACTOR;
}

double segment_length(const Point &a, const Point &b)
{
    return direction_mm(a, b).norm();
}

double point_segment_distance(const Vec2d &point, const Vec2d &a, const Vec2d &b)
{
    const Vec2d direction = b - a;
    const double length_squared = direction.squaredNorm();
    if (length_squared == 0.0)
        return (point - a).norm();
    return (point - (a + std::clamp((point - a).dot(direction) / length_squared, 0.0, 1.0) * direction)).norm();
}

double segment_distance(const Point &a, const Point &b, const Point &c, const Point &d)
{
    const Vec2d aa = unscale(a), bb = unscale(b), cc = unscale(c), dd = unscale(d);
    const Vec2d ab = bb - aa, cd = dd - cc;
    const double den = cross(ab, cd);
    if (std::abs(den) > 1e-15) {
        const double t = cross(cc - aa, cd) / den;
        const double u = cross(cc - aa, ab) / den;
        if (t >= 0.0 && t <= 1.0 && u >= 0.0 && u <= 1.0)
            return 0.0;
    }
    return std::min({point_segment_distance(aa, cc, dd), point_segment_distance(bb, cc, dd),
                     point_segment_distance(cc, aa, bb), point_segment_distance(dd, aa, bb)});
}

// Recheck complete original chords with unrounded finite-segment projections.
// Also require monotone angular coverage before using a fitted arc, keeping
// final-path tolerance independent of simplification and integer projections.
bool motion_run_fitting_within_tolerance(const Points &source, const Polyline &fitted,
                                         double tolerance, const std::function<void()> &cancel)
{
    if (fitted.points.size() < 2 || fitted.points.front() != source.front() ||
        fitted.points.back() != source.back() || fitted.fitting_result.empty())
        return false;
    std::vector<size_t> source_indices;
    source_indices.reserve(fitted.points.size());
    size_t source_index = 0;
    for (const Point &point : fitted.points) {
        while (source_index < source.size() && source[source_index] != point)
            ++source_index;
        if (source_index == source.size())
            return false;
        source_indices.push_back(source_index++);
    }
    if (source_indices.back() + 1 != source.size())
        return false;

    size_t previous_end = 0, operations = 0;
    for (const auto &part : fitted.fitting_result) {
        if (part.start_point_index != previous_end ||
            part.end_point_index <= part.start_point_index ||
            part.end_point_index >= fitted.points.size())
            return false;
        previous_end = part.end_point_index;
        const bool arc_move = part.path_type == EMovePathType::Arc_move_cw ||
                              part.path_type == EMovePathType::Arc_move_ccw;
        if (!arc_move && part.path_type != EMovePathType::Linear_move)
            return false;
        const auto &arc = part.arc_data;
        if (arc_move && (!arc.is_valid() || !std::isfinite(arc.radius) || arc.radius <= 0.0 ||
            !std::isfinite(arc.length) || arc.length <= 0.0 ||
            arc.start_point != fitted.points[part.start_point_index] ||
            arc.end_point != fitted.points[part.end_point_index] ||
            arc.start_point == arc.end_point ||
            (arc.direction != (part.path_type == EMovePathType::Arc_move_ccw ?
                               ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW))))
            return false;
        double angular_sweep = 0.0, expected_sweep = 0.0;
        const double direction = part.path_type == EMovePathType::Arc_move_ccw ? 1.0 : -1.0;
        if (arc_move) {
            const Vec2d a = arc.start_point.cast<double>() - arc.center.cast<double>();
            const Vec2d b = arc.end_point.cast<double>() - arc.center.cast<double>();
            expected_sweep = std::atan2(direction * cross(a, b), a.dot(b));
            if (expected_sweep <= 0.0)
                expected_sweep += 2.0 * PI;
        }
        for (size_t i = part.start_point_index; i < part.end_point_index; ++i) {
            const Vec2d line_a = fitted.points[i].cast<double>();
            const Vec2d line_b = fitted.points[i + 1].cast<double>();
            if (line_a == line_b)
                return false;
            for (size_t j = source_indices[i]; j < source_indices[i + 1]; ++j) {
                if ((++operations & 255u) == 0 && cancel)
                    cancel();
                const Vec2d a = source[j].cast<double>();
                const Vec2d b = source[j + 1].cast<double>();
                if (!arc_move) {
                    if (point_segment_distance(a, line_a, line_b) > tolerance ||
                        point_segment_distance(b, line_a, line_b) > tolerance)
                        return false;
                    continue;
                }
                const Vec2d radial_a = a - arc.center.cast<double>();
                const Vec2d radial_b = b - arc.center.cast<double>();
                const Vec2d chord = radial_b - radial_a;
                const double length_squared = chord.squaredNorm();
                if (length_squared <= 0.0)
                    return false;
                const double t = std::clamp(-radial_a.dot(chord) / length_squared, 0.0, 1.0);
                const double minimum_radius = (radial_a + t * chord).norm();
                const double maximum_radius = std::max(radial_a.norm(), radial_b.norm());
                if (!std::isfinite(minimum_radius) || minimum_radius <= 0.0 ||
                    std::max(std::abs(minimum_radius - arc.radius),
                             std::abs(maximum_radius - arc.radius)) > tolerance)
                    return false;
                const double step = std::atan2(direction * cross(radial_a, radial_b),
                                               radial_a.dot(radial_b));
                if (step < -1e-12)
                    return false;
                angular_sweep += std::max(0.0, step);
                if (angular_sweep > expected_sweep + 1e-9)
                    return false;
            }
        }
        if (arc_move && std::abs(angular_sweep - expected_sweep) > 1e-9)
            return false;
    }
    return previous_end + 1 == fitted.points.size();
}

size_t motion_command_count(const Polyline &polyline)
{
    size_t count = 0;
    for (const auto &part : polyline.fitting_result)
        count += part.path_type == EMovePathType::Linear_move ?
            part.end_point_index - part.start_point_index : 1;
    return count;
}

// Only Mapping uses this final-path merge. Global ArcFitter keeps its existing
// policy; every proposal here is checked against the untouched source chords.
void merge_mapping_motion_arcs(const Points &source, Polyline &fitted,
                               double tolerance, const std::function<void()> &cancel)
{
    if (fitted.fitting_result.size() < 2)
        return;
    std::vector<size_t> source_indices;
    size_t source_index = 0;
    for (const Point &point : fitted.points) {
        while (source_index < source.size() && source[source_index] != point)
            ++source_index;
        if (source_index == source.size())
            return;
        source_indices.push_back(source_index++);
    }
    std::vector<double> source_lengths(source.size(), 0.0);
    for (size_t i = 1; i < source.size(); ++i)
        source_lengths[i] = source_lengths[i - 1] + Line(source[i - 1], source[i]).length();

    // Bound the extra work independently of the number of dense input samples.
    // Compact points only propose a circle; acceptance uses every source chord.
    constexpr size_t maximum_merge_attempts = 32;
    constexpr size_t maximum_candidate_points = 256;
    size_t attempts = 0;
    const auto is_arc = [](const PathFittingData &part) {
        return part.path_type == EMovePathType::Arc_move_cw ||
               part.path_type == EMovePathType::Arc_move_ccw;
    };
    const auto try_merge = [&](const PathFittingData &first, const PathFittingData &last,
                               PathFittingData &merged) {
        if (cancel)
            cancel();
        const size_t begin = first.start_point_index, end = last.end_point_index;
        const size_t source_begin = source_indices[begin], source_end = source_indices[end];
        if (source[source_begin] == source[source_end])
            return false;
        Polyline compact(Points(fitted.points.begin() + begin, fitted.points.begin() + end + 1));
        compact.simplify(tolerance);
        if (compact.points.size() < 3 || compact.points.size() > maximum_candidate_points)
            return false;
        ArcSegment arc;
        if (!ArcSegment::try_create_arc(compact.points, arc,
                source_lengths[source_end] - source_lengths[source_begin],
                DEFAULT_SCALED_MAX_RADIUS, tolerance, DEFAULT_ARC_LENGTH_PERCENT_TOLERANCE))
            return false;
        if (cancel)
            cancel();
        Polyline proposal(Points{source[source_begin], source[source_end]});
        const auto type = arc.direction == ArcDirection::Arc_Dir_CCW ?
            EMovePathType::Arc_move_ccw : EMovePathType::Arc_move_cw;
        proposal.fitting_result.push_back({0, 1, type, arc});
        if (!motion_run_fitting_within_tolerance(
                Points(source.begin() + source_begin, source.begin() + source_end + 1),
                proposal, tolerance, cancel))
            return false;
        merged = {begin, end, type, arc};
        return true;
    };

    std::vector<PathFittingData> merged_parts;
    const auto &parts = fitted.fitting_result;
    size_t next = 0;
    while (next < parts.size()) {
        if (cancel)
            cancel();
        PathFittingData current = parts[next++];
        while (next < parts.size() && attempts < maximum_merge_attempts) {
            bool accepted = false;
            for (size_t span = 1; span <= 2 && next + span <= parts.size() &&
                    attempts < maximum_merge_attempts; ++span) {
                // Try adjacent primitives, then an arc-line-arc window when a
                // short intervening line prevented the first pair from fitting.
                if (span == 1 ? (!is_arc(current) && !is_arc(parts[next])) :
                    (!is_arc(current) || is_arc(parts[next]) || !is_arc(parts[next + 1])))
                    continue;
                ++attempts;
                PathFittingData proposal;
                if (try_merge(current, parts[next + span - 1], proposal)) {
                    current = std::move(proposal);
                    next += span;
                    accepted = true;
                    break;
                }
            }
            if (!accepted)
                break;
        }
        merged_parts.push_back(std::move(current));
    }
    Polyline proposal(fitted);
    proposal.fitting_result = std::move(merged_parts);
    if (motion_command_count(proposal) < motion_command_count(fitted) &&
        motion_run_fitting_within_tolerance(source, proposal, tolerance, cancel))
        fitted = std::move(proposal);
}


struct WorkingSegment {
    Point start, end;
    size_t source { 0 };
    bool emit { true };
    bool starts_new_chain { false };
    size_t start_join_owner { invalid_index }, end_join_owner { invalid_index };
    bool geometry_changed { false };
    bool clipped { false };
    bool rolled_back { false };
    double width_mm { 0.0 };
    unsigned released_protection_anchors { 0 };
    // Only a same-edge midpoint rejected solely by the extrusion length floor.
    bool recoverable_short_sample_join { false };
};

struct TrimLocation {
    size_t segment { invalid_index };
    Point point { 0, 0 };
    double removed_mm { 0.0 };
};

struct GeometryIssue {
    const char *reason { nullptr };
    size_t first { invalid_index }, second { invalid_index };
    Vec2d position { 0.0, 0.0 };
};
} // namespace

void texture_mapping_compact_line_width_wipe_path(Polyline &path, double scaled_tolerance)
{
    Points &points = path.points;
    if (points.size() < 3)
        return;
    const auto redundant_middle = [](const Point &a, const Point &b, const Point &c) {
        // Being between the endpoints excludes reversals without a dot product
        // or coordinate subtraction in coord_t. Keep zero-length boundaries.
        if (a == b || b == c ||
            b.x() < std::min(a.x(), c.x()) || b.x() > std::max(a.x(), c.x()) ||
            b.y() < std::min(a.y(), c.y()) || b.y() > std::max(a.y(), c.y()))
            return false;
        // Widen before subtracting, then use an exact determinant. A floating
        // cross product may round a small real corner to zero at large coordinates.
        return Int128::sign_determinant_2x2_filtered(
            int64_t(b.x()) - int64_t(a.x()), int64_t(b.y()) - int64_t(a.y()),
            int64_t(c.x()) - int64_t(b.x()), int64_t(c.y()) - int64_t(b.y())) == 0;
    };
    size_t write = 1;
    for (size_t read = 1; read < points.size(); ++read) {
        const Point point = points[read];
        if (write >= 2 && redundant_middle(points[write - 2], points[write - 1], point))
            points[write - 1] = point;
        else
            points[write++] = point;
    }
    if (write != points.size()) {
        points.resize(write);
        // The stored wipe is emitted as lines; discarded point indices must
        // not survive in optional metadata when the chain is reversed later.
        path.fitting_result.clear();
    }
    if (!std::isfinite(scaled_tolerance) || scaled_tolerance <= 0.0 || points.size() < 3)
        return;

    // DP only proposes a wipe polyline. Keep its work bounded, anchor sharp
    // turns and zero-length boundaries, and retain the original closed seam.
    constexpr size_t maximum_chunk_points = 256;
    const size_t original_size = points.size();
    const size_t closed_anchor = points.front() == points.back() ?
        (original_size - 1) / 2 : original_size - 1;
    size_t begin = 0;
    write = 0;
    while (begin + 1 < original_size) {
        size_t end = begin + 1;
        while (end + 1 < original_size && end - begin + 1 < maximum_chunk_points &&
               end != closed_anchor) {
            const Vec2d incoming = points[end].cast<double>() - points[end - 1].cast<double>();
            const Vec2d outgoing = points[end + 1].cast<double>() - points[end].cast<double>();
            if (incoming.dot(outgoing) <= 0.0)
                break;
            ++end;
        }
        Polyline candidate(Points(points.begin() + begin, points.begin() + end + 1));
        Vec2d lower = candidate.points.front().cast<double>(), upper = lower;
        for (const Point &point : candidate.points) {
            lower = lower.cwiseMin(point.cast<double>());
            upper = upper.cwiseMax(point.cast<double>());
        }
        // The shared DP routine subtracts in coord_t before promotion. Avoid
        // calling it on an extreme span, without changing its global behavior.
        const bool safe_span = (upper - lower).maxCoeff() <=
            double(std::numeric_limits<coord_t>::max());
        if (safe_span && candidate.points.size() > 2)
            candidate.simplify(scaled_tolerance);

        bool accepted = safe_span && candidate.points.size() < end - begin + 1;
        size_t source = begin;
        for (size_t i = 1; accepted && i < candidate.points.size(); ++i) {
            size_t target = source + 1;
            while (target <= end && points[target] != candidate.points[i])
                ++target;
            if (target > end) {
                accepted = false;
                break;
            }
            const Vec2d a = candidate.points[i - 1].cast<double>();
            const Vec2d b = candidate.points[i].cast<double>();
            const Vec2d direction = b - a;
            const double squared_length = direction.squaredNorm();
            double previous_projection = 0.0;
            if (squared_length == 0.0)
                accepted = false;
            for (size_t j = source; accepted && j <= target; ++j) {
                const Vec2d point = points[j].cast<double>();
                const double projection = (point - a).dot(direction) / squared_length;
                // Monotone projection prevents skipping a hidden reversal.
                // Finite-segment endpoint distances bound each complete source
                // chord as well, since distance to a segment is convex.
                if (!std::isfinite(projection) || projection < previous_projection - 1e-12 ||
                    projection < -1e-12 || projection > 1.0 + 1e-12 ||
                    point_segment_distance(point, a, b) > scaled_tolerance)
                    accepted = false;
                previous_projection = projection;
            }
            source = target;
        }
        accepted = accepted && source == end;
        const size_t skip_shared_endpoint = begin == 0 ? 0 : 1;
        if (accepted) {
            for (size_t i = skip_shared_endpoint; i < candidate.points.size(); ++i)
                points[write++] = candidate.points[i];
        } else {
            for (size_t i = begin + skip_shared_endpoint; i <= end; ++i)
                points[write++] = points[i];
        }
        begin = end;
    }
    if (write != original_size) {
        points.resize(write);
        path.fitting_result.clear();
    }
}

std::optional<std::vector<TextureMappingLineWidthSpeedState>> texture_mapping_line_width_speed_states(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    const std::vector<double> &source_distances_mm,
    const std::vector<TextureMappingLineWidthSourceSpeed> &source_speeds,
    const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
    if (segments.empty() || source_distances_mm.size() < 2 || source_speeds.empty())
        return std::nullopt;
    for (size_t i = 0; i < source_distances_mm.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        if (!std::isfinite(source_distances_mm[i]) || source_distances_mm[i] < 0.0 ||
            (i != 0 && source_distances_mm[i] <= source_distances_mm[i - 1]))
            return std::nullopt;
    }
    const double tolerance = std::max(1e-7, source_distances_mm.back() * 1e-10);
    for (size_t i = 0; i < source_speeds.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        const auto &section = source_speeds[i];
        if (!std::isfinite(section.source_begin_mm) || section.source_begin_mm < 0.0 ||
            !std::isfinite(section.source_end_mm) || section.source_end_mm <= section.source_begin_mm ||
            !std::isfinite(section.speed_mm_s) || section.speed_mm_s <= 0.0 ||
            (i != 0 && (section.source_begin_mm < source_speeds[i - 1].source_begin_mm ||
                        section.source_end_mm <= source_speeds[i - 1].source_end_mm ||
                        std::abs(section.source_begin_mm - source_speeds[i - 1].source_end_mm) > tolerance)))
            return std::nullopt;
    }
    if (source_speeds.front().source_begin_mm > source_distances_mm.front() + tolerance ||
        source_speeds.back().source_end_mm < source_distances_mm.back() - tolerance)
        return std::nullopt;

    std::vector<TextureMappingLineWidthSpeedState> result;
    result.reserve(segments.size());
    for (size_t i = 0; i < segments.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        const size_t source = segments[i].source_segment_index;
        if (source >= source_distances_mm.size() - 1)
            return std::nullopt;
        const double begin = source_distances_mm[source], end = source_distances_mm[source + 1];
        auto section = std::upper_bound(source_speeds.begin(), source_speeds.end(), begin,
            [](double position, const TextureMappingLineWidthSourceSpeed &candidate) {
                return position < candidate.source_end_mm;
            });
        TextureMappingLineWidthSpeedState state { std::numeric_limits<double>::infinity(), false };
        for (; section != source_speeds.end() && section->source_begin_mm < end; ++section) {
            if (std::min(end, section->source_end_mm) > std::max(begin, section->source_begin_mm)) {
                state.speed_mm_s = std::min(state.speed_mm_s, section->speed_mm_s);
                state.overhang_fan = state.overhang_fan || section->overhang_fan;
            }
        }
        if (!std::isfinite(state.speed_mm_s))
            return std::nullopt;
        result.push_back(state);
    }
    return result;
}

std::vector<TextureMappingLineWidthMotionRun> texture_mapping_line_width_motion_runs(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    double scaled_tolerance,
    const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
    if (!std::isfinite(scaled_tolerance) || scaled_tolerance <= 0.0)
        return {};
    for (size_t i = 0; i < segments.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        const auto &segment = segments[i];
        const double length_mm = direction_mm(segment.start, segment.target).norm();
        if (!std::isfinite(segment.flow_scale) || segment.flow_scale <= 0.0 ||
            !std::isfinite(segment.target_width_mm) || segment.target_width_mm <= 0.0 ||
            segment.source_segment_index == invalid_index ||
            !std::isfinite(length_mm) || length_mm < EPSILON)
            return {};
    }

    // ArcFitter has quadratic work and no internal cancellation hook. Bound
    // each call rather than letting one uniform million-sample path monopolize it.
    constexpr size_t maximum_run_points = 2048;
    std::vector<TextureMappingLineWidthMotionRun> result;
    size_t begin = 0;
    while (begin < segments.size()) {
        size_t end = begin + 1;
        while (end < segments.size() && end - begin < maximum_run_points - 1) {
            if ((end & 255u) == 0 && cancel)
                cancel();
            const auto &previous = segments[end - 1];
            const auto &current = segments[end];
            if (current.starts_new_chain || previous.target != current.start ||
                previous.flow_scale != current.flow_scale ||
                previous.target_width_mm != current.target_width_mm ||
                previous.source_segment_index > current.source_segment_index)
                break;
            const Vec2d incoming = previous.target.cast<double>() - previous.start.cast<double>();
            const Vec2d outgoing = current.target.cast<double>() - current.start.cast<double>();
            // A reversal or right-angle corner is an exact anchor, not a curve
            // to round off merely because a generous fitting tolerance permits it.
            if (incoming.dot(outgoing) <= 0.0)
                break;
            ++end;
        }
        // A single G2/G3 with coincident endpoints is firmware-dependent.
        // Keep the original seam and split a closed run at an exact source
        // endpoint, producing two ordinary bounded arcs instead of rotating it.
        if (segments[begin].start == segments[end - 1].target && end - begin > 1)
            end = begin + (end - begin) / 2;
        Points points;
        points.reserve(end - begin + 1);
        points.push_back(segments[begin].start);
        for (size_t i = begin; i < end; ++i)
            points.push_back(segments[i].target);
        if (cancel)
            cancel();
        Polyline fitted(points);
        // Dense samples need simplification to obtain usable arc seeds. Keep
        // the conservative two-stage result as a fallback, rather than making
        // its half-tolerance allocation a limit on the final Mapping motion.
        fitted.simplify(scaled_tolerance * 0.5);
        if (cancel)
            cancel();
        fitted.simplify_by_fitting_arc(scaled_tolerance * 0.5);
        if (cancel)
            cancel();
        if (!motion_run_fitting_within_tolerance(points, fitted, scaled_tolerance, cancel)) {
            fitted = Polyline(points);
            fitted.fitting_result.push_back({0, fitted.points.size() - 1,
                                             EMovePathType::Linear_move, ArcSegment()});
        }
        if (motion_command_count(fitted) > 1) {
            Polyline candidate(points);
            candidate.simplify(scaled_tolerance);
            if (cancel)
                cancel();
            candidate.simplify_by_fitting_arc(scaled_tolerance);
            if (cancel)
                cancel();
            // Intermediate stages only propose geometry. The total tolerance
            // is always measured against the original complete final path.
            if (motion_command_count(candidate) < motion_command_count(fitted) &&
                motion_run_fitting_within_tolerance(points, candidate, scaled_tolerance, cancel))
                fitted = std::move(candidate);
            merge_mapping_motion_arcs(points, fitted, scaled_tolerance, cancel);
        }
        result.push_back({std::move(fitted), segments[begin].flow_scale,
                          segments[begin].target_width_mm, begin, end});
        begin = end;
    }
    return result;
}


static std::vector<TextureMappingLineWidthMotionRun> texture_mapping_simplified_motion_runs_impl(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    double scaled_tolerance, bool enable_arc_fitting, bool merge_similar_attributes,
    const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
    constexpr size_t maximum_segments = 1000000;
    constexpr size_t maximum_run_segments = 2047;
    constexpr double relative_flow_limit = 0.01;
    constexpr double relative_length_limit = 0.001;
    if (segments.empty() || segments.size() > maximum_segments ||
        !std::isfinite(scaled_tolerance) || scaled_tolerance <= 0.0)
        return {};

    // Use double-coordinate boxes: integer tree centroids can overflow before
    // promotion at extreme coordinates. Work limits also bound adverse folds.
    Linesf lines;
    lines.reserve(segments.size());
    std::vector<double> lengths;
    lengths.reserve(segments.size());
    for (size_t i = 0; i < segments.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        const auto &segment = segments[i];
        const double length = (segment.target.cast<double>() - segment.start.cast<double>()).norm();
        if (!std::isfinite(segment.flow_scale) || segment.flow_scale <= 0.0 ||
            !std::isfinite(segment.target_width_mm) || segment.target_width_mm <= 0.0 ||
            segment.source_segment_index == invalid_index || !std::isfinite(length) ||
            length * SCALING_FACTOR < EPSILON ||
            !std::isfinite(length * segment.flow_scale) ||
            !std::isfinite(length * segment.target_width_mm))
            return {};
        lines.emplace_back(segment.start.cast<double>(), segment.target.cast<double>());
        lengths.push_back(length);
    }
    const auto tree = AABBTreeLines::build_aabb_tree_over_indexed_lines(lines);
    if (cancel)
        cancel();
    const size_t operation_budget = std::max(size_t(65536),
        std::min(size_t(32000000), segments.size() * 256));
    size_t operations = 0;
    const auto checkpoint = [&]() {
        if ((++operations & 255u) == 0 && cancel)
            cancel();
        return operations <= operation_budget;
    };
    using Box = Eigen::AlignedBox<double, 2>;
    const auto visit_lines = [&](const Box &box, const auto &visit) {
        std::vector<size_t> pending{0};
        while (!pending.empty()) {
            if (!checkpoint())
                return false;
            const size_t index = pending.back();
            pending.pop_back();
            const auto &node = tree.node(index);
            if (!node.bbox.intersects(box))
                continue;
            if (node.is_leaf()) {
                if (!visit(node.idx))
                    return false;
            } else {
                pending.push_back(index * 2 + 1);
                pending.push_back(index * 2 + 2);
            }
        }
        return true;
    };
    const auto orientation = [](const Point &a, const Point &b, const Point &c) {
        return Int128::sign_determinant_2x2_filtered(
            int64_t(b.x()) - int64_t(a.x()), int64_t(b.y()) - int64_t(a.y()),
            int64_t(c.x()) - int64_t(a.x()), int64_t(c.y()) - int64_t(a.y()));
    };
    const auto on_segment = [](const Point &p, const Point &a, const Point &b) {
        return p.x() >= std::min(a.x(), b.x()) && p.x() <= std::max(a.x(), b.x()) &&
               p.y() >= std::min(a.y(), b.y()) && p.y() <= std::max(a.y(), b.y());
    };
    const auto unsafe_intersection = [&](const Point &a, const Point &b,
                                          const Point &c, const Point &d) {
        const int ab_c = orientation(a, b, c), ab_d = orientation(a, b, d);
        const int cd_a = orientation(c, d, a), cd_b = orientation(c, d, b);
        if (ab_c == 0 && ab_d == 0) {
            const bool use_x = a.x() != b.x();
            const coord_t aa = use_x ? a.x() : a.y(), bb = use_x ? b.x() : b.y();
            const coord_t cc = use_x ? c.x() : c.y(), dd = use_x ? d.x() : d.y();
            return std::min(std::max(aa, bb), std::max(cc, dd)) >
                   std::max(std::min(aa, bb), std::min(cc, dd));
        }
        if (ab_c * ab_d < 0 && cd_a * cd_b < 0)
            return true;
        // Exact common endpoints remain legal; a new interior touch does not.
        return (ab_c == 0 && on_segment(c, a, b) && c != a && c != b) ||
               (ab_d == 0 && on_segment(d, a, b) && d != a && d != b) ||
               (cd_a == 0 && on_segment(a, c, d) && a != c && a != d) ||
               (cd_b == 0 && on_segment(b, c, d) && b != c && b != d);
    };
    const auto chord_is_clear = [&](size_t first, size_t end, const Point &a, const Point &b) {
        Box box(a.cast<double>(), a.cast<double>());
        box.extend(b.cast<double>());
        return visit_lines(box, [&](size_t other) {
            return (other >= first && other < end) ||
                !unsafe_intersection(a, b, segments[other].start, segments[other].target);
        });
    };
    // A fitted curve may move to either side of its source. Demand clearance
    // from nonadjacent source spans before fitting, rather than relying solely
    // on point-distance tests to preserve the topology of a thin feature.
    const auto range_is_clear = [&](size_t first, size_t end, double clearance,
                                     bool permit_dense_neighbors) {
        size_t local_first = first, local_end = end;
        const auto continuous = [&](size_t a, size_t b) {
            if (segments[b].starts_new_chain || segments[a].target != segments[b].start ||
                segments[a].source_segment_index > segments[b].source_segment_index ||
                segments[a].preserve_geometry != segments[b].preserve_geometry)
                return false;
            return (lines[a].b - lines[a].a).dot(lines[b].b - lines[b].a) > 0.0;
        };
        if (permit_dense_neighbors) {
            // Dense samples immediately outside a candidate endpoint belong to
            // the same local turn, not to a different nearby wall. Exempt only
            // a bounded arclength neighborhood; actual chord intersections are
            // checked against every outside segment without this exemption.
            double distance = 0.0;
            while (local_first > 0 && first - local_first < 64 && distance < clearance &&
                   continuous(local_first - 1, local_first)) {
                --local_first;
                distance += lengths[local_first];
            }
            distance = 0.0;
            while (local_end < segments.size() && local_end - end < 64 && distance < clearance &&
                   continuous(local_end - 1, local_end)) {
                distance += lengths[local_end];
                ++local_end;
            }
        }
        for (size_t i = first; i < end; ++i) {
            Box box(lines[i].a, lines[i].a);
            box.extend(lines[i].b);
            box.min().array() -= clearance;
            box.max().array() += clearance;
            if (!visit_lines(box, [&](size_t other) {
                if (other >= local_first && other < local_end)
                    return true;
                const auto &a = segments[i];
                const auto &b = segments[other];
                // Adjacent endpoint contacts are unavoidable and stay anchored.
                if ((other + 1 == first || other == end ||
                    a.start == b.target || a.target == b.start) &&
                    (a.start == b.target || a.target == b.start))
                    return true;
                return segment_distance(a.start, a.target, b.start, b.target) >
                       clearance * SCALING_FACTOR;
            }))
                return false;
        }
        return true;
    };

    std::vector<TextureMappingLineWidthMotionRun> result;
    std::vector<Polyline> linear_fallbacks;
    size_t begin = 0;
    while (begin < segments.size()) {
        if (cancel)
            cancel();
        size_t end = begin + 1;
        double weight = lengths[begin];
        double flow_sum = weight * segments[begin].flow_scale;
        double width_sum = weight * segments[begin].target_width_mm;
        double flow_min = segments[begin].flow_scale, flow_max = flow_min;
        double width_min = segments[begin].target_width_mm, width_max = width_min;
        const bool preserve = segments[begin].preserve_geometry;
        while (end < segments.size() && end - begin < maximum_run_segments) {
            if ((end & 255u) == 0 && cancel)
                cancel();
            const auto &previous = segments[end - 1];
            const auto &current = segments[end];
            if (current.starts_new_chain || previous.target != current.start ||
                previous.source_segment_index > current.source_segment_index ||
                current.preserve_geometry != preserve)
                break;
            const Vec2d incoming = previous.target.cast<double>() - previous.start.cast<double>();
            const Vec2d outgoing = current.target.cast<double>() - current.start.cast<double>();
            if (incoming.dot(outgoing) <= 0.0)
                break;
            if (!merge_similar_attributes || preserve) {
                if (segments[begin].flow_scale != current.flow_scale ||
                    segments[begin].target_width_mm != current.target_width_mm)
                    break;
            }
            const double next_weight = weight + lengths[end];
            const double next_flow_sum = flow_sum + lengths[end] * current.flow_scale;
            const double next_width_sum = width_sum + lengths[end] * current.target_width_mm;
            const double next_flow_min = std::min(flow_min, current.flow_scale);
            const double next_flow_max = std::max(flow_max, current.flow_scale);
            const double next_width_min = std::min(width_min, current.target_width_mm);
            const double next_width_max = std::max(width_max, current.target_width_mm);
            const double mean_flow = next_flow_sum / next_weight;
            const double mean_width = next_width_sum / next_weight;
            // Check the complete candidate range, not neighboring differences:
            // a long shallow gradient must never accumulate unbounded drift.
            if ((mean_flow - next_flow_min) / next_flow_min > relative_flow_limit ||
                (next_flow_max - mean_flow) / next_flow_max > relative_flow_limit ||
                0.5 * std::max(mean_width - next_width_min, next_width_max - mean_width) /
                    SCALING_FACTOR > scaled_tolerance)
                break;
            weight = next_weight;
            flow_sum = next_flow_sum;
            width_sum = next_width_sum;
            flow_min = next_flow_min;
            flow_max = next_flow_max;
            width_min = next_width_min;
            width_max = next_width_max;
            ++end;
        }
        // Keep a closed seam at its original point and avoid coincident arc
        // endpoints. Recompute the mean if this shortened the candidate range.
        bool recompute_attributes =
            segments[begin].start == segments[end - 1].target && end - begin > 1;
        if (recompute_attributes)
            end = begin + (end - begin) / 2;
        while (recompute_attributes) {
            weight = flow_sum = width_sum = 0.0;
            flow_min = flow_max = segments[begin].flow_scale;
            width_min = width_max = segments[begin].target_width_mm;
            for (size_t i = begin; i < end; ++i) {
                weight += lengths[i];
                flow_sum += lengths[i] * segments[i].flow_scale;
                width_sum += lengths[i] * segments[i].target_width_mm;
                flow_min = std::min(flow_min, segments[i].flow_scale);
                flow_max = std::max(flow_max, segments[i].flow_scale);
                width_min = std::min(width_min, segments[i].target_width_mm);
                width_max = std::max(width_max, segments[i].target_width_mm);
            }
            const double flow = flow_min == flow_max ? flow_min : flow_sum / weight;
            const double width = width_min == width_max ? width_min : width_sum / weight;
            recompute_attributes = end > begin + 1 &&
                ((flow - flow_min) / flow_min > relative_flow_limit ||
                 (flow_max - flow) / flow_max > relative_flow_limit ||
                 0.5 * std::max(width - width_min, width_max - width) /
                     SCALING_FACTOR > scaled_tolerance);
            if (recompute_attributes)
                end = begin + (end - begin) / 2;
        }
        const double mean_flow = flow_min == flow_max ? flow_min : flow_sum / weight;
        const double mean_width = width_min == width_max ? width_min : width_sum / weight;
        const double width_error = std::max(mean_width - width_min, width_max - mean_width);
        const double geometry_tolerance = std::max(0.0,
            scaled_tolerance - 0.5 * width_error / SCALING_FACTOR);
        Points points;
        std::vector<double> prefix{0.0};
        points.reserve(end - begin + 1);
        prefix.reserve(end - begin + 1);
        points.push_back(segments[begin].start);
        for (size_t i = begin; i < end; ++i) {
            points.push_back(segments[i].target);
            prefix.push_back(prefix.back() + lengths[i]);
        }
        Vec2d lower = points.front().cast<double>(), upper = lower;
        for (const Point &point : points) {
            lower = lower.cwiseMin(point.cast<double>());
            upper = upper.cwiseMax(point.cast<double>());
        }
        const bool safe_arc_span = (upper - lower).maxCoeff() <=
            double(std::numeric_limits<coord_t>::max());
        Polyline fitted(points);
        if (preserve) {
            // Protected geometry remains exact. Removing only proven collinear,
            // same-direction samples changes neither its shape nor attributes.
            texture_mapping_compact_line_width_wipe_path(fitted);
        }
        if (!preserve && points.size() > 2 && operations <= operation_budget) {
            std::vector<unsigned char> keep(points.size(), 0);
            keep.front() = keep.back() = 1;
            std::vector<std::pair<size_t, size_t>> pending{{0, points.size() - 1}};
            bool completed = true;
            while (!pending.empty()) {
                const auto range = pending.back();
                pending.pop_back();
                const size_t first = range.first, last = range.second;
                if (last == first + 1)
                    continue;
                const Vec2d a = points[first].cast<double>(), b = points[last].cast<double>();
                const Vec2d direction = b - a;
                const double length_squared = direction.squaredNorm();
                size_t split = first + (last - first) / 2;
                double maximum_error = -1.0, previous_projection = 0.0;
                bool monotone = length_squared > 0.0, exactly_collinear = true;
                for (size_t i = first + 1; i <= last; ++i) {
                    if (!checkpoint()) {
                        completed = false;
                        break;
                    }
                    const Vec2d point = points[i].cast<double>();
                    exactly_collinear = exactly_collinear &&
                        orientation(points[first], points[last], points[i]) == 0;
                    const double projection = length_squared == 0.0 ? 0.0 :
                        (point - a).dot(direction) / length_squared;
                    if (!std::isfinite(projection) || projection < previous_projection - 1e-12 ||
                        projection < -1e-12 || projection > 1.0 + 1e-12) {
                        monotone = false;
                        if (i < last)
                            split = i;
                    }
                    previous_projection = projection;
                    const double error = point_segment_distance(point, a, b);
                    if (error > maximum_error && i < last) {
                        maximum_error = error;
                        if (monotone)
                            split = i;
                    }
                }
                if (!completed)
                    break;
                const double source_length = prefix[last] - prefix[first];
                const double chord_length = std::sqrt(length_squared);
                const bool length_ok = std::abs(chord_length - source_length) <=
                    relative_length_limit * source_length;
                const bool geometry_ok = monotone && maximum_error <= geometry_tolerance;
                // Exact collinear compaction changes no geometry, including
                // contacts with a nearby path, so it needs no clearance margin.
                if (geometry_ok && length_ok && (exactly_collinear ||
                    (chord_is_clear(begin + first, begin + last, points[first], points[last]) &&
                     range_is_clear(begin + first, begin + last, 2.0 * geometry_tolerance, true))))
                    continue;
                keep[split] = 1;
                pending.emplace_back(split, last);
                pending.emplace_back(first, split);
            }
            if (completed && operations <= operation_budget) {
                fitted.points.clear();
                for (size_t i = 0; i < points.size(); ++i)
                    if (keep[i])
                        fitted.points.push_back(points[i]);
            }
        }
        fitted.fitting_result.push_back({0, fitted.points.size() - 1,
                                        EMovePathType::Linear_move, ArcSegment()});
        linear_fallbacks.push_back(fitted);
        if (!preserve && enable_arc_fitting && safe_arc_span && fitted.points.size() > 2 &&
            geometry_tolerance > 0.0 && operations <= operation_budget) {
            // Preserve the established Mapping arc proposal pipeline: its
            // half/full tolerance seeds and bounded adjacent-arc merging fit
            // dense curves better than fitting only the final DP vertices.
            // Uniform attributes describe this already validated averaged run;
            // acceptance below still uses its untouched dense source geometry.
            std::vector<TextureMappingLineWidthSegment> proposal_segments(
                segments.begin() + begin, segments.begin() + end);
            for (auto &segment : proposal_segments) {
                segment.flow_scale = mean_flow;
                segment.target_width_mm = mean_width;
            }
            auto proposals = texture_mapping_line_width_motion_runs(
                proposal_segments, geometry_tolerance, cancel);
            Polyline candidate(fitted);
            if (proposals.size() == 1)
                candidate = std::move(proposals.front().polyline);
            if (cancel)
                cancel();
            // Arc extrusion uses actual arc length, as ordinary walls do.
            // Bound material over the complete input path below; a short
            // attribute run must not impose a separate arc-length budget.
            bool accepted = motion_command_count(candidate) < motion_command_count(fitted) &&
                motion_run_fitting_within_tolerance(points, candidate, geometry_tolerance, cancel);
            std::vector<size_t> indices;
            size_t source = 0;
            for (const Point &point : candidate.points) {
                while (source < points.size() && points[source] != point)
                    ++source;
                if (source == points.size()) {
                    accepted = false;
                    break;
                }
                indices.push_back(source++);
            }
            for (const auto &part : candidate.fitting_result) {
                if (!accepted)
                    break;
                const size_t first = indices[part.start_point_index];
                const size_t last = indices[part.end_point_index];
                if (part.path_type == EMovePathType::Linear_move) {
                    for (size_t i = part.start_point_index; accepted && i < part.end_point_index; ++i) {
                        const Vec2d a = candidate.points[i].cast<double>();
                        const Vec2d b = candidate.points[i + 1].cast<double>();
                        const Vec2d direction = b - a;
                        const double squared_length = direction.squaredNorm();
                        double previous_projection = 0.0;
                        for (size_t j = indices[i]; accepted && j <= indices[i + 1]; ++j) {
                            if (!checkpoint()) {
                                accepted = false;
                                break;
                            }
                            const double projection =
                                (points[j].cast<double>() - a).dot(direction) / squared_length;
                            if (!std::isfinite(projection) || projection < previous_projection - 1e-12 ||
                                projection < -1e-12 || projection > 1.0 + 1e-12)
                                accepted = false;
                            previous_projection = projection;
                        }
                        accepted = accepted && chord_is_clear(begin + indices[i],
                            begin + indices[i + 1], candidate.points[i], candidate.points[i + 1]);
                    }
                } else {
                    accepted = range_is_clear(begin + first, begin + last,
                                              2.0 * geometry_tolerance, true);
                }
            }
            if (accepted && operations <= operation_budget)
                fitted = std::move(candidate);
        }
        result.push_back({std::move(fitted), mean_flow, mean_width, begin, end});
        begin = end;
    }
    long double source_volume = 0.0L;
    for (size_t i = 0; i < segments.size(); ++i)
        source_volume += static_cast<long double>(lengths[i]) * segments[i].flow_scale;
    if (!std::isfinite(source_volume))
        return {};
    const double relative_material_limit = enable_arc_fitting ?
        DEFAULT_ARC_LENGTH_PERCENT_TOLERANCE : relative_length_limit;
    const auto material_within_budget = [&]() {
        long double emitted_volume = 0.0L;
        for (const auto &run : result) {
            long double length = 0.0L;
            for (const auto &part : run.polyline.fitting_result) {
                if (part.path_type == EMovePathType::Linear_move) {
                    for (size_t i = part.start_point_index; i < part.end_point_index; ++i)
                        length += (run.polyline.points[i + 1].cast<double>() -
                                   run.polyline.points[i].cast<double>()).norm();
                } else
                    length += part.arc_data.length;
            }
            emitted_volume += length * run.flow_scale;
        }
        return std::isfinite(emitted_volume) &&
            std::abs(emitted_volume - source_volume) <= relative_material_limit * source_volume;
    };
    if (!material_within_budget())
        for (size_t r = 0; r < result.size(); ++r)
            result[r].polyline = std::move(linear_fallbacks[r]);

    // Individual proposals are checked against the source, but two proposals
    // can move towards one another. Recheck the emitted primitives together.
    // Conflicts restore only involved runs; budget exhaustion restores geometry
    // conservatively instead of publishing an unchecked optimization.
    struct Primitive {
        Point a, b;
        ArcSegment arc;
        size_t run;
        bool curved;
    };
    const auto arc_sweep = [](const Primitive &p) {
        const Vec2d a = p.a.cast<double>() - p.arc.center.cast<double>();
        const Vec2d b = p.b.cast<double>() - p.arc.center.cast<double>();
        const double sign = p.arc.direction == ArcDirection::Arc_Dir_CCW ? 1.0 : -1.0;
        const double angle = std::atan2(sign * cross(a, b), a.dot(b));
        return angle > 0.0 ? angle : angle + 2.0 * PI;
    };
    const auto on_arc = [&](const Primitive &p, const Vec2d &point) {
        const Vec2d a = p.a.cast<double>() - p.arc.center.cast<double>();
        const Vec2d b = point - p.arc.center.cast<double>();
        const double sign = p.arc.direction == ArcDirection::Arc_Dir_CCW ? 1.0 : -1.0;
        double angle = std::atan2(sign * cross(a, b), a.dot(b));
        if (angle < -1e-10)
            angle += 2.0 * PI;
        return angle <= arc_sweep(p) + 1e-10;
    };
    const auto shared_endpoint = [](const Primitive &a, const Primitive &b, const Vec2d &point) {
        for (const Point *p : {&a.a, &a.b})
            for (const Point *q : {&b.a, &b.b})
                if (*p == *q && (point - p->cast<double>()).squaredNorm() <= 4.0)
                    return true;
        return false;
    };
    const auto line_arc_conflict = [&](const Primitive &line, const Primitive &arc) {
        const Vec2d delta = line.b.cast<double>() - line.a.cast<double>();
        const Vec2d offset = line.a.cast<double>() - arc.arc.center.cast<double>();
        const double aa = delta.squaredNorm(), bb = offset.dot(delta);
        const double cc = offset.squaredNorm() - arc.arc.radius * arc.arc.radius;
        const double discriminant = bb * bb - aa * cc;
        const double uncertainty = 64.0 * std::numeric_limits<double>::epsilon() *
            (bb * bb + std::abs(aa * cc));
        if (discriminant < -uncertainty)
            return false;
        const double root = std::sqrt(std::max(0.0, discriminant));
        for (double t : {(-bb - root) / aa, (-bb + root) / aa}) {
            if (t < -1e-12 || t > 1.0 + 1e-12)
                continue;
            const Vec2d point = line.a.cast<double>() + std::clamp(t, 0.0, 1.0) * delta;
            if (on_arc(arc, point) && !shared_endpoint(line, arc, point))
                return true;
        }
        return false;
    };
    const auto primitives_conflict = [&](const Primitive &a, const Primitive &b) {
        if (!a.curved && !b.curved)
            return unsafe_intersection(a.a, a.b, b.a, b.b);
        if (!a.curved)
            return line_arc_conflict(a, b);
        if (!b.curved)
            return line_arc_conflict(b, a);
        const Vec2d ca = a.arc.center.cast<double>(), cb = b.arc.center.cast<double>();
        const Vec2d delta = cb - ca;
        const double distance = delta.norm(), ra = a.arc.radius, rb = b.arc.radius;
        // Integer centers and endpoint rounding can differ by one coordinate
        // unit for two halves of the same circle. Treat only that quantization
        // neighborhood as coincident, preserving legal common endpoints.
        if (distance <= 2.0 && std::abs(ra - rb) <= 2.0) {
            // Coincident circles need an angular-overlap check, including the
            // complementary semicircle case with two common endpoints.
            for (const Primitive *p : {&a, &b}) {
                const Primitive &other = p == &a ? b : a;
                const Vec2d first = p->a.cast<double>() - p->arc.center.cast<double>();
                const double angle = (p->arc.direction == ArcDirection::Arc_Dir_CCW ? 0.5 : -0.5) *
                                     arc_sweep(*p);
                const Vec2d middle = p->arc.center.cast<double>() + Vec2d(
                    std::cos(angle) * first.x() - std::sin(angle) * first.y(),
                    std::sin(angle) * first.x() + std::cos(angle) * first.y());
                const Vec2d samples[] = {p->a.cast<double>(), p->b.cast<double>(), middle};
                for (const Vec2d &point : samples)
                    if (on_arc(other, point) && !shared_endpoint(*p, other, point))
                        return true;
            }
            return false;
        }
        if (distance == 0.0 || distance > ra + rb || distance < std::abs(ra - rb))
            return false;
        const double along = (ra * ra - rb * rb + distance * distance) / (2.0 * distance);
        const double height_squared = ra * ra - along * along;
        if (height_squared < 0.0)
            return false;
        const Vec2d base = ca + (along / distance) * delta;
        const Vec2d side = (std::sqrt(height_squared) / distance) * Vec2d(-delta.y(), delta.x());
        const Vec2d intersections[] = {base + side, base - side};
        for (const Vec2d &point : intersections)
            if (on_arc(a, point) && on_arc(b, point) && !shared_endpoint(a, b, point))
                return true;
        return false;
    };
    std::vector<unsigned char> modified(result.size(), 0);
    for (size_t r = 0; r < result.size(); ++r) {
        const auto &run = result[r];
        modified[r] = run.polyline.points.size() != run.end_segment - run.first_segment + 1;
        for (size_t i = 0; !modified[r] && i < run.polyline.points.size(); ++i)
            modified[r] = run.polyline.points[i] != (i == 0 ? segments[run.first_segment].start :
                                                     segments[run.first_segment + i - 1].target);
        for (const auto &part : run.polyline.fitting_result)
            if (part.path_type != EMovePathType::Linear_move)
                modified[r] = 1;
    }
    const auto restore = [&](size_t r) {
        auto &run = result[r];
        run.polyline.points.clear();
        run.polyline.points.push_back(segments[run.first_segment].start);
        for (size_t i = run.first_segment; i < run.end_segment; ++i)
            run.polyline.points.push_back(segments[i].target);
        run.polyline.fitting_result.clear();
        run.polyline.fitting_result.push_back({0, run.polyline.points.size() - 1,
                                              EMovePathType::Linear_move, ArcSegment()});
        modified[r] = 0;
    };
    const auto finish = [&]() {
        // Restoring one conflicting run can remove compensating length changes
        // elsewhere. Verify the final complete path again before publishing it.
        if (!material_within_budget())
            for (size_t r = 0; r < result.size(); ++r)
                restore(r);
        return std::move(result);
    };
    for (size_t round = 0; round < 8; ++round) {
        if (std::find(modified.begin(), modified.end(), 1) == modified.end())
            return finish();
        if (cancel)
            cancel();
        std::vector<Primitive> emitted;
        struct Entry {
            size_t index;
            Box bounds;
            Vec2d middle;
            size_t idx() const { return index; }
            const Box &bbox() const { return bounds; }
            const Vec2d &centroid() const { return middle; }
        };
        std::vector<Entry> entries;
        for (size_t r = 0; r < result.size(); ++r) {
            const auto &run = result[r];
            for (const auto &part : run.polyline.fitting_result) {
                const bool curved = part.path_type != EMovePathType::Linear_move;
                for (size_t i = part.start_point_index; i < part.end_point_index;) {
                    const size_t last = curved ? part.end_point_index : i + 1;
                    Primitive p{run.polyline.points[i], run.polyline.points[last], part.arc_data, r, curved};
                    Box box(p.a.cast<double>(), p.a.cast<double>());
                    box.extend(p.b.cast<double>());
                    if (curved) {
                        for (size_t quarter = 0; quarter < 4; ++quarter) {
                            const double angle = quarter * 0.5 * PI;
                            const Vec2d point = p.arc.center.cast<double>() +
                                p.arc.radius * Vec2d(std::cos(angle), std::sin(angle));
                            if (on_arc(p, point))
                                box.extend(point);
                        }
                    }
                    entries.push_back({emitted.size(), box, 0.5 * (box.min() + box.max())});
                    emitted.push_back(std::move(p));
                    i = last;
                }
            }
        }
        AABBTreeIndirect::Tree<2, double> emitted_tree;
        emitted_tree.build(entries);
        std::vector<unsigned char> rollback(result.size(), 0);
        bool checked = true;
        for (size_t i = 0; checked && i < emitted.size(); ++i) {
            std::vector<size_t> pending{0};
            while (!pending.empty()) {
                if (!checkpoint()) {
                    checked = false;
                    break;
                }
                const size_t n = pending.back();
                pending.pop_back();
                const auto &node = emitted_tree.node(n);
                if (!node.bbox.intersects(entries[i].bounds))
                    continue;
                if (!node.is_leaf()) {
                    pending.push_back(n * 2 + 1);
                    pending.push_back(n * 2 + 2);
                } else if (node.idx > i) {
                    const auto &a = emitted[i], &b = emitted[node.idx];
                    if ((modified[a.run] || modified[b.run]) && primitives_conflict(a, b)) {
                        rollback[a.run] |= modified[a.run];
                        rollback[b.run] |= modified[b.run];
                    }
                }
            }
        }
        if (!checked)
            break;
        if (std::find(rollback.begin(), rollback.end(), 1) == rollback.end())
            return finish();
        for (size_t r = 0; r < rollback.size(); ++r)
            if (rollback[r])
                restore(r);
    }
    for (size_t r = 0; r < modified.size(); ++r)
        if (modified[r])
            restore(r);
    return finish();
}


std::vector<TextureMappingLineWidthMotionRun> texture_mapping_simplified_motion_runs(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    double scaled_tolerance, bool enable_arc_fitting, bool merge_similar_attributes,
    const std::function<void()> &cancel)
{
    auto result = texture_mapping_simplified_motion_runs_impl(
        segments, scaled_tolerance, enable_arc_fitting, merge_similar_attributes, cancel);
    if (enable_arc_fitting && merge_similar_attributes && !result.empty()) {
        // Averaging nearby attributes can make a uniform geometric arc harder
        // to fit. Compare two independently validated, bounded candidates rather
        // than assuming that attribute merging always reduces motion commands.
        auto exact_attributes = texture_mapping_simplified_motion_runs_impl(
            segments, scaled_tolerance, true, false, cancel);
        const auto commands = [](const std::vector<TextureMappingLineWidthMotionRun> &runs) {
            size_t count = 0;
            for (const auto &run : runs)
                count += motion_command_count(run.polyline);
            return count;
        };
        if (!exact_attributes.empty() && commands(exact_attributes) < commands(result))
            result = std::move(exact_attributes);
    }
    return result;
}

TextureMappingLineWidthSourceSamplingRepair texture_mapping_repair_line_width_source_sampling(
    const Points &original_points,
    Points &sample_points,
    std::vector<size_t> &source_edge_indices,
    std::vector<double> &distances_mm,
    const std::function<void()> &cancel)
{
    TextureMappingLineWidthSourceSamplingRepair result;
    const auto fail = [&](const char *reason) {
        result.failure_reason = reason;
        return result;
    };
    if (cancel)
        cancel();
    constexpr size_t maximum_samples = 1000000;
    if (original_points.size() < 2 || original_points.size() > maximum_samples + 1 ||
        sample_points.size() < 2 || sample_points.size() > maximum_samples ||
        source_edge_indices.size() + 1 != sample_points.size() ||
        distances_mm.size() != sample_points.size())
        return fail("invalid_source_sampling");
    const size_t edge_count = original_points.size() - 1;
    const size_t operation_budget = std::max(size_t(65536),
        std::min(size_t(32000000), sample_points.size() * 128));
    size_t operations = 0;
    const auto checkpoint = [&]() {
        if ((++operations & 255u) == 0 && cancel)
            cancel();
        return operations <= operation_budget;
    };
    std::vector<size_t> begin(edge_count, invalid_index), end(edge_count, invalid_index);
    for (size_t i = 0; i < sample_points.size(); ++i) {
        if (!checkpoint())
            return fail("source_sampling_work_budget");
        if (!std::isfinite(distances_mm[i]) || distances_mm[i] < 0.0 ||
            (i != 0 && distances_mm[i] < distances_mm[i - 1]))
            return fail("invalid_source_sampling");
        if (i == source_edge_indices.size())
            continue;
        const size_t edge = source_edge_indices[i];
        if (edge >= edge_count || (i != 0 && edge < source_edge_indices[i - 1]) ||
            sample_points[i] == sample_points[i + 1])
            return fail("invalid_source_sampling");
        if (begin[edge] == invalid_index)
            begin[edge] = i;
        end[edge] = i + 1;
    }
    const bool original_closed = original_points.front() == original_points.back();
    std::vector<signed char> eligibility(edge_count, 0);
    const auto can_restore = [&](size_t edge) {
        if (eligibility[edge] != 0)
            return eligibility[edge] > 0;
        eligibility[edge] = -1;
        if (begin[edge] == invalid_index ||
            sample_points[begin[edge]] != original_points[edge] ||
            sample_points[end[edge]] != original_points[edge + 1])
            return false;
        const Vec2d a = original_points[edge].cast<double>();
        const Vec2d direction = original_points[edge + 1].cast<double>() - a;
        const double length_squared = direction.squaredNorm();
        if (!std::isfinite(length_squared) || length_squared <= 0.0)
            return false;
        double previous_t = -1.0;
        // Each coordinate was rounded once; no arbitrary geometric tolerance.
        const double rounding_tolerance = std::sqrt(0.5) +
            1e-7 + 1e-12 * std::sqrt(length_squared);
        for (size_t i = begin[edge]; i <= end[edge]; ++i) {
            if (!checkpoint())
                return false;
            const Vec2d delta = sample_points[i].cast<double>() - a;
            const double t = delta.dot(direction) / length_squared;
            if (!std::isfinite(t) || t < -1e-12 || t > 1.0 + 1e-12 ||
                t + 1e-12 < previous_t ||
                (delta - t * direction).norm() > rounding_tolerance)
                return false;
            previous_t = t;
        }
        eligibility[edge] = 1;
        return true;
    };
    const auto original_neighbors_are_legal = [&](size_t first, size_t second) {
        const bool adjacent = first + 1 == second || second + 1 == first ||
            (original_closed && ((first == 0 && second + 1 == edge_count) ||
                                 (second == 0 && first + 1 == edge_count)));
        if (!adjacent)
            return false;
        const Vec2d a = original_points[first].cast<double>();
        const Vec2d b = original_points[first + 1].cast<double>();
        const Vec2d c = original_points[second].cast<double>();
        const Vec2d d = original_points[second + 1].cast<double>();
        const Vec2d ab = b - a, cd = d - c;
        if (ab.squaredNorm() == 0.0 || cd.squaredNorm() == 0.0)
            return false;
        if (cross(ab, cd) != 0.0 || cross(ab, c - a) != 0.0)
            return true; // Adjacent non-collinear edges share only their common endpoint.
        const double lo = std::max(0.0, std::min((c - a).dot(ab), (d - a).dot(ab)));
        const double hi = std::min(ab.squaredNorm(), std::max((c - a).dot(ab), (d - a).dot(ab)));
        return hi <= lo; // Do not excuse an original positive-length collinear overlap.
    };
    const auto intersects = [](const Line &first, const Line &second) {
        const Vec2d a = first.a.cast<double>(), b = first.b.cast<double>();
        const Vec2d c = second.a.cast<double>(), d = second.b.cast<double>();
        const Vec2d ab = b - a, cd = d - c, ac = c - a;
        const double denominator = cross(ab, cd);
        if (denominator != 0.0) {
            const double t = cross(ac, cd) / denominator;
            const double u = cross(ac, ab) / denominator;
            return t >= 0.0 && t <= 1.0 && u >= 0.0 && u <= 1.0;
        }
        if (cross(ab, ac) != 0.0)
            return false;
        const double lo = std::max(0.0, std::min(ac.dot(ab), (d - a).dot(ab)));
        const double hi = std::min(ab.squaredNorm(), std::max(ac.dot(ab), (d - a).dot(ab)));
        return hi > lo;
    };

    std::vector<char> collapsed(edge_count, 0);
    Points repaired_points;
    std::vector<size_t> repaired_edges;
    std::vector<double> repaired_distances;
    const Points *current_points = &sample_points;
    const std::vector<size_t> *current_edges = &source_edge_indices;
    for (size_t round = 0; round < 32; ++round) {
        if (cancel)
            cancel();
        Lines lines;
        lines.reserve(current_edges->size());
        for (size_t i = 0; i < current_edges->size(); ++i) {
            if (!checkpoint())
                return fail("source_sampling_work_budget");
            lines.emplace_back((*current_points)[i], (*current_points)[i + 1]);
        }
        AABBTreeLines::LinesDistancer<Line> distancer(lines);
        if (cancel)
            cancel();
        std::vector<char> next_collapsed = collapsed;
        bool changed = false;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (!checkpoint())
                return fail("source_sampling_work_budget");
            const Vec2d midpoint = 0.5 * (lines[i].a.cast<double>() + lines[i].b.cast<double>());
            const Point center(coord_t(std::llround(midpoint.x())), coord_t(std::llround(midpoint.y())));
            const auto nearby = distancer.all_lines_in_radius(center,
                0.5 * (lines[i].b.cast<double>() - lines[i].a.cast<double>()).norm() + 1.0);
            for (size_t other : nearby) {
                if (!checkpoint())
                    return fail("source_sampling_work_budget");
                if (other <= i + 1 ||
                    (original_closed && i == 0 && other + 1 == lines.size()))
                    continue;
                const size_t first = (*current_edges)[i], second = (*current_edges)[other];
                if (first == second || (collapsed[first] && collapsed[second]) ||
                    !original_neighbors_are_legal(first, second) || !intersects(lines[i], lines[other]))
                    continue;
                if (!can_restore(first) || !can_restore(second)) {
                    if (operations > operation_budget)
                        return fail("source_sampling_work_budget");
                    continue;
                }
                next_collapsed[first] = next_collapsed[second] = 1;
                changed = true;
            }
        }
        if (!changed) {
            if (!repaired_points.empty()) {
                sample_points.swap(repaired_points);
                source_edge_indices.swap(repaired_edges);
                distances_mm.swap(repaired_distances);
            }
            result.collapsed_source_edges = size_t(std::count(collapsed.begin(), collapsed.end(), char(1)));
            result.valid = true;
            return result;
        }
        collapsed.swap(next_collapsed);
        repaired_points.clear();
        repaired_edges.clear();
        repaired_distances.clear();
        repaired_points.reserve(sample_points.size());
        repaired_edges.reserve(source_edge_indices.size());
        repaired_distances.reserve(distances_mm.size());
        repaired_points.push_back(sample_points.front());
        repaired_distances.push_back(distances_mm.front());
        for (size_t i = 0; i < source_edge_indices.size();) {
            if (!checkpoint())
                return fail("source_sampling_work_budget");
            const size_t edge = source_edge_indices[i];
            const size_t last = collapsed[edge] ? end[edge] : i + 1;
            repaired_points.push_back(sample_points[last]);
            repaired_distances.push_back(distances_mm[last]);
            repaired_edges.push_back(edge);
            i = last;
        }
        current_points = &repaired_points;
        current_edges = &repaired_edges;
    }
    return fail("source_sampling_round_budget");
}
bool texture_mapping_anchor_line_width_protection(
    std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
    if (spans.empty() || spans.size() > (1u << 20) ||
        !std::isfinite(reference_width_mm) || reference_width_mm <= 0.0)
        return false;

    // This preparation is for original GCode protection, not the generic
    // corner helper's legacy contract for already shifted protected inputs.
    for (size_t i = 0; i < spans.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        const auto &span = spans[i];
        if (span.source_a == span.source_b ||
            (i != 0 && spans[i - 1].source_b != span.source_a) ||
            !std::isfinite(span.width_mm) || span.width_mm <= 0.0 ||
            (span.protected_segment &&
             (span.shifted_a != span.source_a || span.shifted_b != span.source_b ||
              span.width_mm != reference_width_mm)))
            return false;
    }

    for (size_t i = 0; i < spans.size(); ++i) {
        if ((i & 255u) == 0 && cancel)
            cancel();
        auto &span = spans[i];
        span.protection_prepared = true;
        if (span.protected_segment)
            continue;
        const bool anchor_a = i != 0 && spans[i - 1].protected_segment;
        const bool anchor_b = i + 1 < spans.size() && spans[i + 1].protected_segment;
        if (anchor_a || anchor_b)
            span.unanchored_desired = TextureMappingLineWidthDesiredGeometry {
                span.shifted_a, span.shifted_b, span.width_mm };
        if (anchor_a)
            span.shifted_a = span.source_a;
        if (anchor_b)
            span.shifted_b = span.source_b;
        if (anchor_a && anchor_b)
            span.width_mm = reference_width_mm;
        else if (anchor_a || anchor_b)
            span.width_mm = reference_width_mm + 0.5 * (span.width_mm - reference_width_mm);
    }
    return true;
}

TextureMappingLineWidthJoinedPath texture_mapping_join_line_width_corners(
    const std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const std::function<void()> &cancel)
{
    return texture_mapping_join_line_width_corners(
        spans, reference_width_mm, TextureMappingLineWidthSeamContext{}, cancel);
}

TextureMappingLineWidthJoinedPath texture_mapping_join_line_width_corners(
    const std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const TextureMappingLineWidthSeamContext &seam_context,
    const std::function<void()> &cancel)
{
    TextureMappingLineWidthJoinedPath result;
    std::vector<WorkingSegment> working;
    size_t operations = 0;
    bool exhausted = false;
    const size_t operation_budget = std::min(size_t(32000000),
        std::max(size_t(65536), std::min(spans.size(), size_t(1u << 20)) * 2048));
    const auto checkpoint = [&]() {
        if ((++operations & 255u) == 0 && cancel)
            cancel();
        exhausted |= operations > operation_budget;
        return !exhausted;
    };
    const auto fail = [&](const char *reason, size_t source = invalid_index) {
        result.failure_reason = reason;
        result.failure_segment = source;
        return result;
    };
    if (cancel)
        cancel();
    constexpr size_t max_segments = 1u << 20;
    if (spans.size() < 2 || spans.size() > max_segments || !std::isfinite(reference_width_mm) ||
        reference_width_mm <= 0.0 || !std::isfinite(SCALING_FACTOR) || SCALING_FACTOR <= 0.0)
        return fail("invalid_input");
    if (seam_context.complete_loop && (!std::isfinite(seam_context.clip_length_mm) ||
                                       seam_context.clip_length_mm < 0.0))
        return fail("invalid_seam_context");

    Point expected_start = spans.front().shifted_a;
    Point expected_end = spans.back().shifted_b;
    const size_t count = spans.size();
    const double epsilon = std::max(2.0 * SCALING_FACTOR, 1e-6);
    const double cos_min_corner = std::cos(5.0 * PI / 180.0);
    const double max_join_distance = std::max(0.05, 2.0 * reference_width_mm);
    const double max_local_trim = std::max(0.05, 2.0 * reference_width_mm);
    std::vector<Vec2d> source_directions;
    std::vector<double> source_lengths;
    source_directions.reserve(count);
    source_lengths.reserve(count);
    working.reserve(count);
    double source_length_mm = 0.0;
    for (size_t i = 0; i < count; ++i) {
        if (!checkpoint())
            return fail("geometry_work_budget", i);
        const auto &span = spans[i];
        if (span.source_a == span.source_b || (i != 0 && spans[i - 1].source_b != span.source_a) ||
            !std::isfinite(span.width_mm) || span.width_mm <= 0.0)
            return fail("invalid_source_segment", i);
        if ((span.protection_prepared && span.protected_segment &&
             (span.shifted_a != span.source_a || span.shifted_b != span.source_b ||
              span.width_mm != reference_width_mm)) ||
            (span.unanchored_desired &&
             (!span.protection_prepared || span.protected_segment ||
              !std::isfinite(span.unanchored_desired->width_mm) ||
              span.unanchored_desired->width_mm <= 0.0)))
            return fail("invalid_protection_preparation", i);
        const Vec2d direction = direction_mm(span.source_a, span.source_b);
        source_length_mm += direction.norm();
        source_lengths.push_back(direction.norm());
        source_directions.push_back(direction.normalized());
        // Generic protected inputs retain the legacy actual-chain start. GCode
        // preparation makes this equal the protected source endpoint.
        const Point start = span.protected_segment && !span.protection_prepared && i != 0 ?
            spans[i - 1].shifted_b : span.shifted_a;
        working.push_back({start, span.shifted_b, i, true, false});
        working.back().width_mm = span.width_mm;
    }
    const double total_crop_budget = std::max(2.0 * reference_width_mm,
        std::min(32.0 * reference_width_mm, 0.2 * source_length_mm));
    double cropped_mm = 0.0;
    const auto protected_segment = [&](const WorkingSegment &segment) {
        return spans[segment.source].protected_segment;
    };
    const auto forward = [&](const WorkingSegment &segment) {
        const Vec2d direction = direction_mm(segment.start, segment.end);
        return direction.allFinite() && direction.norm() >= EPSILON &&
            direction.dot(source_directions[segment.source]) > 0.0;
    };
    const auto length_safe = [&](const WorkingSegment &segment) {
        return !segment.geometry_changed || source_lengths[segment.source] < 0.002 ||
            segment_length(segment.start, segment.end) >= 0.002;
    };
    const auto new_fold = [&](const WorkingSegment &left, const WorkingSegment &right) {
        const double original_cosine = source_directions[left.source].dot(source_directions[right.source]);
        if (original_cosine > cos_min_corner)
            return false;
        const Vec2d incoming = direction_mm(left.start, left.end), outgoing = direction_mm(right.start, right.end);
        if (incoming.norm() <= epsilon || outgoing.norm() <= epsilon)
            return true;
        const double cosine = incoming.normalized().dot(outgoing.normalized());
        // A naturally sharp source corner remains printable. Only a newly
        // folded, or measurably more folded, emitted corner needs repair.
        return cosine < std::min(-0.75, original_cosine) - 1e-5;
    };

    // Intersect the desired offset legs first. A bounded extension is allowed
    // when both retained segments remain forward; inward trimming can cross
    // multiple collinear sampled segments without changing their target widths.
    for (size_t previous = 0; previous + 1 < working.size(); ++previous) {
        if (!checkpoint())
            return fail("miter_work_budget", previous);
        if (!working[previous].emit)
            continue;
        size_t next = previous + 1;
        while (next < count && !working[next].emit)
            ++next;
        if (next == count)
            break;
        if (protected_segment(working[previous]) || protected_segment(working[next]) ||
            source_directions[working[previous].source].dot(source_directions[working[next].source]) > cos_min_corner)
            continue;
        const Vec2d a = unscale(working[previous].start), b = unscale(working[previous].end);
        const Vec2d c = unscale(working[next].start), d = unscale(working[next].end);
        const Vec2d incoming = b - a, outgoing = d - c;
        const double denominator = cross(incoming, outgoing);
        if (incoming.norm() <= epsilon || outgoing.norm() <= epsilon || std::abs(denominator) <= 1e-12)
            continue;
        const Vec2d candidate = a + cross(c - a, outgoing) / denominator * incoming;
        if (!candidate.allFinite() || (candidate - b).norm() > max_join_distance ||
            (candidate - c).norm() > max_join_distance)
            continue;
        const auto candidate_point = quantize(candidate);
        if (!candidate_point)
            continue;
        const auto find_keep = [&](size_t begin, bool reverse, const Vec2d &direction) -> size_t {
            const Vec2d unit = direction.normalized();
            for (size_t i = begin;;) {
                if (!checkpoint())
                    return invalid_index;
                const auto &segment = working[i];
                if (!segment.emit || protected_segment(segment))
                    return invalid_index;
                const Vec2d ab = direction_mm(segment.start, segment.end);
                if (ab.norm() <= epsilon || ab.normalized().dot(unit) <= 0.999 ||
                    std::abs(cross(candidate - unscale(segment.start), unit)) > std::max(epsilon, 1e-5))
                    return invalid_index;
                const double position = (candidate - unscale(segment.start)).dot(unit);
                const double length = ab.dot(unit);
                if (reverse ? position > epsilon : position < length - epsilon)
                    return i;
                if (reverse) {
                    if (i == 0)
                        return invalid_index;
                    --i;
                } else if (++i == count)
                    return invalid_index;
            }
        };
        const size_t left = find_keep(previous, true, incoming);
        const size_t right = find_keep(next, false, outgoing);
        if (exhausted)
            return fail("miter_work_budget", previous);
        if (left == invalid_index || right == invalid_index)
            continue;
        WorkingSegment retained_left = working[left], retained_right = working[right];
        retained_left.end = *candidate_point;
        retained_right.start = *candidate_point;
        retained_left.geometry_changed = retained_right.geometry_changed = true;
        retained_left.end_join_owner = retained_right.start_join_owner = working[next].source;
        if (!forward(retained_left) || !forward(retained_right) || !length_safe(retained_left) ||
            !length_safe(retained_right) || new_fold(retained_left, retained_right))
            continue;
        double before = 0.0;
        for (size_t i = left; i <= right; ++i)
            if (working[i].emit)
                before += segment_length(working[i].start, working[i].end);
        const double after = segment_length(retained_left.start, retained_left.end) +
            segment_length(retained_right.start, retained_right.end);
        result.trimmed_length_mm += std::max(0.0, before - after);
        working[left] = retained_left;
        working[right] = retained_right;
        for (size_t i = left + 1; i < right; ++i) {
            if (!checkpoint())
                return fail("miter_work_budget", i);
            working[i].emit = false;
        }
        ++result.joined_corners;
    }
    working.erase(std::remove_if(working.begin(), working.end(), [](const WorkingSegment &segment) {
        return !segment.emit;
    }), working.end());

    // A shared sample vertex keeps ordinary pixel-width changes continuous.
    // Real corners may use it only when the actual legs remain locally safe.
    for (size_t i = 1; i < working.size(); ++i) {
        if (!checkpoint())
            return fail("geometry_work_budget", working[i].source);
        auto &left = working[i - 1];
        auto &right = working[i];
        if (left.end == right.start)
            continue;

        std::optional<Point> joint;
        if (protected_segment(left) && protected_segment(right)) {
            right.starts_new_chain = true;
            continue;
        } else if (protected_segment(left))
            joint = left.end;
        else if (protected_segment(right))
            joint = right.start;
        else
            joint = quantize(0.5 * (unscale(left.end) + unscale(right.start)));
        WorkingSegment joined_left = left, joined_right = right;
        if (joint) {
            joined_left.geometry_changed |= joined_left.end != *joint;
            joined_right.geometry_changed |= joined_right.start != *joint;
            joined_left.end = *joint;
            joined_right.start = *joint;
        }
        if (joint && segment_length(left.end, *joint) <= max_join_distance &&
            segment_length(right.start, *joint) <= max_join_distance &&
            forward(joined_left) && forward(joined_right) && length_safe(joined_left) &&
            length_safe(joined_right) && !new_fold(joined_left, joined_right)) {
            left = joined_left;
            right = joined_right;
        } else {
            right.starts_new_chain = true;
            // Remember only an otherwise safe ordinary sample join. This is
            // not permission to cross a color/protection anchor or another miter.
            right.recoverable_short_sample_join = joint &&
                segment_length(left.end, *joint) <= max_join_distance &&
                segment_length(right.start, *joint) <= max_join_distance &&
                forward(joined_left) && forward(joined_right) && !new_fold(joined_left, joined_right) &&
                (!length_safe(joined_left) || !length_safe(joined_right)) &&
                !protected_segment(left) && !protected_segment(right) &&
                spans[left.source].protection_prepared && spans[right.source].protection_prepared &&
                !spans[left.source].unanchored_desired && !spans[right.source].unanchored_desired &&
                right.source == left.source + 1 &&
                spans[left.source].source_edge == spans[right.source].source_edge &&
                source_directions[left.source].dot(source_directions[right.source]) > 0.999 &&
                left.end_join_owner == invalid_index && right.start_join_owner == invalid_index;
        }
    }

    // Sharing a later pixel vertex can bend an already owned miter into a
    // fold. Re-intersect its two surviving legs with their independent inner
    // endpoints, keeping both neighboring joints and all deleted samples fixed.
    const auto rejoin_owned_junction = [&](size_t left_index, size_t right_index, bool commit) {
        const auto &left = working[left_index];
        const auto &right = working[right_index];
        if (left.end_join_owner == invalid_index || left.end_join_owner != right.start_join_owner ||
            left.end != right.start || protected_segment(left) || protected_segment(right) ||
            left.clipped || right.clipped || left.rolled_back || right.rolled_back)
            return false;
        const Vec2d a = unscale(left.start), b = unscale(spans[left.source].shifted_b);
        const Vec2d c = unscale(spans[right.source].shifted_a), d = unscale(right.end);
        const Vec2d ab = b - a, cd = d - c;
        const double denominator = cross(ab, cd);
        if (std::abs(denominator) <= 1e-12)
            return false;
        const double t = cross(c - a, cd) / denominator;
        const double u = cross(c - a, ab) / denominator;
        if (t < 0.0 || t > 1.0 || u < 0.0 || u > 1.0)
            return false;
        const auto joint = quantize(a + t * ab);
        if (!joint || segment_length(left.end, *joint) > max_join_distance ||
            segment_length(right.start, *joint) > max_join_distance)
            return false;
        WorkingSegment joined_left = left, joined_right = right;
        joined_left.end = joined_right.start = *joint;
        joined_left.geometry_changed = joined_right.geometry_changed = true;
        if (!forward(joined_left) || !forward(joined_right) || !length_safe(joined_left) ||
            !length_safe(joined_right) || new_fold(joined_left, joined_right))
            return false;
        if (!commit)
            return true;
        const double before = segment_length(left.start, left.end) + segment_length(right.start, right.end);
        const double after = segment_length(joined_left.start, joined_left.end) +
            segment_length(joined_right.start, joined_right.end);
        working[left_index] = joined_left;
        working[right_index] = joined_right;
        result.trimmed_length_mm += std::max(0.0, before - after);
        return true;
    };

    // Corner replacements preserve all unrelated owners. Count once rather
    // than rescanning a densely sampled path for every owned corner.
    std::vector<size_t> corner_owner_references(count, 0);
    for (const auto &segment : working) {
        if (!checkpoint())
            return fail("miter_work_budget", segment.source);
        for (const size_t owner : {segment.start_join_owner, segment.end_join_owner})
            if (owner != invalid_index)
                ++corner_owner_references[owner];
    }

    // A width gradient bends the sampled offset run. The corner's two nearest
    // supporting lines may miss a valid crossing farther along those runs.
    // After sharing sample vertices, prefer an actual finite crossing;
    // retain the source order and each surviving sample's target width.
    for (size_t corner = 1; corner < working.size(); ++corner) {
        const size_t previous = corner - 1;
        if (!checkpoint())
            return fail("miter_work_budget", working[corner].source);
        const size_t corner_owner = working[previous].end_join_owner;
        if (corner_owner != working[corner].start_join_owner ||
            source_directions[working[previous].source].dot(source_directions[working[corner].source]) > cos_min_corner)
            continue;
        // Only this paired junction may be replaced. References elsewhere
        // would make deleting its corner samples unsafe.
        if (corner_owner != invalid_index && corner_owner_references[corner_owner] != 2)
            continue;
        std::vector<size_t> recoverable_boundaries;
        const auto corner_run = [&](bool reverse) {
            std::vector<std::pair<size_t, double>> run;
            const size_t begin = reverse ? previous : corner;
            const Vec2d source_direction = source_directions[working[begin].source];
            double distance = 0.0;
            for (size_t i = begin;;) {
                if (!checkpoint())
                    break;
                const auto &segment = working[i];
                const size_t inner_owner = reverse ? segment.end_join_owner : segment.start_join_owner;
                if (protected_segment(segment) || segment.clipped ||
                    spans[segment.source].unanchored_desired ||
                    source_directions[segment.source].dot(source_direction) <= 0.999 ||
                    (inner_owner != invalid_index && !(i == begin && inner_owner == corner_owner)))
                    break;
                run.emplace_back(i, distance);
                distance += segment_length(segment.start, segment.end);
                if (distance >= max_local_trim)
                    break;
                if (reverse) {
                    if (i == 0 || segment.start_join_owner != invalid_index)
                        break;
                    if (segment.starts_new_chain || working[i - 1].end != segment.start) {
                        if (!segment.recoverable_short_sample_join)
                            break;
                        recoverable_boundaries.push_back(i);
                    }
                    --i;
                } else {
                    if (i + 1 == working.size() || segment.end_join_owner != invalid_index)
                        break;
                    if (working[i + 1].starts_new_chain || segment.end != working[i + 1].start) {
                        if (!working[i + 1].recoverable_short_sample_join)
                            break;
                        recoverable_boundaries.push_back(i + 1);
                    }
                    ++i;
                }
            }
            return run;
        };
        const auto incoming = corner_run(true), outgoing = corner_run(false);
        size_t keep_left = invalid_index, keep_right = invalid_index;
        Point joint;
        double best_removed = std::numeric_limits<double>::infinity();
        double best_extension = std::numeric_limits<double>::infinity();
        bool corner_has_finite_crossing = false;
        const auto find_corner = [&](bool allow_extension, bool independent_inner) {
            for (const auto &[left, left_removed] : incoming) {
                const Vec2d a = unscale(working[left].start);
                const Vec2d b = unscale(independent_inner ? spans[working[left].source].shifted_b : working[left].end);
                const Vec2d ab = b - a;
                for (const auto &[right, right_removed] : outgoing) {
                    if (!checkpoint())
                        return;
                    // A recovery must consume every rejected boundary it crossed;
                    // merely looking beyond one cannot retain that travel gap.
                    if (std::any_of(recoverable_boundaries.begin(), recoverable_boundaries.end(),
                            [left = left, right = right](size_t boundary) { return left >= boundary || right < boundary; }))
                        continue;
                    // A midpoint joint itself is already continuous. Only a
                    // farther crossing can remove an overlapping local loop.
                    if (!independent_inner && left == previous && right == corner && working[left].end == working[right].start)
                        continue;
                    const Vec2d c = unscale(independent_inner ? spans[working[right].source].shifted_a : working[right].start);
                    const Vec2d d = unscale(working[right].end), cd = d - c;
                    const double denominator = cross(ab, cd);
                    if (std::abs(denominator) <= 1e-12)
                        continue;
                    const double t = cross(c - a, cd) / denominator;
                    const double u = cross(c - a, ab) / denominator;
                    if (t < 0.0 || u > 1.0 || (!allow_extension && (t > 1.0 || u < 0.0)))
                        continue;
                    // The ordinary adjacent shared midpoint was excluded above.
                    // Record a real nonadjacent finite crossing before candidate
                    // safety guards, so a safe independent-support alternative
                    // can repair it without requiring an adjacent reversal.
                    if (!allow_extension && !independent_inner)
                        corner_has_finite_crossing = true;
                    const Vec2d left_extension = std::max(0.0, t - 1.0) * ab;
                    const Vec2d right_extension = std::max(0.0, -u) * cd;
                    const double extend_left = left_extension.norm(), extend_right = right_extension.norm();
                    // Bound both physical movement and progress along the original
                    // source edge. A slanted pixel tangent can be longer than its
                    // source sample without advancing beyond that sample's extent.
                    if (extend_left > std::min({ab.norm(), 0.5 * working[left].width_mm, max_local_trim}) + epsilon ||
                        extend_right > std::min({cd.norm(), 0.5 * working[right].width_mm, max_local_trim}) + epsilon ||
                        left_extension.dot(source_directions[working[left].source]) > source_lengths[working[left].source] + epsilon ||
                        right_extension.dot(source_directions[working[right].source]) > source_lengths[working[right].source] + epsilon)
                        continue;
                    // Do not bypass the exact-color guard for consuming a
                    // sub-resolution remnant by calling it a tangent extension.
                    if ((extend_left > 0.0 && extend_left < 0.002 && left < previous &&
                         working[left].width_mm != working[left + 1].width_mm) ||
                        (extend_right > 0.0 && extend_right < 0.002 && right > corner &&
                         working[right].width_mm != working[right - 1].width_mm))
                        continue;
                    const Vec2d intersection = a + t * ab;
                    if (allow_extension) {
                        const Point source_corner = spans[corner_owner == invalid_index ? working[corner].source : corner_owner].source_a;
                        const Vec2d from_corner = intersection - unscale(source_corner);
                        if (from_corner.dot(source_directions[working[left].source]) > epsilon ||
                            from_corner.dot(source_directions[working[right].source]) < -epsilon)
                            continue;
                    }
                    const auto point = quantize(intersection);
                    if (!point)
                        continue;
                    WorkingSegment first = working[left], last = working[right];
                    first.end = last.start = *point;
                    first.geometry_changed = last.geometry_changed = true;
                    const double trim_left = left_removed + (independent_inner ?
                        segment_length(working[left].start, working[left].end) - segment_length(working[left].start, *point) :
                        (t > 1.0 ? -1.0 : 1.0) * segment_length(*point, working[left].end));
                    const double trim_right = right_removed + (independent_inner ?
                        segment_length(working[right].start, working[right].end) - segment_length(*point, working[right].end) :
                        (u < 0.0 ? -1.0 : 1.0) * segment_length(working[right].start, *point));
                    // Restoring an independent inner support can undo a midpoint
                    // shortening without extending beyond that desired support.
                    // Keep actual net length for ranking/statistics, but bound
                    // each retained leg against its own independent support.
                    const double trim_limit_left = independent_inner ?
                        left_removed + ab.norm() - segment_length(working[left].start, *point) : trim_left;
                    const double trim_limit_right = independent_inner ?
                        right_removed + cd.norm() - segment_length(*point, working[right].end) : trim_right;
                    const double removed = trim_left + trim_right;
                    const double extension = extend_left + extend_right;
                    const bool better = allow_extension ? extension < best_extension ||
                        (extension == best_extension && removed < best_removed) : removed < best_removed;
                    size_t retained_left = left, retained_right = right;
                    const auto retain_printable = [&](bool reverse, size_t &index, WorkingSegment &retained) {
                        if (length_safe(retained))
                            return true;
                        const auto &run = reverse ? incoming : outgoing;
                        // A sub-EPSILON remainder is precisely what is being
                        // absorbed; check its direction without the length floor.
                        const Vec2d remnant = direction_mm(retained.start, retained.end);
                        if (remnant.dot(source_directions[retained.source]) <= 0.0 ||
                            (reverse ? index <= run.back().first : index >= run.back().first))
                            return false;
                        const size_t neighbor_index = reverse ? index - 1 : index + 1;
                        const auto &original = working[index];
                        const auto &neighbor = working[neighbor_index];
                        if (original.width_mm != neighbor.width_mm || protected_segment(neighbor) || neighbor.clipped ||
                            spans[neighbor.source].unanchored_desired ||
                            (reverse ? original.starts_new_chain || neighbor.end != original.start ||
                                       original.start_join_owner != invalid_index || neighbor.end_join_owner != invalid_index :
                                       neighbor.starts_new_chain || original.end != neighbor.start ||
                                       original.end_join_owner != invalid_index || neighbor.start_join_owner != invalid_index))
                            return false;
                        // Absorb only a sub-resolution remainder into its same-width
                        // neighbor. Its quantized chord must lie exactly on that
                        // neighbor's line, so no connector or new bend is introduced.
                        if (Int128::sign_determinant_2x2_filtered(
                                int64_t(neighbor.end.x()) - int64_t(neighbor.start.x()),
                                int64_t(neighbor.end.y()) - int64_t(neighbor.start.y()),
                                int64_t(point->x()) - int64_t(neighbor.start.x()),
                                int64_t(point->y()) - int64_t(neighbor.start.y())) != 0)
                            return false;
                        const Vec2d extension = reverse ? direction_mm(neighbor.end, *point) : direction_mm(*point, neighbor.start);
                        if (extension.dot(direction_mm(neighbor.start, neighbor.end)) < 0.0)
                            return false;
                        retained = neighbor;
                        if (reverse) retained.end = *point; else retained.start = *point;
                        retained.geometry_changed = true;
                        index = neighbor_index;
                        return forward(retained) && length_safe(retained);
                    };
                    if (!better || trim_limit_left < -epsilon || trim_limit_right < -epsilon ||
                        left_removed + segment_length(*point, working[left].end) > max_local_trim ||
                        right_removed + segment_length(working[right].start, *point) > max_local_trim ||
                        !retain_printable(true, retained_left, first) || !retain_printable(false, retained_right, last) ||
                        !forward(first) || !forward(last) || new_fold(first, last))
                        continue;
                    keep_left = retained_left;
                    keep_right = retained_right;
                    joint = *point;
                    best_removed = removed;
                    best_extension = extension;
                }
            }
        };
        find_corner(false, false);
        // A valid tangent can stop just short of an overlapping corner sample.
        // Finite joins take precedence; fallback extends only toward this corner
        // and prefers the smallest movement. All ordinary safety checks remain.
        const bool needs_join = working[corner].starts_new_chain || new_fold(working[previous], working[corner]) ||
            !recoverable_boundaries.empty() || corner_has_finite_crossing;
        if (!exhausted && keep_left == invalid_index && needs_join &&
            !rejoin_owned_junction(previous, corner, false)) {
            find_corner(true, false);
            // A discarded corner pixel may already have pulled a retained
            // sample midpoint away from its independent desired support.
            // Keep outer joints fixed and restore only those two inner supports.
            if (!exhausted && keep_left == invalid_index)
                find_corner(true, true);
        }
        if (exhausted)
            return fail("miter_work_budget", working[corner].source);
        if (keep_left == invalid_index)
            continue;
        auto &left = working[keep_left];
        auto &right = working[keep_right];
        const size_t owner = corner_owner == invalid_index ? working[corner].source : corner_owner;
        left.end = right.start = joint;
        left.geometry_changed = right.geometry_changed = true;
        left.end_join_owner = right.start_join_owner = owner;
        right.starts_new_chain = false;
        right.recoverable_short_sample_join = false;
        working.erase(working.begin() + keep_left + 1, working.begin() + keep_right);
        result.trimmed_length_mm += std::max(0.0, best_removed);
        if (corner_owner == invalid_index) {
            corner_owner_references[owner] += 2;
            ++result.joined_corners;
        }
        corner = keep_left + 1;
    }

    // A caller-owned loop seam is a deliberate clipping gap, not an unrelated
    // open-path crossing. Rebuild only a conflicting same-width seam and clip
    // its tail by the original arc length; never use bead-clearance expansion.
    const auto join_clipped_seam = [&]() {
        if (!seam_context.complete_loop || working.size() < 3 ||
            seam_context.clip_length_mm <= epsilon || seam_context.clip_length_mm > max_local_trim ||
            protected_segment(working.front()) || protected_segment(working.back()) ||
            spans.front().unanchored_desired || spans.back().unanchored_desired ||
            working.front().clipped || working.back().clipped ||
            working.front().start_join_owner != invalid_index ||
            working.back().end_join_owner != invalid_index ||
            std::abs(working.front().width_mm - working.back().width_mm) > 1e-6)
            return false;
        if (!checkpoint())
            return false;
        const Vec2d a = unscale(working.front().start), b = unscale(working.front().end);
        const Vec2d c = unscale(working.back().start), d = unscale(working.back().end);
        const Vec2d incoming = d - c, outgoing = b - a;
        const double denominator = cross(outgoing, incoming);
        if (outgoing.norm() <= epsilon || incoming.norm() <= epsilon ||
            std::abs(denominator) <= 1e-12)
            return false;
        const double first_t = cross(c - a, incoming) / denominator;
        const double last_t = cross(c - a, outgoing) / denominator;
        // The conflicting legs can contain several short samples. Verify
        // finite coverage of their supporting-line intersection below.
        if (first_t < 0.0 || last_t > 1.0)
            return false;
        const Vec2d intersection = a + first_t * outgoing;
        if (!intersection.allFinite() || (intersection - a).norm() > max_join_distance ||
            (intersection - d).norm() > max_join_distance)
            return false;
        const auto joint = quantize(intersection);
        if (!joint)
            return false;
        const auto seam_keep = [&](bool prefix) -> size_t {
            const Vec2d unit = (prefix ? outgoing : incoming).normalized();
            for (size_t i = prefix ? 0 : working.size() - 1;;) {
                if (!checkpoint())
                    return invalid_index;
                const auto &segment = working[i];
                const Vec2d leg = direction_mm(segment.start, segment.end);
                if (protected_segment(segment) || segment.clipped ||
                    spans[segment.source].unanchored_desired ||
                    std::abs(segment.width_mm - working.front().width_mm) > 1e-6 ||
                    (prefix ? segment.start_join_owner : segment.end_join_owner) != invalid_index ||
                    leg.norm() <= epsilon || leg.normalized().dot(unit) <= 0.999 ||
                    std::abs(cross(intersection - unscale(segment.start), unit)) > std::max(epsilon, 1e-5))
                    return invalid_index;
                const double position = (intersection - unscale(segment.start)).dot(unit);
                const double length = leg.dot(unit);
                if (prefix ? position < length - epsilon : position > epsilon)
                    return (prefix ? position >= -epsilon : position <= length + epsilon) ? i : invalid_index;
                // Never cross another corner, a travel gap, or a color or
                // protection boundary to acquire finite coverage of the seam.
                if (prefix) {
                    if (i + 1 == working.size() || segment.end_join_owner != invalid_index ||
                        working[i + 1].starts_new_chain || segment.end != working[i + 1].start)
                        return invalid_index;
                    ++i;
                } else {
                    if (i == 0 || segment.start_join_owner != invalid_index || segment.starts_new_chain ||
                        working[i - 1].end != segment.start)
                        return invalid_index;
                    --i;
                }
            }
        };
        size_t first_keep = seam_keep(true);
        size_t keep = seam_keep(false);
        if (first_keep == invalid_index || keep == invalid_index || first_keep >= keep)
            return false;
        WorkingSegment first = working[first_keep];
        first.start = *joint;
        first.geometry_changed |= first.start != working[first_keep].start;
        if (!forward(first))
            return false;

        // A seam must not export a new sub-resolution remnant between its
        // intersection and an already accepted corner. Consume only such short
        // free pieces, retaining the next corner exactly where it was joined.
        // The consumed arc belongs to the same deliberate gap, so subtract it
        // from the tail clipping rather than making the gap longer.
        double consumed_prefix_arc = 0.0;
        std::vector<size_t> owner_references;
        if (!length_safe(first)) {
            owner_references.assign(count, 0);
            for (const auto &segment : working) {
                if (!checkpoint())
                    return false;
                for (const size_t owner : {segment.start_join_owner, segment.end_join_owner}) {
                    if (owner == invalid_index)
                        continue;
                    if (owner >= count)
                        return false;
                    ++owner_references[owner];
                }
            }
        }
        while (!length_safe(first)) {
            if (!checkpoint() || first_keep + 1 >= working.size())
                return false;
            const auto &next = working[first_keep + 1];
            if (protected_segment(first) || first.clipped ||
                protected_segment(next) || next.clipped || next.starts_new_chain ||
                spans[next.source].unanchored_desired || first.end != next.start ||
                std::abs(first.width_mm - next.width_mm) > 1e-6 ||
                first.end_join_owner != next.start_join_owner)
                return false;
            const size_t owner = first.end_join_owner;
            if (owner != invalid_index && owner_references[owner] != 2)
                return false;
            const double length = segment_length(first.start, first.end);
            const double next_arc = consumed_prefix_arc + length;
            if (!std::isfinite(next_arc) || next_arc + 2.0 * SCALING_FACTOR >= seam_context.clip_length_mm ||
                segment_length(working.front().start, *joint) + next_arc > max_local_trim)
                return false;
            consumed_prefix_arc = next_arc;
            if (owner != invalid_index)
                owner_references[owner] = 0;
            first = next;
            // The consumed pair's surviving endpoint becomes the seam anchor.
            // No coordinate or owner outside this prefix is changed.
            first.start_join_owner = invalid_index;
            ++first_keep;
            if (!forward(first))
                return false;
        }

        WorkingSegment last = working[keep];
        last.end = *joint;
        double remaining = seam_context.clip_length_mm - consumed_prefix_arc;
        double actual_tail_arc = 0.0;
        double removed_tail = segment_length(*joint, working.back().end);
        Point tail_cut_anchor;
        double tail_cut_remaining = 0.0;
        double preceding_tail_arc = 0.0;
        for (;;) {
            if (!checkpoint() || keep <= first_keep || protected_segment(last) || last.clipped ||
                last.end_join_owner != invalid_index ||
                std::abs(last.width_mm - first.width_mm) > 1e-6)
                return false;
            const double length = segment_length(last.start, last.end);
            if (!std::isfinite(length) || length <= epsilon)
                return false;
            if (remaining < length - epsilon || remaining <= epsilon) {
                const Vec2d unit = direction_mm(last.start, last.end) / length;
                const auto end = quantize(unscale(last.end) - remaining * unit);
                if (!end)
                    return false;
                tail_cut_anchor = last.end;
                tail_cut_remaining = remaining;
                preceding_tail_arc = actual_tail_arc;
                const double actual_cut = segment_length(last.end, *end);
                last.end = *end;
                last.geometry_changed |= last.end != working[keep].end;
                last.clipped |= last.end != working[keep].end;
                actual_tail_arc += actual_cut;
                removed_tail += actual_cut;
                break;
            }
            // Crossing another owned corner, protection or existing travel
            // would change more than this seam. Decline before any mutation.
            if (last.start_join_owner != invalid_index || last.starts_new_chain ||
                working[keep - 1].end != last.start)
                return false;
            actual_tail_arc += length;
            removed_tail += length;
            remaining = std::max(0.0, remaining - length);
            if (removed_tail > max_local_trim)
                return false;
            last = working[--keep];
        }
        const double removed_first_at_zero = segment_length(working.front().start, *joint) + consumed_prefix_arc;
        double phase_arc = 0.0;
        if (!length_safe(last)) {
            // Keep the deliberate gap's arc length fixed. If its tail lands just
            // short of a printable remnant, advance both seam anchors on these
            // same two legs instead of consuming another corner or widening it.
            const WorkingSegment first_at_zero = first;
            const double first_length = segment_length(first.start, first.end);
            const double tail_length = segment_length(last.start, tail_cut_anchor);
            const double quantization_margin = 2.0 * SCALING_FACTOR;
            const double first_minimum = source_lengths[first.source] < 0.002 ? EPSILON : 0.002;
            const double minimum_phase = std::max(0.0,
                0.002 + quantization_margin - (tail_length - tail_cut_remaining));
            const double maximum_phase = std::min({
                first_length - first_minimum - quantization_margin,
                tail_cut_remaining - quantization_margin,
                max_local_trim - removed_first_at_zero - quantization_margin});
            if (!std::isfinite(minimum_phase) || !std::isfinite(maximum_phase) ||
                minimum_phase > maximum_phase || first_length <= epsilon || tail_length <= epsilon)
                return false;
            const Vec2d first_unit = direction_mm(first.start, first.end) / first_length;
            const Vec2d tail_unit = direction_mm(last.start, tail_cut_anchor) / tail_length;
            bool phase_found = false;
            // The interval already reserves coordinate-rounding room. Check a
            // bounded number of neighbouring quantization cells in increasing
            // phase order, always keeping both existing internal corners fixed.
            for (size_t attempt = 0; attempt < 16; ++attempt) {
                if (!checkpoint())
                    return false;
                const double phase = minimum_phase + double(attempt) * SCALING_FACTOR;
                if (phase > maximum_phase)
                    break;
                const auto start = quantize(unscale(first_at_zero.start) + phase * first_unit);
                const auto end = quantize(unscale(tail_cut_anchor) -
                    (tail_cut_remaining - phase) * tail_unit);
                if (!start || !end)
                    continue;
                WorkingSegment moved_first = first_at_zero, moved_last = last;
                moved_first.start = *start;
                moved_last.end = *end;
                moved_first.geometry_changed |= moved_first.start != first_at_zero.start;
                moved_last.geometry_changed |= moved_last.end != working[keep].end;
                moved_last.clipped |= moved_last.end != working[keep].end;
                const double moved_arc = segment_length(first_at_zero.start, *start);
                const double tail_arc = preceding_tail_arc + segment_length(tail_cut_anchor, *end);
                const double tail_removed = segment_length(*joint, working.back().end) + tail_arc;
                if (!forward(moved_first) || !length_safe(moved_first) ||
                    !forward(moved_last) || !length_safe(moved_last) || new_fold(moved_last, moved_first) ||
                    std::abs(consumed_prefix_arc + moved_arc + tail_arc - seam_context.clip_length_mm) >
                        quantization_margin ||
                    tail_removed > max_local_trim ||
                    removed_first_at_zero + moved_arc + tail_removed > total_crop_budget - cropped_mm)
                    continue;
                first = moved_first;
                last = moved_last;
                phase_arc = moved_arc;
                actual_tail_arc = tail_arc;
                removed_tail = tail_removed;
                phase_found = true;
                break;
            }
            if (!phase_found)
                return false;
        }
        const double removed_first = removed_first_at_zero + phase_arc;
        const double removed = removed_first + removed_tail;
        if (!forward(last) || !length_safe(last) || new_fold(last, first) ||
            std::abs(consumed_prefix_arc + phase_arc + actual_tail_arc - seam_context.clip_length_mm) > 2.0 * SCALING_FACTOR ||
            removed_tail > max_local_trim || removed > total_crop_budget - cropped_mm)
            return false;
        // All changes commit together. No deleted/cropped source sample is
        // reconstructed, and the new paired anchors remain fixed thereafter.
        working[first_keep] = first;
        working[keep] = last;
        working.erase(working.begin() + keep + 1, working.end());
        working.erase(working.begin(), working.begin() + first_keep);
        expected_start = first.start;
        expected_end = last.end;
        cropped_mm += removed;
        result.trimmed_length_mm += removed;
        ++result.joined_seams;
        return true;
    };
    join_clipped_seam();
    if (exhausted)
        return fail("seam_work_budget");

    const auto available = [&](size_t index, bool reverse) {
        double distance = 0.0;
        for (size_t i = index;;) {
            if (!checkpoint() || protected_segment(working[i]))
                break;
            const double length = segment_length(working[i].start, working[i].end);
            const bool endpoint = reverse ? i == 0 : i + 1 == working.size();
            distance += endpoint ? std::max(0.0, length - std::min(0.002, length)) : length;
            if (distance >= max_local_trim || endpoint ||
                (reverse ? working[i].starts_new_chain : working[i + 1].starts_new_chain))
                break;
            if (reverse)
                --i;
            else
                ++i;
        }
        return std::min(distance, max_local_trim);
    };
    const auto trim_location = [&](size_t index, bool reverse, double distance) {
        TrimLocation location;
        double remaining = distance;
        for (size_t i = index;;) {
            if (!checkpoint())
                return location;
            const auto &segment = working[i];
            const double length = segment_length(segment.start, segment.end);
            if (protected_segment(segment) || remaining < length - epsilon || remaining <= epsilon) {
                if (protected_segment(segment) && remaining > epsilon)
                    return location;
                const double amount = protected_segment(segment) ? 0.0 : std::min(remaining, length);
                const Vec2d unit = direction_mm(segment.start, segment.end).normalized();
                Vec2d point_mm = unscale(reverse ? segment.end : segment.start);
                if (reverse) point_mm -= amount * unit; else point_mm += amount * unit;
                const auto point = quantize(point_mm);
                if (point)
                    location = {i, *point, distance};
                return location;
            }
            remaining -= length;
            if (reverse) {
                if (i == 0 || segment.starts_new_chain)
                    return location;
                --i;
            } else {
                if (i + 1 == working.size() || working[i + 1].starts_new_chain)
                    return location;
                ++i;
            }
        }
    };
    const auto crop_junction = [&](size_t left, size_t right) {
        const double left_available = available(left, true), right_available = available(right, false);
        if (exhausted)
            return false;
        const double limit = std::max(left_available, right_available);
        const auto evaluate = [&](double distance, TrimLocation &a, TrimLocation &b) {
            a = trim_location(left, true, std::min(distance, left_available));
            b = trim_location(right, false, std::min(distance, right_available));
            if (a.segment == invalid_index || b.segment == invalid_index || a.segment >= b.segment)
                return false;
            WorkingSegment kept_left = working[a.segment], kept_right = working[b.segment];
            kept_left.geometry_changed |= kept_left.end != a.point;
            kept_right.geometry_changed |= kept_right.start != b.point;
            kept_left.end = a.point;
            kept_right.start = b.point;
            if (!length_safe(kept_left) || !length_safe(kept_right))
                return false;
            const double required = 0.5 * (working[a.segment].width_mm +
                                           working[b.segment].width_mm) + 0.001;
            return segment_distance(working[a.segment].start, a.point, b.point, working[b.segment].end) >= required;
        };
        TrimLocation a, b;
        if (evaluate(0.0, a, b)) {
            working[right].starts_new_chain = true;
            return true;
        }
        double low = 0.0, high = 0.0;
        for (size_t sample = 1; sample <= 64; ++sample) {
            if (!checkpoint())
                return false;
            const double distance = limit * double(sample) / 64.0;
            if (evaluate(distance, a, b)) {
                high = distance;
                break;
            }
            low = distance;
        }
        if (high == 0.0)
            return false;
        for (size_t iteration = 0; iteration < 24; ++iteration) {
            if (!checkpoint())
                return false;
            const double middle = 0.5 * (low + high);
            if (evaluate(middle, a, b))
                high = middle;
            else
                low = middle;
        }
        if (!evaluate(high, a, b) || cropped_mm + a.removed_mm + b.removed_mm > total_crop_budget)
            return false;
        if (working[a.segment].end != a.point) {
            working[a.segment].geometry_changed = working[a.segment].clipped = true;
            working[a.segment].end_join_owner = invalid_index;
        }
        if (working[b.segment].start != b.point) {
            working[b.segment].geometry_changed = working[b.segment].clipped = true;
            working[b.segment].start_join_owner = invalid_index;
        }
        working[a.segment].end = a.point;
        working[b.segment].start = b.point;
        working[b.segment].starts_new_chain = true;
        working.erase(working.begin() + a.segment + 1, working.begin() + b.segment);
        cropped_mm += a.removed_mm + b.removed_mm;
        result.trimmed_length_mm += a.removed_mm + b.removed_mm;
        return true;
    };

    // Deliberate travel gaps need no extrusion connector. Their actual finite
    // extrusion legs still pass the same global intersection/overlap checks;
    // proximity alone does not turn every offset discontinuity into a failure.
    // Clip one actual free extrusion against the finite conflicting segment.
    // The intersection's responsibility comes from the emitted source mapping;
    // it never selects an unrelated (possibly protected) source corner.
    const auto crop_intersection = [&](size_t index, size_t other, const Vec2d &position) {
        if (protected_segment(working[index]))
            return false;
        const WorkingSegment original = working[index];
        const Vec2d a = unscale(original.start), b = unscale(original.end), ab = b - a;
        const double length = ab.norm();
        if (length <= epsilon)
            return false;
        const Vec2d c = unscale(working[other].start), d = unscale(working[other].end);
        const double center = std::clamp((position - a).dot(ab) / ab.squaredNorm(), 0.0, 1.0);
        const double spacing = 0.5 * (original.width_mm + working[other].width_mm) + 0.001;
        const auto outside = [&](double t) { return point_segment_distance(a + t * ab, c, d) >= spacing; };
        double lower = 0.0, upper = 1.0;
        if (outside(0.0)) {
            double lo = 0.0, hi = center;
            for (size_t i = 0; i < 32; ++i) {
                if (!checkpoint())
                    return false;
                const double mid = 0.5 * (lo + hi);
                if (outside(mid)) lo = mid; else hi = mid;
            }
            lower = lo;
        }
        if (outside(1.0)) {
            double lo = center, hi = 1.0;
            for (size_t i = 0; i < 32; ++i) {
                if (!checkpoint())
                    return false;
                const double mid = 0.5 * (lo + hi);
                if (outside(mid)) hi = mid; else lo = mid;
            }
            upper = hi;
        }
        // Independently shifted seam endpoints must survive. If the conflict
        // actually contains an anchor, the other free participant must repair it.
        if (index == 0 && lower * length < 0.002) {
            if (point_segment_distance(a, c, d) <= epsilon || center * length <= 0.002)
                return false;
            lower = std::min(0.002 / length, center);
        }
        if (index + 1 == working.size() && (1.0 - upper) * length < 0.002) {
            if (point_segment_distance(b, c, d) <= epsilon || (1.0 - center) * length <= 0.002)
                return false;
            upper = std::max(1.0 - 0.002 / length, center);
        }
        auto left_end = quantize(a + lower * ab), right_start = quantize(a + upper * ab);
        if (!left_end || !right_start)
            return false;
        const double minimum = source_lengths[original.source] >= 0.002 ? 0.002 : double(EPSILON);
        // Preserve an anchored remnant after integer quantization as well as in
        // continuous space. Rounding a nominal minimum-length remnant can make
        // it shorter than that same minimum. Move only its cut endpoint, by at
        // most two coordinate units toward the conflict, and recheck its actual
        // length; the anchor, minimum and subsequent full-chain checks stay fixed.
        if (index == 0 && segment_length(original.start, *left_end) < minimum) {
            const double corrected = std::min((minimum + 2.0 * SCALING_FACTOR) / length, center);
            if (corrected > lower)
                left_end = quantize(a + corrected * ab);
        }
        if (index + 1 == working.size() && segment_length(*right_start, original.end) < minimum) {
            const double corrected = std::max(1.0 - (minimum + 2.0 * SCALING_FACTOR) / length, center);
            if (corrected < upper)
                right_start = quantize(a + corrected * ab);
        }
        if (!left_end || !right_start)
            return false;
        const double left_length = segment_length(original.start, *left_end);
        const double right_length = segment_length(*right_start, original.end);
        const bool keep_left = left_length >= minimum, keep_right = right_length >= minimum;
        if ((index == 0 && !keep_left) || (index + 1 == working.size() && !keep_right))
            return false;
        // A new sub-resolution fragment belongs to the cut, not to G-code.
        const double removed = length - (keep_left ? left_length : 0.0) - (keep_right ? right_length : 0.0);
        if (removed <= epsilon || removed > max_local_trim || cropped_mm + removed > total_crop_budget)
            return false;
        std::vector<WorkingSegment> pieces;
        if (keep_left) {
            WorkingSegment piece = original;
            piece.end = *left_end;
            piece.end_join_owner = invalid_index;
            piece.geometry_changed = piece.clipped = true;
            pieces.push_back(piece);
        }
        if (keep_right) {
            WorkingSegment piece = original;
            piece.start = *right_start;
            piece.start_join_owner = invalid_index;
            piece.starts_new_chain = true;
            piece.geometry_changed = piece.clipped = true;
            pieces.push_back(piece);
        }
        if (index + 1 < working.size() && (pieces.empty() || pieces.back().end != original.end))
            working[index + 1].starts_new_chain = true;
        working.erase(working.begin() + index);
        working.insert(working.begin() + index, pieces.begin(), pieces.end());
        cropped_mm += removed;
        result.trimmed_length_mm += removed;
        return true;
    };

    // A later sampled connection can invalidate a previously safe miter.
    // Undo only this surviving free junction, never another join's endpoint or
    // a globally clipped fragment. Deleted source samples remain deleted.
    const auto rollback_junction = [&](size_t left_index, size_t right_index) {
        const auto &left = working[left_index];
        const auto &right = working[right_index];
        if (protected_segment(left) || protected_segment(right) || left.clipped || right.clipped ||
            left.rolled_back || right.rolled_back)
            return false;
        const size_t owner = left.end_join_owner == right.start_join_owner ? left.end_join_owner : invalid_index;
        WorkingSegment restored_left = left, restored_right = right;
        const auto restore = [&](WorkingSegment &segment, bool first, bool last) {
            const auto &input = spans[segment.source];
            if (segment.start_join_owner == invalid_index || segment.start_join_owner == owner) {
                segment.start = first ? expected_start : input.shifted_a;
                segment.start_join_owner = invalid_index;
            }
            if (segment.end_join_owner == invalid_index || segment.end_join_owner == owner) {
                segment.end = last ? expected_end : input.shifted_b;
                segment.end_join_owner = invalid_index;
            }
            segment.geometry_changed = segment.rolled_back = true;
        };
        restore(restored_left, left_index == 0, left_index + 1 == working.size());
        restore(restored_right, right_index == 0, right_index + 1 == working.size());
        if ((restored_left.start == left.start && restored_left.end == left.end &&
             restored_right.start == right.start && restored_right.end == right.end) ||
            !forward(restored_left) || !forward(restored_right) ||
            !length_safe(restored_left) || !length_safe(restored_right) ||
            (restored_left.end == restored_right.start && new_fold(restored_left, restored_right)))
            return false;
        if ((left_index == 0 && restored_left.start != expected_start) ||
            (right_index + 1 == working.size() && restored_right.end != expected_end))
            return false;
        working[left_index] = restored_left;
        working[right_index] = restored_right;
        if (left_index != 0 && working[left_index - 1].end != restored_left.start)
            working[left_index].starts_new_chain = true;
        working[right_index].starts_new_chain = restored_left.end != restored_right.start;
        if (right_index + 1 < working.size() && restored_right.end != working[right_index + 1].start)
            working[right_index + 1].starts_new_chain = true;
        return true;
    };
    // Only after the existing local crop cannot resolve a prepared protected
    // boundary, release that free endpoint back to its independent sample.
    // Its other endpoint may belong to an already completed miter: never move
    // that endpoint, reconstruct a clipped fragment, or revive deleted spans.
    const auto restore_protected_junction = [&](size_t left_index, size_t right_index) {
        const auto &left = working[left_index];
        const auto &right = working[right_index];
        const bool protected_left = protected_segment(left);
        if (protected_left == protected_segment(right) || right.source != left.source + 1)
            return false;
        const size_t free_index = protected_left ? right_index : left_index;
        const auto &free = working[free_index];
        const auto &input = spans[free.source];
        const auto &protected_input = spans[protected_left ? left.source : right.source];
        const unsigned endpoint = protected_left ? 1u : 2u;
        if (!input.protection_prepared || !protected_input.protection_prepared ||
            !input.unanchored_desired || free.clipped ||
            (free.released_protection_anchors & endpoint) != 0 ||
            (protected_left ? free.start_join_owner : free.end_join_owner) != invalid_index)
            return false;
        WorkingSegment restored = free;
        const auto &desired = *input.unanchored_desired;
        const Point independent = protected_left ? desired.shifted_a : desired.shifted_b;
        const Point protected_endpoint = protected_left ? left.end : right.start;
        if (independent == protected_endpoint ||
            independent == (protected_left ? free.start : free.end))
            return false;
        if (protected_left)
            restored.start = independent;
        else
            restored.end = independent;
        restored.width_mm = desired.width_mm;
        restored.geometry_changed = restored.rolled_back = true;
        restored.released_protection_anchors |= endpoint;
        if (!forward(restored) || !length_safe(restored))
            return false;
        working[free_index] = restored;
        working[right_index].starts_new_chain = true;
        ++result.locally_restored_junctions;
        // The next validation round checks this gap's finite extrusion legs
        // against the entire path, including any nonadjacent intersections.
        return true;
    };
    for (size_t round = 0; round < 128; ++round) {
        if (cancel)
            cancel();
        if (working.empty() || working.size() > 2 * max_segments)
            return fail("geometry_segment_budget");
        for (size_t i = 1; i < working.size(); ++i)
            if (working[i - 1].end == working[i].start)
                working[i].starts_new_chain = false;
        GeometryIssue issue;
        for (size_t i = 0; i < working.size(); ++i) {
            if (!checkpoint())
                return fail("validation_work_budget", working[i].source);
            const auto &segment = working[i];
            const auto &source = spans[segment.source];
            const Point protected_start = source.protection_prepared || segment.source == 0 ?
                source.shifted_a : spans[segment.source - 1].shifted_b;
            if (source.protected_segment && (segment.start != protected_start ||
                segment.end != source.shifted_b || segment.width_mm != source.width_mm))
                return fail("protected_segment_changed", segment.source);
            if (!length_safe(segment)) {
                issue = {"short_miter_remnant", i, invalid_index, unscale(segment.start)};
                break;
            }
            if (!forward(segment)) {
                issue = {"nonforward_emitted_segment", i, invalid_index, unscale(segment.start)};
                break;
            }
            if (i != 0 && !segment.starts_new_chain) {
                if (working[i - 1].end != segment.start)
                    return fail("unjoined_extrusion_boundary", segment.source);
                if (new_fold(working[i - 1], segment)) {
                    issue = {"folded_source_corner", i - 1, i, unscale(segment.start)};
                    break;
                }
            }
        }
        if (issue.reason) {
            if (issue.second != invalid_index) {
                if (rejoin_owned_junction(issue.first, issue.second, true) || rollback_junction(issue.first, issue.second))
                    continue;
                if (!crop_junction(issue.first, issue.second)) {
                    if (!exhausted && restore_protected_junction(issue.first, issue.second))
                        continue;
                    return fail(exhausted ? "geometry_work_budget" : "local_trim_limit", working[issue.second].source);
                }
                continue;
            }
            const size_t index = issue.first;
            if (protected_segment(working[index]))
                return fail("nonforward_protected_segment", working[index].source);
            const size_t source = working[index].source;
            WorkingSegment desired = working[index];
            if (desired.start_join_owner == invalid_index)
                desired.start = index == 0 ? expected_start : spans[source].shifted_a;
            if (desired.end_join_owner == invalid_index)
                desired.end = index + 1 == working.size() ? expected_end : spans[source].shifted_b;
            desired.geometry_changed = desired.rolled_back = true;
            desired.starts_new_chain = index != 0;
            if (std::strcmp(issue.reason, "short_miter_remnant") != 0 && !working[index].clipped &&
                !working[index].rolled_back && forward(desired) && length_safe(desired) &&
                (working[index].start != desired.start || working[index].end != desired.end)) {
                working[index] = desired;
                if (index + 1 < working.size())
                    working[index + 1].starts_new_chain = true;
            } else {
                const double removed = segment_length(working[index].start, working[index].end);
                if (index == 0 || index + 1 == working.size() || removed > max_local_trim ||
                    cropped_mm + removed > total_crop_budget)
                    return fail(std::strcmp(issue.reason, "short_miter_remnant") == 0 ?
                        "short_miter_remnant" : "nonforward_trim_limit", source);
                working.erase(working.begin() + index);
                working[index].starts_new_chain = true;
                cropped_mm += removed;
                result.trimmed_length_mm += removed;
            }
            continue;
        }

        Lines lines;
        lines.reserve(working.size());
        for (const auto &segment : working)
            lines.emplace_back(segment.start, segment.end);
        AABBTreeLines::LinesDistancer<Line> distancer(lines);
        const bool closed_seam = spans.front().source_a == spans.back().source_b &&
            working.front().source == 0 && working.back().source == count - 1 &&
            working.front().start == working.back().end;
        const auto neighbors = [&](size_t a, size_t b) {
            return (b == a + 1 && !working[b].starts_new_chain && working[a].end == working[b].start) ||
                (closed_seam && a == 0 && b + 1 == working.size());
        };
        size_t overlap_candidates = 0;
        for (size_t i = 0; i < lines.size() && !issue.reason; ++i) {
            if (!checkpoint())
                return fail("validation_work_budget", working[i].source);
            const auto intersections = distancer.intersections_with_line<false>(lines[i]);
            for (const auto &intersection : intersections) {
                if (!checkpoint())
                    return fail("validation_work_budget", working[i].source);
                const size_t other = intersection.second;
                if (other <= i || neighbors(i, other))
                    continue;
                issue = {"emitted_self_intersection", i, other, intersection.first.cast<double>() * SCALING_FACTOR};
                break;
            }
            if (issue.reason)
                break;
            const Vec2d a = lines[i].a.cast<double>(), b = lines[i].b.cast<double>(), ab = b - a;
            const Vec2d midpoint = 0.5 * (a + b);
            const Point center(coord_t(std::llround(midpoint.x())), coord_t(std::llround(midpoint.y())));
            const auto nearby = distancer.all_lines_in_radius(center, 0.5 * ab.norm() + 1.0);
            for (size_t other : nearby) {
                if (!checkpoint() || ++overlap_candidates > lines.size() * 64)
                    return fail("validation_work_budget", working[i].source);
                if (other <= i)
                    continue;
                const Vec2d c = lines[other].a.cast<double>(), d = lines[other].b.cast<double>();
                if (cross(ab, d - c) != 0.0 || cross(ab, c - a) != 0.0)
                    continue;
                const double lo = std::max(0.0, std::min((c - a).dot(ab), (d - a).dot(ab)));
                const double hi = std::min(ab.squaredNorm(), std::max((c - a).dot(ab), (d - a).dot(ab)));
                if (lo > hi || (neighbors(i, other) && hi - lo <= epsilon / SCALING_FACTOR * ab.norm()))
                    continue;
                issue = {"collinear_emitted_overlap", i, other,
                         (a + (0.5 * (lo + hi) / ab.squaredNorm()) * ab) * SCALING_FACTOR};
                break;
            }
        }
        if (issue.reason) {
            if (!crop_intersection(issue.first, issue.second, issue.position) &&
                !crop_intersection(issue.second, issue.first, issue.position))
                return fail(exhausted ? "geometry_work_budget" : issue.reason, working[issue.first].source);
            continue;
        }

        if (working.front().start != expected_start || working.back().end != expected_end)
            return fail("path_endpoints_changed");
        result.segments.reserve(working.size());
        std::vector<char> retained(count, 0);
        for (size_t i = 0; i < working.size(); ++i) {
            if (!checkpoint())
                return fail("geometry_work_budget", working[i].source);
            const auto &segment = working[i];
            const bool starts_new_chain = i != 0 && segment.starts_new_chain;
            result.segments.push_back({segment.start, segment.end, segment.width_mm,
                                       segment.source, starts_new_chain});
            result.chain_breaks += starts_new_chain;
            retained[segment.source] = 1;
        }
        result.removed_segments = std::count(retained.begin(), retained.end(), char(0));
        if (result.chain_breaks == 0) {
            result.points.reserve(working.size() + 1);
            result.widths_mm.reserve(working.size());
            result.source_segment_indices.reserve(working.size());
            result.points.push_back(working.front().start);
            for (const auto &segment : working) {
                result.points.push_back(segment.end);
                result.widths_mm.push_back(segment.width_mm);
                result.source_segment_indices.push_back(segment.source);
            }
        }
        result.valid = true;
        return result;
    }
    return fail("geometry_repair_round_budget");
}

} // namespace Slic3r