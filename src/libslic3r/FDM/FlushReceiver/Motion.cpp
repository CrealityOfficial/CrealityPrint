#include "Motion.hpp"
#include "../../ExtrusionEntityCollection.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Slic3r::FlushReceiver {
namespace {
constexpr double sampling_error_mm = .001;
constexpr double boundary_epsilon_mm = 1e-10;
constexpr std::size_t max_sample_points = 1000000;

double invalid() { return std::numeric_limits<double>::quiet_NaN(); }
bool positive(double value) { return std::isfinite(value) && value > 0.; }
double distance(const Point& a, const Point& b) { return (a.cast<double>() - b.cast<double>()).norm(); }
bool safe_point(const Point& point)
{
    const double limit = double(std::numeric_limits<coord_t>::max()) / 4.;
    return std::abs(double(point.x())) < limit && std::abs(double(point.y())) < limit;
}
double sweep(const ArcSegment& arc)
{
    const double first = std::atan2(double(arc.start_point.y()) - arc.center.y(), double(arc.start_point.x()) - arc.center.x());
    const double last = std::atan2(double(arc.end_point.y()) - arc.center.y(), double(arc.end_point.x()) - arc.center.x());
    double angle = last - first;
    if (arc.direction == ArcDirection::Arc_Dir_CCW && angle < 0.) angle += 2. * M_PI;
    if (arc.direction == ArcDirection::Arc_Dir_CW && angle > 0.) angle -= 2. * M_PI;
    return angle;
}
bool distinct_arc_output_points(const Point& a, const Point& b)
{
    // GCodeWriter serializes XY to .001 mm. Keep one coordinate separated
    // regardless of the instance origin, so a short G2/G3 cannot become a
    // same-endpoint full circle in firmware.
    return (a.cast<double>() - b.cast<double>()).cwiseAbs().maxCoeff() >= scale_(.0011);
}

bool valid_arc(const PathFittingData& fit, const Polyline& path)
{
    const auto& arc = fit.arc_data;
    if (!arc.is_valid() || !safe_point(arc.center) || !positive(arc.radius) || !positive(arc.length) ||
        !std::isfinite(arc.angle_radians) || !std::isfinite(arc.polar_start_theta) || !std::isfinite(arc.polar_end_theta) ||
        arc.start_point != path.points[fit.start_point_index] || arc.end_point != path.points[fit.end_point_index] ||
        !distinct_arc_output_points(arc.start_point, arc.end_point) ||
        arc.direction != (fit.path_type == EMovePathType::Arc_move_ccw ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW))
        return false;
    // Circle fitting rounds its center to integer coordinates. The radius was
    // computed before that rounding, and clipping can round endpoints again.
    const double coordinate_limit = double(std::numeric_limits<coord_t>::max()) / 4.;
    if (arc.radius >= coordinate_limit - std::max(std::abs(double(arc.center.x())), std::abs(double(arc.center.y()))))
        return false;
    const double radius_error = 4. + arc.radius * 1e-10;
    if (std::abs(distance(arc.start_point, arc.center) - arc.radius) > radius_error ||
        std::abs(distance(arc.end_point, arc.center) - arc.radius) > radius_error)
        return false;
    const double angle = sweep(arc);
    const double first = arc.get_polar_radians(arc.start_point);
    const double last = arc.get_polar_radians(arc.end_point);
    return std::abs(angle) > 0. && std::abs(angle) < 2. * M_PI &&
        std::abs(angle - arc.angle_radians) <= 1e-10 &&
        std::abs(first - arc.polar_start_theta) <= 1e-10 && std::abs(last - arc.polar_end_theta) <= 1e-10 &&
        std::abs(arc.length - std::abs(angle) * arc.radius) <= std::max(1e-5, arc.length * 1e-10);
}

// The visitor sees each actual G1/G2/G3 primitive, including zero-length G1
// duplicates. A nonempty fitting list must cover the complete mirror once.
template<class Visitor> bool visit(const Polyline& path, Visitor&& visitor)
{
    if (path.size() < 2 || !std::all_of(path.points.begin(), path.points.end(), safe_point)) return false;
    const auto lines = [&](std::size_t first, std::size_t last) {
        for (std::size_t i = first + 1; i <= last; ++i)
            if (!visitor(path.points[i - 1], path.points[i], nullptr, distance(path.points[i - 1], path.points[i]) * SCALING_FACTOR))
                return false;
        return true;
    };
    if (path.fitting_result.empty()) return lines(0, path.size() - 1);
    std::size_t end = 0;
    for (const auto& fit : path.fitting_result) {
        if (fit.start_point_index != end || fit.end_point_index < end || fit.end_point_index >= path.size()) return false;
        if (fit.path_type == EMovePathType::Linear_move) {
            if (!lines(end, fit.end_point_index)) return false;
        } else if (fit.path_type == EMovePathType::Arc_move_cw || fit.path_type == EMovePathType::Arc_move_ccw) {
            if (fit.start_point_index == fit.end_point_index || !valid_arc(fit, path) ||
                !visitor(fit.arc_data.start_point, fit.arc_data.end_point, &fit.arc_data, fit.arc_data.length * SCALING_FACTOR))
                return false;
        } else return false;
        end = fit.end_point_index;
    }
    return end == path.size() - 1;
}

Point point_at(const Point& first, const Point& last, const ArcSegment* arc, double fraction)
{
    if (fraction <= 0.) return first;
    if (fraction >= 1.) return last;
    const Vec2d point = arc ? Vec2d(double(arc->center.x()) + arc->radius * std::cos(arc->polar_start_theta + sweep(*arc) * fraction),
                                  double(arc->center.y()) + arc->radius * std::sin(arc->polar_start_theta + sweep(*arc) * fraction)) :
        Vec2d(first.cast<double>() + fraction * (last.cast<double>() - first.cast<double>()));
    return Point(coord_t(std::llround(point.x())), coord_t(std::llround(point.y())));
}

bool append_arc_samples(const ArcSegment& arc, Points& points)
{
    const double error = scale_(sampling_error_mm);
    const double step = 2. * std::acos(std::clamp(1. - error / arc.radius, -1., 1.));
    if (!positive(step)) return false;
    const double count = std::ceil(std::abs(sweep(arc)) / step);
    if (!std::isfinite(count) || count > double(max_sample_points - std::min(points.size(), max_sample_points))) return false;
    const std::size_t segments = std::max<std::size_t>(1, std::size_t(count));
    for (std::size_t i = 1; i <= segments; ++i) {
        const Point point = point_at(arc.start_point, arc.end_point, &arc, double(i) / segments);
        if (points.empty() || points.back() != point) points.push_back(point);
    }
    return true;
}

double volume(const ExtrusionEntity& entity, unsigned depth, bool rounding_loss = false)
{
    if (depth > 128) return invalid();
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        if (path->path3() || dynamic_cast<const ExtrusionPathSloped*>(path) || path->is_force_no_extrusion() ||
            path->zaa_path_policy() != ZaaPathPolicy::Conventional || !positive(path->mm3_per_mm)) return invalid();
        const double length = receiver_motion_length(path->polyline);
        if (!positive(length)) return invalid();
        if (!rounding_loss) return path->mm3_per_mm * length;
        double short_length = 0.;
        visit(path->polyline, [&](const Point& a, const Point& b, const ArcSegment* arc, double length) {
            if (!arc && !distinct_arc_output_points(a, b)) short_length += length;
            return true;
        });
        return path->mm3_per_mm * short_length;
    }
    double sum = 0.;
    const auto add = [&](const ExtrusionEntity& child) { const double v = volume(child, depth + 1, rounding_loss); sum += v; return std::isfinite(v) && (rounding_loss ? v >= 0. : v > 0.) && std::isfinite(sum); };
    if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        for (const auto& path : multi->paths) if (!add(path)) return invalid();
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        for (const auto& path : loop->paths) if (!add(path)) return invalid();
    } else if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const auto* child : collection->entities) if (!child || !add(*child)) return invalid();
    } else return invalid();
    return (rounding_loss ? sum >= 0. : positive(sum)) ? sum : invalid();
}
} // namespace

bool receiver_motion_has_arcs(const Polyline& path)
{
    return std::any_of(path.fitting_result.begin(), path.fitting_result.end(), [](const auto& fit) {
        return fit.path_type == EMovePathType::Arc_move_cw || fit.path_type == EMovePathType::Arc_move_ccw;
    });
}

double receiver_motion_length(const Polyline& path)
{
    double sum = 0.;
    const bool valid = visit(path, [&](const Point&, const Point&, const ArcSegment*, double length) {
        sum += length; return std::isfinite(sum);
    });
    return valid && positive(sum) ? sum : invalid();
}

double receiver_motion_volume(const ExtrusionEntity& entity) { return volume(entity, 0); }
double receiver_motion_rounding_loss(const ExtrusionEntity& entity) { return volume(entity, 0, true); }

std::size_t receiver_motion_point_count(const Polyline& path)
{
    std::size_t count = 1;
    const bool valid = visit(path, [&](const Point&, const Point&, const ArcSegment*, double) {
        if (count == std::numeric_limits<std::size_t>::max()) return false;
        ++count; return true;
    });
    return valid ? count : 0;
}

bool receiver_motion_point_at(const Polyline& path, double distance_mm, Point& point)
{
    const double length = receiver_motion_length(path);
    if (!positive(length) || !std::isfinite(distance_mm) || distance_mm < 0. || distance_mm > length) return false;
    double position = 0.;
    bool found = false;
    visit(path, [&](const Point& a, const Point& b, const ArcSegment* arc, double segment) {
        if (!found && segment > 0. && distance_mm <= position + segment) {
            point = point_at(a, b, arc, std::clamp((distance_mm - position) / segment, 0., 1.));
            found = true;
        }
        position += segment; return true;
    });
    return found;
}

bool receiver_motion_slice(const Polyline& source, double begin_mm, double end_mm, Polyline& output)
{
    const double length = receiver_motion_length(source);
    if (!positive(length) || !std::isfinite(begin_mm) || !std::isfinite(end_mm) ||
        begin_mm < 0. || end_mm <= begin_mm || end_mm > length + 1e-8) return false;
    if (begin_mm == 0. && end_mm >= length) { output = source; return true; }
    Polyline result;
    double position = 0.;
    const bool valid = visit(source, [&](const Point& first, const Point& last, const ArcSegment* arc, double segment_length) {
        const double begin = std::max(begin_mm, position), end = std::min(end_mm, position + segment_length);
        // Volume / flow and accumulated segment lengths can straddle a native
        // join by a few ULPs. Keep its stored endpoints instead of projecting
        // them back to the circle (whose center was integer-rounded).
        const double from = begin <= position + boundary_epsilon_mm ? 0. :
            std::clamp((begin - position) / segment_length, 0., 1.);
        const double to = end >= position + segment_length - boundary_epsilon_mm ? 1. :
            std::clamp((end - position) / segment_length, 0., 1.);
        position += segment_length;
        if (end <= begin + boundary_epsilon_mm) return true;
        const Point a = point_at(first, last, arc, from), b = point_at(first, last, arc, to);
        if (a == b) return true; // Skip sub-grid residue; an entirely empty cut still fails below.
        if (result.points.empty()) result.points.push_back(a);
        if (result.points.back() != a) return false;
        const auto start = result.points.size() - 1;
        if (arc) {
            const auto append = [&](const auto& self, const ArcSegment& part, unsigned depth) -> bool {
                if (!part.is_valid() || depth > 1) return false;
                const auto index = result.points.size() - 1;
                if (!distinct_arc_output_points(part.start_point, part.end_point)) {
                    if (std::abs(sweep(part)) <= M_PI) {
                        // A sub-output-resolution minor arc uses G1. Its chord
                        // is remeasured and excluded from cleaning credit by the
                        // XY rounding-loss bound; never emit a spurious circle.
                        result.points.push_back(part.end_point);
                        result.fitting_result.push_back({index, result.points.size() - 1, EMovePathType::Linear_move, {}});
                        return true;
                    }
                    // A nearly complete circle needs two real arcs, never a
                    // chord shortcut or a serialized same-endpoint command.
                    const Point mid = point_at(part.start_point, part.end_point, &part, .5);
                    if (mid == part.start_point || mid == part.end_point) return false;
                    return self(self, ArcSegment(part.center, part.radius, part.start_point, mid, part.direction), depth + 1) &&
                        self(self, ArcSegment(part.center, part.radius, mid, part.end_point, part.direction), depth + 1);
                }
                if (!append_arc_samples(part, result.points)) return false;
                result.fitting_result.push_back({index, result.points.size() - 1,
                    part.direction == ArcDirection::Arc_Dir_CCW ? EMovePathType::Arc_move_ccw : EMovePathType::Arc_move_cw, part});
                return true;
            };
            if (!append(append, ArcSegment(arc->center, arc->radius, a, b, arc->direction), 0)) return false;
        } else {
            result.points.push_back(b);
            result.fitting_result.push_back({start, result.points.size() - 1, EMovePathType::Linear_move, {}});
        }
        return true;
    });
    if (!valid || !positive(receiver_motion_length(result))) return false;
    if (source.fitting_result.empty()) result.fitting_result.clear();
    output = std::move(result);
    return true;
}

bool receiver_motion_sample(const Polyline& source, Polyline& output, double& error_scaled)
{
    Polyline result;
    double error = 0.;
    const bool valid = visit(source, [&](const Point& first, const Point& last, const ArcSegment* arc, double) {
        if (result.empty()) result.points.push_back(first);
        if (arc) {
            error = scale_(sampling_error_mm) + 6.;
            return append_arc_samples(*arc, result.points);
        }
        result.points.push_back(last);
        return true;
    });
    if (!valid || !result.is_valid()) return false;
    output = std::move(result); error_scaled = error;
    return true;
}

Polygons receiver_motion_footprint(const ExtrusionPath& path, double radius_scaled, MotionFootprintBound bound, ClipperLib::EndType ends)
{
    Polyline sampled;
    double error = 0.;
    if (!positive(radius_scaled) || !receiver_motion_sample(path.polyline, sampled, error)) return {};
    if (error == 0.) return offset(sampled, float(radius_scaled), DefaultLineJoinType, DefaultLineMiterLimit, ends);
    // Offset the complete band as well as the centerline: this preserves holes
    // and shrinks open caps when proving lower supply. Round-join polygonal
    // approximation is covered by the explicit arc tolerance and integer margin.
    const double arc_tolerance = 1.;
    const auto band = offset(sampled, float(radius_scaled), ClipperLib::jtRound, arc_tolerance, ends);
    double cap_error = 0.;
    if (ends == ClipperLib::etOpenButt || ends == ClipperLib::etOpenSquare) {
        // Chord tangents rotate open caps. Centerline sagitta alone cannot
        // bound their corners, especially for a wide bead on a tight arc.
        visit(path.polyline, [&](const Point&, const Point&, const ArcSegment* arc, double) {
            if (arc) {
                const double step = 2. * std::acos(std::clamp(1. - scale_(sampling_error_mm) / arc->radius, -1., 1.));
                const double segments = std::max(1., std::ceil(std::abs(sweep(*arc)) / step));
                cap_error = std::max(cap_error, radius_scaled * std::abs(sweep(*arc)) / segments);
            }
            return true;
        });
    }
    const double margin = error + cap_error + 2. * arc_tolerance + 4.;
    return offset(band, float(bound == MotionFootprintBound::Outer ? margin : -margin), ClipperLib::jtRound, arc_tolerance);
}

bool receiver_motion_footprint(const ExtrusionEntity& entity, Polygons& output)
{
    Polygons result;
    const auto append = [&](const auto& self, const ExtrusionEntity& root, unsigned depth) -> bool {
        if (depth > 128) return false;
        if (const auto* path = dynamic_cast<const ExtrusionPath*>(&root)) {
            if (!positive(receiver_motion_volume(*path)) || !positive(path->width)) return false;
            const bool closed_arc = receiver_motion_has_arcs(path->polyline) && path->first_point() == path->last_point();
            auto band = receiver_motion_footprint(*path, scale_(double(path->width) * .5), MotionFootprintBound::Outer,
                closed_arc ? ClipperLib::etClosedLine : DefaultEndType);
            if (band.empty()) return false;
            result.insert(result.end(), band.begin(), band.end());
        } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&root)) {
            for (const auto& path : loop->paths) if (!self(self, path, depth + 1)) return false;
        } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&root)) {
            for (const auto& path : multi->paths) if (!self(self, path, depth + 1)) return false;
        } else if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&root)) {
            for (const auto* child : collection->entities) if (!child || !self(self, *child, depth + 1)) return false;
        } else return false;
        return true;
    };
    if (!append(append, entity, 0) || result.empty()) return false;
    output.insert(output.end(), result.begin(), result.end());
    return true;
}

bool receiver_motion_rotate_loop(ExtrusionLoop& loop, const Point& nearest)
{
    if (loop.paths.empty()) return false;
    double best = std::numeric_limits<double>::infinity(), cut = 0.;
    std::size_t chosen = 0;
    for (std::size_t i = 0; i < loop.paths.size(); ++i) {
        double position = 0.;
        const bool valid = visit(loop.paths[i].polyline, [&](const Point& first, const Point& last, const ArcSegment* arc, double length) {
            const auto consider = [&](double t) {
                const Point point = point_at(first, last, arc, t);
                // Prefer a native boundary over introducing a seam piece that
                // could disappear after XYZ serialization. Endpoints themselves
                // remain candidates, so snapping never prevents loop rotation.
                if (t > 0. && t < 1. &&
                    (!distinct_arc_output_points(first, point) || !distinct_arc_output_points(point, last))) return;
                const double d = distance(point, nearest);
                if (d < best) { best = d; chosen = i; cut = position + t * length; }
            };
            consider(0.); consider(1.);
            if (arc) {
                double angle = std::atan2(double(nearest.y()) - arc->center.y(), double(nearest.x()) - arc->center.x()) - arc->polar_start_theta;
                if (arc->direction == ArcDirection::Arc_Dir_CCW) { while (angle < 0.) angle += 2. * M_PI; }
                else { while (angle > 0.) angle -= 2. * M_PI; }
                const double t = angle / sweep(*arc);
                if (t > 0. && t < 1.) consider(t);
            } else if (length > 0.) {
                const Vec2d vector = last.cast<double>() - first.cast<double>();
                consider(std::clamp((nearest.cast<double>() - first.cast<double>()).dot(vector) / vector.squaredNorm(), 0., 1.));
            }
            position += length; return true;
        });
        if (!valid) return false;
    }
    const auto& source = loop.paths[chosen];
    const double length = receiver_motion_length(source.polyline);
    ExtrusionPaths rotated;
    const auto part = [&](double begin, double end) {
        if (end <= begin + boundary_epsilon_mm) return true;
        ExtrusionPath path = source;
        if (!receiver_motion_slice(source.polyline, begin, end, path.polyline)) return false;
        rotated.push_back(std::move(path)); return true;
    };
    if (!part(cut, length)) return false;
    for (std::size_t i = chosen + 1; i < loop.paths.size(); ++i) rotated.push_back(loop.paths[i]);
    for (std::size_t i = 0; i < chosen; ++i) rotated.push_back(loop.paths[i]);
    if (!part(0., cut)) return false;
    loop.paths = std::move(rotated);
    return true;
}

bool receiver_motion_clip_end(const ExtrusionPaths& source, double clip_mm, ExtrusionPaths& output)
{
    if (!std::isfinite(clip_mm) || clip_mm < 0.) return false;
    auto result = source;
    while (clip_mm > 0. && !result.empty()) {
        auto& last = result.back();
        const double length = receiver_motion_length(last.polyline);
        if (!positive(length)) return false;
        if (length <= clip_mm) { result.pop_back(); clip_mm -= length; }
        else {
            Polyline clipped;
            if (!receiver_motion_slice(last.polyline, 0., length - clip_mm, clipped)) return false;
            last.polyline = std::move(clipped); break;
        }
    }
    output = std::move(result);
    return true;
}
} // namespace Slic3r::FlushReceiver
