#include "WipeTowerCreality.hpp"
#include "WipeTowerBrim.hpp"
#include "WipeTowerStart.hpp"
#include "WipeTowerCornerRibs.hpp"
#include "WipeTowerCone.hpp"
#include "WipeTowerWallIntervals.hpp"
#include "WipeTowerWidth.hpp"
#include "WipeTowerSparseGrid.hpp"

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Fill/FillRectilinear.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/I18N.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>

#include <array>


namespace Slic3r
{

static const int    arc_fit_size                 = 20;
static const double WIPE_TOWER_RESOLUTION = 0.1;
static const double WT_SIMPLIFY_TOLERANCE_SCALED = 0.001 / SCALING_FACTOR;
#define SCALED_WIPE_TOWER_RESOLUTION (WIPE_TOWER_RESOLUTION / SCALING_FACTOR)
enum class LimitFlow { None, LimitPrintFlow, LimitRammingFlow };
static bool     flat_ironing    = false; // Whether to enable flat ironing for the wipe tower
static float    flat_iron_area  = 4.f;
constexpr float flat_iron_speed = 10.f * 60.f;

inline float align_round(float value, float base) { return std::round(value / base) * base; }

inline float align_ceil(float value, float base) { return std::ceil(value / base) * base; }

inline float align_floor(float value, float base) { return std::floor((value) / base) * base; }

float WipeTowerCreality::sparse_grid_spacing() const
{
    float next_layer_height = m_layer_height;
    if (m_layer_info != m_plan.end() && m_layer_info + 1 != m_plan.end())
        next_layer_height = (m_layer_info + 1)->height;
    return wipe_tower_sparse_grid_spacing(m_bridging, m_layer_height, next_layer_height);
}

static WipeTower::box_coordinates expand_wipe_box(const WipeTower::box_coordinates& box, float x_outset, float y_bottom_outset, float y_top_outset)
{
    const float width  = box.rd.x() - box.ld.x();
    const float height = box.lu.y() - box.ld.y();
    if (width <= 0.f || height <= 0.f)
        return box;

    const float left_right = std::max(0.f, x_outset);
    const float bottom     = std::max(0.f, y_bottom_outset);
    const float top        = std::max(0.f, y_top_outset);
    return WipeTower::box_coordinates(box.ld - Vec2f(left_right, bottom),
                                      width + 2.f * left_right,
                                      height + bottom + top);
}

static WipeTower::box_coordinates expand_wipe_box(const WipeTower::box_coordinates& box, float outset)
{
    return expand_wipe_box(box, outset, outset, outset);
}

static WipeTower::box_coordinates expand_wipe_block_box(const WipeTower::box_coordinates& box, float outset)
{
    return expand_wipe_box(box, outset, 0.f, 0.f);
}

static WipeTower::box_coordinates shrink_wipe_box(const WipeTower::box_coordinates& box, float inset)
{
    const float width  = box.rd.x() - box.ld.x();
    const float height = box.lu.y() - box.ld.y();
    const float offset = std::max(0.f, inset);
    if (width <= 2.f * offset || height <= 2.f * offset)
        return box;

    return WipeTower::box_coordinates(box.ld + Vec2f(offset, offset),
                                      width - 2.f * offset,
                                      height - 2.f * offset);
}

static float wipe_block_wall_side_depth(bool first_layer, float perimeter_width, float extra_flow)
{
    return (first_layer ? 1.f : extra_flow) * perimeter_width;
}


static Vec2f closest_point_on_segment(const Vec2f& point, const Vec2f& a, const Vec2f& b)
{
    const Vec2f ab = b - a;
    const float len2 = ab.squaredNorm();
    if (len2 <= 1e-6f)
        return a;
    const float t = std::max(0.f, std::min(1.f, (point - a).dot(ab) / len2));
    return a + t * ab;
}

struct WipeWallEntry
{
    Vec2f approach;
    Vec2f entry;
    bool  valid{false};
};

static Vec2f closest_point_on_box(const WipeTower::box_coordinates& box, const Vec2f& point, float* distance_out = nullptr)
{
    const Vec2f corners[4] = { box.ld, box.rd, box.ru, box.lu };
    Vec2f best = corners[0];
    float best_distance = std::numeric_limits<float>::max();

    for (int i = 0; i < 4; ++i) {
        const Vec2f candidate = closest_point_on_segment(point, corners[i], corners[(i + 1) & 3]);
        const float distance = (candidate - point).squaredNorm();
        if (distance < best_distance) {
            best_distance = distance;
            best = candidate;
        }
    }

    if (distance_out != nullptr)
        *distance_out = best_distance;
    return best;
}

static WipeWallEntry wipe_wall_entry_from_gap_points(const WipeTower::box_coordinates& entry_box,
                                                     const std::vector<Vec2f>& gap_points)
{
    WipeWallEntry best;
    best.entry = entry_box.ld;
    best.approach = entry_box.ld;
    float best_distance = std::numeric_limits<float>::max();

    for (const Vec2f& gap : gap_points) {
        const Vec2f entry = closest_point_on_box(entry_box, gap);
        const float distance = (entry - gap).squaredNorm();
        if (distance < best_distance) {
            best_distance = distance;
            best.entry = entry;
            best.approach = gap;
            best.valid = true;
        }
    }

    return best;
}

static WipeTower::box_coordinates actual_serpentine_wipe_box(const WipeTower::box_coordinates& box, float line_width)
{
    const float width = box.rd.x() - box.ld.x();
    const float height = box.lu.y() - box.ld.y();
    if (width <= 0.f || height <= 0.f || line_width <= 0.f)
        return box;

    const int intervals = std::max(0, int(std::floor(std::max(0.f, height - 1e-3f) / line_width)));
    const float used_height = std::max(1e-3f, intervals * line_width);
    return WipeTower::box_coordinates(box.ld, width, used_height);
}

static Polygon generate_rectangle_polygon(const Vec2f& wt_box_min, const Vec2f& wt_box_max)
{
    Polygon res;
    res.points.push_back(scaled(wt_box_min));
    res.points.push_back(scaled(Vec2f{wt_box_max.x(), wt_box_min.y()}));
    res.points.push_back(scaled(wt_box_max));
    res.points.push_back(scaled(Vec2f{wt_box_min.x(), wt_box_max.y()}));
    return res;
}

static std::pair<float, float> wipe_tower_layer_bounds(const std::vector<WipeTower::WipeTowerBlock>& blocks,
                                                       size_t layer_id,
                                                       float perimeter_width,
                                                       float fallback_depth)
{
    float min_depth = std::numeric_limits<float>::max();
    float max_depth = std::numeric_limits<float>::lowest();
    for (const WipeTower::WipeTowerBlock& block : blocks) {
        if (layer_id >= block.layer_depths.size() || block.layer_depths[layer_id] <= 1e-3f)
            continue;

        min_depth = std::min(min_depth, block.start_depth - perimeter_width);
        max_depth = std::max(max_depth, block.start_depth + block.layer_depths[layer_id]);
    }

    if (min_depth > max_depth)
        return {0.f, fallback_depth};
    return {min_depth, max_depth};
}

static Polygon generate_corner_rib_rectangle_polygon(const Vec2f& rib_box_min, const Vec2f& rib_box_max, const Vec2f& side_box_min, const Vec2f& side_box_max, const Vec2f& wt_box_min, const Vec2f& wt_box_max, float rib_inset, float rib_outset)
{
    const float x0 = wt_box_min.x();
    const float y0 = wt_box_min.y();
    const float x1 = wt_box_max.x();
    const float y1 = wt_box_max.y();
    const float side_y0 = std::min(side_box_min.y(), y0);
    const float side_y1 = std::max(side_box_max.y(), y1);
    const float width = x1 - x0;
    const float depth = side_y1 - side_y0;
    const float max_rib_inset = std::max(0.f, std::min(0.25f * width, 0.5f * depth) - 1e-3f);
    const float in = std::min(std::max(0.f, rib_inset), max_rib_inset);
    const float out = std::max(0.f, rib_outset);
    if (in <= 1e-3f || out <= 1e-3f)
        return generate_rectangle_polygon(wt_box_min, wt_box_max);

    const float outer_y0 = std::min(rib_box_min.y(), y0);
    const float outer_y1 = std::max(rib_box_max.y(), y1);
    const float y0o = outer_y0 - out;
    const float y1o = outer_y1 + out;
    const float inner_y0 = side_y0 + in;
    const float inner_y1 = std::max(inner_y0, side_y1 - in);

    const Vec2f points[] = {
        {x0 - out, y0o},       {x0 + in, y0o},       {x0 + in, y0},
        {x1 - in, y0},         {x1 - in, y0o},       {x1 + out, y0o},
        {x1 + out, inner_y0},  {x1, inner_y0},       {x1, inner_y1},
        {x1 + out, inner_y1},  {x1 + out, y1o},      {x1 - in, y1o},
        {x1 - in, y1},         {x0 + in, y1},        {x0 + in, y1o},
        {x0 - out, y1o},       {x0 - out, inner_y1}, {x0, inner_y1},
        {x0, inner_y0},        {x0 - out, inner_y0},
    };

    Polygon res;
    res.points.reserve(sizeof(points) / sizeof(points[0]));
    for (const Vec2f& point : points)
        res.points.push_back(scaled(point));
    return res;
}

namespace {

struct ClosedCRoot {
    Vec2d vertex;
    Vec2d wall_direction;
    Vec2d tip_tangent;
    double retreat;
    ArcSegment arc;

    Vec2d wall_tangent() const { return vertex + retreat * wall_direction; }
};

struct ClosedCCorner {
    std::array<ClosedCRoot, 2> roots; // Incoming and outgoing wall, in traversal order.
    Vec2d diagonal;
    Vec2d tip_center;
    double tip_radius;
};

constexpr double c_diagonal_component = 0.7071067811865475244;
constexpr double c_root_retreat_factor = 0.4142135623730950488; // tan(22.5 degrees)
constexpr double c_root_radius_target = 3.2;
// At the default G-code path resolution the straight connectors survive XY/E rounding.
constexpr double c_straight_reserve = 0.01;

bool limit_c_root(ClosedCRoot& root, const Vec2d& diagonal)
{
    const double shoulder_length = (root.vertex - root.tip_tangent).dot(diagonal);
    root.retreat = std::min(c_root_radius_target * c_root_retreat_factor, shoulder_length - c_straight_reserve);
    return root.retreat > 0.;
}

bool limit_c_wall_roots(ClosedCRoot& first, ClosedCRoot& last)
{
    const double available = (last.vertex - first.vertex).dot(first.wall_direction) - c_straight_reserve;
    if (available <= 0.)
        return false;
    const double factor = std::min(1., available / (first.retreat + last.retreat));
    first.retreat *= factor;
    last.retreat *= factor;
    return true;
}

void append_c_move(Polyline& path, const Point& end, PathFittingData move)
{
    move.start_point_index = path.points.size() - 1;
    move.end_point_index = path.points.size();
    path.points.push_back(end);
    path.fitting_result.push_back(std::move(move));
}

void append_c_line(Polyline& path, const Vec2d& end)
{
    const Point point = Point::new_scale(end);
    if (point != path.points.back())
        append_c_move(path, point, {0, 0, EMovePathType::Linear_move, {}});
}

ArcSegment make_c_arc(const Point& start, const Vec2d& end, const Vec2d& center, double radius, bool ccw, double epsilon)
{
    // A chord shorter than the XY output grid diagonal can round to the same endpoint.
    if ((end - unscale(start)).norm() <= std::sqrt(2.) * epsilon)
        return {};
    return {Point::new_scale(center), scale_(radius), start, Point::new_scale(end),
            ccw ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW};
}

void append_c_arc(Polyline& path, ArcSegment arc)
{
    const Point end = arc.end_point;
    const EMovePathType type = arc.direction == ArcDirection::Arc_Dir_CCW ?
        EMovePathType::Arc_move_ccw : EMovePathType::Arc_move_cw;
    append_c_move(path, end, {0, 0, type, std::move(arc)});
}

bool append_c_arc(Polyline& path, const Vec2d& end, const Vec2d& center, double radius, bool ccw, double epsilon)
{
    ArcSegment arc = make_c_arc(path.points.back(), end, center, radius, ccw, epsilon);
    if (!arc.is_valid())
        return false;
    append_c_arc(path, std::move(arc));
    return true;
}

ArcSegment make_c_root_arc(const ClosedCRoot& root, const Vec2d& diagonal, bool from_wall, double epsilon)
{
    const double radius = root.retreat / c_root_retreat_factor;
    const Vec2d normal(root.wall_direction.y(), -root.wall_direction.x());
    const Vec2d wall = root.wall_tangent();
    const Vec2d shoulder = root.vertex - root.retreat * diagonal;
    const Vec2d center = wall + (from_wall ? -radius : radius) * normal;
    return make_c_arc(Point::new_scale(from_wall ? wall : shoulder),
                      from_wall ? shoulder : wall, center, radius, false, epsilon);
}

bool prepare_c_wall_roots(ClosedCRoot& first, const Vec2d& first_diagonal,
                          ClosedCRoot& last, const Vec2d& last_diagonal, double epsilon)
{
    if (limit_c_root(first, first_diagonal) && limit_c_root(last, last_diagonal) &&
        limit_c_wall_roots(first, last)) {
        ArcSegment first_arc = make_c_root_arc(first, first_diagonal, false, epsilon);
        ArcSegment last_arc = make_c_root_arc(last, last_diagonal, true, epsilon);
        if (first_arc.is_valid() && last_arc.is_valid()) {
            first.arc = std::move(first_arc);
            last.arc = std::move(last_arc);
            return true;
        }
    }

    // Keep the original shoulder junctions when the pair cannot fit.
    first.retreat = last.retreat = 0.;
    return false;
}

Polyline make_closed_c_wall(const Polygon& base, double epsilon)
{
    constexpr size_t corner_count = 4;
    constexpr size_t vertices_per_corner = 5;
    if (base.size() != corner_count * vertices_per_corner)
        return {};

    std::array<ClosedCCorner, corner_count> corners;
    const int vertex_count = int(base.size());
    for (size_t i = 0; i < corners.size(); ++i) {
        const int tip_index = int(i * vertices_per_corner);
        const auto point = [&](int offset) -> Vec2d {
            return unscale(base.points[(tip_index + offset + vertex_count) % vertex_count]);
        };

        const Vec2d tip = point(0);
        const Vec2d previous_root = point(-2);
        const Vec2d next_root = point(2);
        const Vec2d previous_edge = point(-3) - previous_root;
        const Vec2d next_edge = point(3) - next_root;
        if (previous_edge.norm() <= epsilon || next_edge.norm() <= epsilon)
            return {};

        // Local axes point from the original tip towards the tower interior.
        const Vec2d x_axis = next_edge.normalized();
        const Vec2d y_axis = previous_edge.normalized();
        const Vec2d front = next_root - tip;
        const Vec2d side = previous_root - tip;
        const double front_intercept = front.dot(x_axis) - front.dot(y_axis);
        const double side_intercept = side.dot(x_axis) - side.dot(y_axis);
        const double radius = 0.5 * c_diagonal_component * (front_intercept - side_intercept);
        if (radius <= epsilon)
            return {};

        const double mid_intercept = 0.5 * (front_intercept + side_intercept);
        ClosedCCorner& corner = corners[i];
        corner.tip_radius = radius;
        corner.diagonal = c_diagonal_component * (x_axis + y_axis);
        // Place the shoulder tangencies at the original outer edges for symmetric ribs.
        const double tangent_offset = radius * c_diagonal_component;
        corner.tip_center = tip + (tangent_offset + std::max(mid_intercept, 0.)) * x_axis
                                + (tangent_offset + std::max(-mid_intercept, 0.)) * y_axis;
        const Vec2d normal = c_diagonal_component * (x_axis - y_axis);
        corner.roots = { ClosedCRoot{previous_root, y_axis, corner.tip_center - radius * normal, 0.},
                         ClosedCRoot{next_root, x_axis, corner.tip_center + radius * normal, 0.} };
        for (const ClosedCRoot& root : corner.roots)
            if ((root.vertex - root.tip_tangent).dot(corner.diagonal) < -epsilon)
                return {};
    }

    // Each straight body wall is shared by two root fillets.
    for (size_t i = 0; i < corners.size(); ++i) {
        ClosedCCorner& first = corners[i];
        ClosedCCorner& last = corners[(i + 1) % corners.size()];
        prepare_c_wall_roots(first.roots[1], first.diagonal, last.roots[0], last.diagonal, epsilon);
    }

    Polyline path;
    path.points.push_back(Point::new_scale(corners.front().roots[0].wall_tangent()));
    for (size_t i = 0; i < corners.size(); ++i) {
        const ClosedCCorner& corner = corners[i];
        const auto& [incoming, outgoing] = corner.roots;
        if (incoming.arc.is_valid())
            append_c_arc(path, incoming.arc);
        append_c_line(path, incoming.tip_tangent);
        if (!append_c_arc(path, outgoing.tip_tangent, corner.tip_center, corner.tip_radius, true, epsilon))
            return {};
        if (outgoing.arc.is_valid()) {
            append_c_move(path, outgoing.arc.start_point, {0, 0, EMovePathType::Linear_move, {}});
            append_c_arc(path, outgoing.arc);
        } else {
            append_c_line(path, outgoing.vertex);
        }
        append_c_line(path, corners[(i + 1) % corners.size()].roots[0].wall_tangent());
    }
    return path;
}

Polyline fit_closed_c_front_rear(const Polyline& base, const Polygon& ordinary_wall,
                                 double front_y, double rear_y, size_t layer_id, double epsilon)
{
    Polyline path;
    path.points.reserve(base.points.size());
    path.fitting_result.reserve(base.fitting_result.size());
    path.points.push_back(base.points.front());
    const auto& moves = base.fitting_result;
    const Lines ordinary_edges = ordinary_wall.lines();
    const BoundingBox ordinary_bounds = get_extents(ordinary_wall);
    const coord_t middle_x = ordinary_bounds.min.x() + (ordinary_bounds.max.x() - ordinary_bounds.min.x()) / 2;

    const auto append_line_to = [&](const Point& point) {
        if (point != path.points.back())
            append_c_move(path, point, {0, 0, EMovePathType::Linear_move, {}});
    };
    const auto make_shoulder_corner = [&](const Point& corner, const Vec2d& incoming, const Vec2d& outgoing,
                                          double shoulder_length, coord_t connector_length) -> ArcSegment {
        constexpr double radius = 0.5;
        constexpr double retreat = radius * c_root_retreat_factor;
        const coord_t one_mm = coord_t(std::lround(scale_(1.)));
        if (connector_length <= one_mm || shoulder_length < retreat)
            return {};
        const Vec2d vertex = unscale(corner);
        const Vec2d begin = vertex - retreat * incoming;
        const Vec2d end = vertex + retreat * outgoing;
        const Vec2d center = begin + radius * Vec2d(-incoming.y(), incoming.x());
        return make_c_arc(Point::new_scale(begin), end, center, radius, true, epsilon);
    };
    const auto append_corner = [&](const Point& corner, ArcSegment arc) {
        if (arc.is_valid()) {
            append_line_to(arc.start_point);
            append_c_arc(path, std::move(arc));
        } else {
            append_line_to(corner);
        }
    };

    constexpr double bc_radius = 2.;
    const coord_t min_connector = coord_t(std::lround(scale_(bc_radius + c_straight_reserve)));
    const coord_t min_bc = coord_t(std::lround(scale_(2. * bc_radius + c_straight_reserve)));
    const auto make_wall_corner = [&](const Point& corner, const Vec2d& incoming, const Vec2d& outgoing) {
        const Vec2d vertex = unscale(corner);
        const Vec2d begin = vertex - bc_radius * incoming;
        const Vec2d end = vertex + bc_radius * outgoing;
        return make_c_arc(Point::new_scale(begin), end, begin + bc_radius * outgoing, bc_radius, false, epsilon);
    };

    const auto is_shoulder = [&](const PathFittingData& move) {
        const Point& start = base.points[move.start_point_index];
        const Point& end = base.points[move.end_point_index];
        return move.path_type == EMovePathType::Linear_move && start.x() != end.x() && start.y() != end.y();
    };
    for (size_t i = 0; i < moves.size();) {
        // Look for shoulder, wall, shoulder, with an optional root arc on either side of the wall.
        size_t wall_index = i + 1;
        if (wall_index < moves.size() && moves[wall_index].path_type == EMovePathType::Arc_move_cw)
            ++wall_index;
        size_t last_shoulder_index = wall_index + 1;
        if (last_shoulder_index < moves.size() && moves[last_shoulder_index].path_type == EMovePathType::Arc_move_cw)
            ++last_shoulder_index;
        if (last_shoulder_index < moves.size() && is_shoulder(moves[i]) && is_shoulder(moves[last_shoulder_index])) {
            const PathFittingData& wall = moves[wall_index];
            const Point& start = base.points[wall.start_point_index];
            const Point& end = base.points[wall.end_point_index];
            if (wall.path_type == EMovePathType::Linear_move && start.y() == end.y() && start.x() != end.x()) {
                const bool front = end.x() > start.x();
                const double wall_y = front ? front_y : rear_y;
                const auto straight = std::find_if(ordinary_edges.begin(), ordinary_edges.end(), [&](const Line& edge) {
                    return edge.a.y() == edge.b.y() && edge.a.x() != edge.b.x()
                        && std::abs(unscaled<double>(edge.a.y()) - wall_y) <= epsilon
                        && std::min(edge.a.x(), edge.b.x()) < middle_x
                        && middle_x < std::max(edge.a.x(), edge.b.x());
                });
                const auto fit_error = [&](const char* reason) {
                    return SlicingError(_u8L("The rounded wipe tower wall does not fit on layer ") + std::to_string(layer_id + 1)
                        + (front ? " (front" : " (rear") + " Y " + std::to_string(wall_y) + ", " + reason + ")");
                };
                if (straight == ordinary_edges.end())
                    throw fit_error("missing straight wall");

                const bool forward = (straight->a.x() < straight->b.x()) == front;
                const Point& b = forward ? straight->a : straight->b;
                const Point& c = forward ? straight->b : straight->a;
                const Point& first_endpoint = base.points[moves[i].start_point_index];
                const Point& last_endpoint = base.points[moves[last_shoulder_index].end_point_index];
                const Vec2d first_tip = unscale(first_endpoint);
                const Vec2d last_tip = unscale(last_endpoint);
                const double x_direction = front ? 1. : -1.;
                const coord_t first_dx = b.x() - first_endpoint.x();
                const coord_t last_dx = c.x() - last_endpoint.x();
                if (unscaled<double>(first_dx) * x_direction < -epsilon ||
                    unscaled<double>(last_dx) * x_direction > epsilon)
                    throw fit_error("straight wall connector reaches behind a round tip");

                // The ordinary wall supplies B and C. Its Y-directed connectors meet the
                // 45-degree C shoulders at A and D.
                const Point a(b.x(), first_endpoint.y() + first_dx);
                const Point d(c.x(), last_endpoint.y() - last_dx);
                const Vec2d toward_wall(0., x_direction);
                const Vec2d first_shoulder = c_diagonal_component * Vec2d(x_direction, x_direction);
                const Vec2d last_shoulder = c_diagonal_component * Vec2d(x_direction, -x_direction);
                const coord_t ab_length = front ? b.y() - a.y() : a.y() - b.y();
                const coord_t cd_length = front ? c.y() - d.y() : d.y() - c.y();
                const Vec2d wall_direction(x_direction, 0.);
                const bool no_connectors =
                    std::abs(unscaled<double>(ab_length)) <= epsilon &&
                    std::abs(unscaled<double>(cd_length)) <= epsilon;
                if (no_connectors) {
                    ClosedCRoot first{unscale(b), wall_direction, first_tip, 0.};
                    ClosedCRoot last{unscale(c), -wall_direction, last_tip, 0.};
                    if (prepare_c_wall_roots(first, first_shoulder, last, -last_shoulder, epsilon)) {
                        append_line_to(first.arc.start_point);
                        append_c_arc(path, std::move(first.arc));
                        append_line_to(last.arc.start_point);
                        append_c_arc(path, std::move(last.arc));
                    } else {
                        append_line_to(b);
                        append_line_to(c);
                    }
                    append_line_to(last_endpoint);
                    i = last_shoulder_index + 1;
                    continue;
                }

                ArcSegment a_arc = make_shoulder_corner(a, first_shoulder, toward_wall,
                                                        (unscale(a) - first_tip).dot(first_shoulder), ab_length);
                ArcSegment d_arc = make_shoulder_corner(d, -toward_wall, last_shoulder,
                                                        (last_tip - unscale(d)).dot(last_shoulder), cd_length);
                append_corner(a, std::move(a_arc));

                // Measure the connectors from the actual shoulder tangencies to B and C.
                const coord_t ab_start_y = path.points.back().y();
                const coord_t cd_end_y = d_arc.is_valid() ? d_arc.start_point.y() : d.y();
                const coord_t ab_remaining = front ? b.y() - ab_start_y : ab_start_y - b.y();
                const coord_t cd_remaining = front ? c.y() - cd_end_y : cd_end_y - c.y();
                const coord_t bc_length = front ? c.x() - b.x() : b.x() - c.x();
                bool rounded_bc = false;
                if (ab_remaining >= min_connector && cd_remaining >= min_connector && bc_length >= min_bc) {
                    ArcSegment b_arc = make_wall_corner(b, toward_wall, wall_direction);
                    ArcSegment c_arc = make_wall_corner(c, wall_direction, -toward_wall);
                    if (b_arc.is_valid() && c_arc.is_valid()) {
                        append_corner(b, std::move(b_arc));
                        append_corner(c, std::move(c_arc));
                        rounded_bc = true;
                    }
                }
                if (!rounded_bc) {
                    append_line_to(b);
                    append_line_to(c);
                }

                append_corner(d, std::move(d_arc));
                append_line_to(last_endpoint);
                i = last_shoulder_index + 1;
                continue;
            }
        }
        append_c_move(path, base.points[moves[i].end_point_index], moves[i]);
        ++i;
    }
    return path;
}

Polygon sample_closed_c_wall(const Polyline& path)
{
    Polygon polygon;
    for (const PathFittingData& move : path.fitting_result) {
        polygon.points.push_back(path.points[move.start_point_index]);
        if (move.path_type == EMovePathType::Linear_move)
            continue;
        const ArcSegment& arc = move.arc_data;
        for (int step = 1; step < arc_fit_size; ++step) {
            const double angle = arc.polar_start_theta + arc.angle_radians * step / arc_fit_size;
            polygon.points.push_back(arc.center + Point(arc.radius * std::cos(angle), arc.radius * std::sin(angle)));
        }
    }
    return polygon;
}

Polylines contrust_gap_for_skip_points(const Polyline& contour, const std::vector<Vec2f>& skip_points,
                                       float wt_width, double gap_radius, Polygon& outline,
                                       double corner_margin, double epsilon)
{
    const auto& moves = contour.fitting_result;
    if (skip_points.empty() || moves.empty()) {
        outline = sample_closed_c_wall(contour);
        return {contour};
    }

    std::vector<double> distances{0.};
    distances.reserve(moves.size() + 1);
    for (const auto& move : moves) {
        const double length = move.path_type != EMovePathType::Linear_move ? unscaled<double>(move.arc_data.length)
            : (unscale(contour.points[move.end_point_index]) - unscale(contour.points[move.start_point_index])).norm();
        distances.push_back(distances.back() + length);
    }
    const double perimeter = distances.back();
    const bool is_left = std::abs(skip_points.front().x()) < wt_width / 2.;
    std::vector<double> gap_centers;
    std::vector<std::pair<double, double>> edge_gaps;
    for (const Vec2f& skip_point : skip_points) {
        size_t hit = moves.size();
        double hit_x = 0.;
        double center = 0.;
        for (size_t i = 0; i < moves.size(); ++i) {
            const auto& move = moves[i];
            const auto consider = [&](double x, double fraction) {
                if (hit == moves.size() || (is_left ? x < hit_x : x > hit_x)) {
                    hit = i;
                    hit_x = x;
                    center = distances[i] + fraction * (distances[i + 1] - distances[i]);
                }
            };
            if (move.path_type != EMovePathType::Linear_move) {
                const ArcSegment& arc = move.arc_data;
                const Vec2d origin = unscale(arc.center);
                const double radius = unscaled<double>(arc.radius);
                const double dy = skip_point.y() - origin.y();
                if (std::abs(dy) > radius)
                    continue;
                const double dx = std::sqrt(std::max(0., radius * radius - dy * dy));
                const double sweep = std::abs(arc.angle_radians);
                const double sense = arc.angle_radians > 0. ? 1. : -1.;
                const double angle_epsilon = EPSILON / radius;
                for (const double offset : {-dx, dx}) {
                    double angle = std::remainder(sense * (std::atan2(dy, offset) - arc.polar_start_theta), 2. * PI);
                    if (angle < -angle_epsilon)
                        angle += 2. * PI;
                    if (angle >= -angle_epsilon && angle <= sweep + angle_epsilon)
                        consider(origin.x() + offset, std::clamp(angle / sweep, 0., 1.));
                }
            } else {
                const Vec2d start = unscale(contour.points[move.start_point_index]);
                const Vec2d end = unscale(contour.points[move.end_point_index]);
                const double dy = end.y() - start.y();
                if (std::abs(dy) < EPSILON)
                    continue;
                const double t = (skip_point.y() - start.y()) / dy;
                if (t >= -EPSILON && t <= 1. + EPSILON)
                    consider(start.x() + std::clamp(t, 0., 1.) * (end.x() - start.x()), std::clamp(t, 0., 1.));
            }
        }
        if (hit == moves.size())
            throw SlicingError(_u8L("Unable to find a wipe tower opening on the rounded outer wall."));
        const auto& move = moves[hit];
        if (move.path_type == EMovePathType::Linear_move && contour.points[move.start_point_index].x() == contour.points[move.end_point_index].x()) {
            if (const auto gap = fit_wipe_tower_gap_on_edge(center, gap_radius, distances[hit], distances[hit + 1],
                                                           corner_margin, corner_margin)) {
                edge_gaps.push_back(*gap);
                continue;
            }
        }
        gap_centers.push_back(center);
    }

    auto gaps = merge_wipe_tower_wall_gaps(perimeter, gap_centers, gap_radius);
    gaps.insert(gaps.end(), edge_gaps.begin(), edge_gaps.end());
    gaps = merge_wipe_tower_wall_intervals(std::move(gaps));
    const auto point_on_move = [&](size_t i, double distance) -> Point {
        const auto& move = moves[i];
        const Point& start = contour.points[move.start_point_index];
        const Point& end = contour.points[move.end_point_index];
        if (distance <= distances[i])
            return start;
        if (distance >= distances[i + 1])
            return end;
        const double fraction = (distance - distances[i]) / (distances[i + 1] - distances[i]);
        if (move.path_type != EMovePathType::Linear_move) {
            const ArcSegment& arc = move.arc_data;
            const double angle = arc.polar_start_theta + fraction * arc.angle_radians;
            return arc.center + Point(arc.radius * std::cos(angle), arc.radius * std::sin(angle));
        }
        const Vec2d origin = unscale(start);
        return Point::new_scale(origin + fraction * (unscale(end) - origin));
    };

    Polylines result;
    const auto append_wall = [&](double begin, double end) {
        Polyline wall;
        for (size_t i = 0; i < moves.size(); ++i) {
            const double from = std::max(begin, distances[i]);
            const double to = std::min(end, distances[i + 1]);
            if (to <= from)
                continue;
            const Point start = point_on_move(i, from);
            const Point finish = point_on_move(i, to);
            if (start == finish)
                continue;
            if (wall.points.empty())
                wall.points.push_back(start);
            const auto& move = moves[i];
            if (from == distances[i] && to == distances[i + 1]) {
                append_c_move(wall, finish, move);
            } else if (move.path_type != EMovePathType::Linear_move) {
                const ArcSegment& original = move.arc_data;
                const Vec2d chord = unscale(finish) - unscale(wall.points.back());
                ArcSegment clipped(original.center, original.radius, wall.points.back(), finish, original.direction);
                if (clipped.is_valid() && chord.squaredNorm() > 2. * epsilon * epsilon)
                    append_c_arc(wall, std::move(clipped));
                else
                    append_c_move(wall, finish, {0, 0, EMovePathType::Linear_move, {}});
            } else {
                append_c_move(wall, finish, {0, 0, EMovePathType::Linear_move, {}});
            }
        }
        if (!wall.fitting_result.empty())
            result.push_back(std::move(wall));
    };
    double begin = 0.;
    for (const auto& gap : gaps) {
        append_wall(begin, gap.first);
        begin = gap.second;
    }
    append_wall(begin, perimeter);

    // Keep a closed outline for brim generation and wipe positioning, including the cut points.
    std::vector<double> samples = distances;
    for (size_t i = 0; i < moves.size(); ++i)
        if (moves[i].path_type != EMovePathType::Linear_move)
            for (int step = 1; step < arc_fit_size; ++step)
                samples.push_back(distances[i] + (distances[i + 1] - distances[i]) * step / arc_fit_size);
    for (const auto& gap : gaps) {
        samples.push_back(gap.first);
        samples.push_back(gap.second);
    }
    std::sort(samples.begin(), samples.end());
    outline.points.clear();
    size_t i = 0;
    for (const double distance : samples) {
        if (distance >= perimeter)
            break;
        while (distance >= distances[i + 1])
            ++i;
        const Point point = point_on_move(i, distance);
        if (outline.points.empty() || outline.points.back() != point)
            outline.points.push_back(point);
    }
    return result;
}

} // namespace

struct Segment
{
    Vec2f      start;
    Vec2f      end;
    bool       is_arc = false;
    ArcSegment arcsegment;
    Segment(const Vec2f& s, const Vec2f& e) : start(s), end(e) {}
    bool is_valid() const { return start.y() < end.y(); }
};

struct RoundedWallStart
{
    Line wall;
    std::optional<Point> midpoint;
};

struct BrimWallStart
{
    static constexpr float wall_y_tolerance = 0.005f;
    float wall_y;
    bool front;
    bool outermost;
    std::optional<Vec2f> wipe_target;
};

struct BrimHorizontalLine
{
    size_t start_index;
    size_t end_index;
};

static std::optional<BrimHorizontalLine> find_brim_horizontal_line(const Points& points, const BrimWallStart& brim, coord_t center_x)
{
    const size_t count = points.size();
    const auto follows_wall = [&brim](const Point& a, const Point& b) {
        return a.y() == b.y() && (brim.front ? a.x() < b.x() : a.x() > b.x());
    };

    std::optional<BrimHorizontalLine> line;
    coord_t longest = 0;
    for (size_t i = 0; i < count; ++i) {
        const Point& start = points[i];
        size_t end = (i + 1) % count;
        if (std::abs(unscaled<double>(start.y()) - brim.wall_y) > BrimWallStart::wall_y_tolerance ||
            !follows_wall(start, points[end]) || follows_wall(points[(i + count - 1) % count], start))
            continue;

        // An offset contour can have several collinear edges along the central wall.
        while (follows_wall(points[end], points[(end + 1) % count]))
            end = (end + 1) % count;

        const coord_t left = std::min(start.x(), points[end].x());
        const coord_t right = std::max(start.x(), points[end].x());
        if (left <= center_x && center_x <= right && right - left > longest) {
            longest = right - left;
            line = BrimHorizontalLine{i, end};
        }
    }
    return line;
}

std::vector<Segment> remove_points_from_segment(const Segment& segment, const std::vector<Vec2f>& skip_points, double range)
{
    std::vector<Segment> result;
    result.push_back(segment);
    float x = segment.start.x();

    for (const Vec2f& point : skip_points) {
        std::vector<Segment> newResult;
        for (const auto& seg : result) {
            if (point.y() + range <= seg.start.y() || point.y() - range >= seg.end.y()) {
                newResult.push_back(seg);
            } else {
                if (point.y() - range > seg.start.y()) {
                    newResult.push_back(Segment(Vec2f(x, seg.start.y()), Vec2f(x, point.y() - range)));
                }
                if (point.y() + range < seg.end.y()) {
                    newResult.push_back(Segment(Vec2f(x, point.y() + range), Vec2f(x, seg.end.y())));
                }
            }
        }

        result = newResult;
    }

    result.erase(std::remove_if(result.begin(), result.end(), [](const Segment& seg) { return !seg.is_valid(); }), result.end());
    return result;
}

inline Polylines remove_points_from_polygon(
    const Polygon& polygon, const std::vector<Vec2f>& skip_points, double range, bool is_left, Polygon& insert_skip_pg, double corner_margin = 0.)
{
    assert(polygon.size() > 2);
    const auto polygon_box = get_extents(polygon);
    const Point anchor_point = is_left ? Point{polygon_box.max[0], polygon_box.min[1]} : polygon_box.min;
    const Polyline contour = polygon.split_at_index(polygon.closest_point_index(anchor_point));
    std::vector<Vec2d> points;
    points.reserve(contour.points.size());
    for (const Point& point : contour.points)
        points.push_back(unscale(point));

    std::vector<double> distances(points.size(), 0.);
    for (size_t i = 1; i < points.size(); ++i)
        distances[i] = distances[i - 1] + (points[i] - points[i - 1]).norm();
    const double perimeter = distances.back();
    insert_skip_pg = polygon;
    if (perimeter <= EPSILON)
        return {};

    std::vector<double> gap_centers;
    std::vector<std::pair<double, double>> edge_gaps;
    for (const Vec2f& skip_point : skip_points) {
        int intersection_idx = -1;
        Vec2d intersection;
        for (size_t j = 0; j + 1 < points.size(); ++j) {
            const Vec2d& p1 = points[j];
            const Vec2d& p2 = points[j + 1];
            const double dy = p2.y() - p1.y();
            if (std::abs(dy) < EPSILON)
                continue;
            const double t = (double(skip_point.y()) - p1.y()) / dy;
            if (t < -EPSILON || t > 1. + EPSILON)
                continue;
            const Vec2d candidate = p1 + std::clamp(t, 0., 1.) * (p2 - p1);
            if (intersection_idx == -1 || (is_left ? candidate.x() < intersection.x() : candidate.x() > intersection.x())) {
                intersection_idx = int(j);
                intersection = candidate;
            }
        }
        if (intersection_idx != -1) {
            const double center = distances[intersection_idx] + (intersection - points[intersection_idx]).norm();
            if (corner_margin > 0. && std::abs(points[intersection_idx + 1].x() - points[intersection_idx].x()) < EPSILON) {
                const auto gap = fit_wipe_tower_gap_on_edge(center, range, distances[intersection_idx],
                                                           distances[intersection_idx + 1], corner_margin, corner_margin);
                if (!gap)
                    throw SlicingError("Unable to place a wipe tower opening while preserving corner rib clearance.");
                edge_gaps.push_back(*gap);
            } else {
                gap_centers.push_back(center);
            }
        }
    }

    auto gaps = merge_wipe_tower_wall_gaps(perimeter, gap_centers, range);
    gaps.insert(gaps.end(), edge_gaps.begin(), edge_gaps.end());
    gaps = merge_wipe_tower_wall_intervals(std::move(gaps));
    if (gaps.empty())
        return {contour};

    auto point_at_distance = [&](double distance) -> Point {
        if (distance <= 0. || distance >= perimeter)
            return contour.points.front();
        const size_t end = std::upper_bound(distances.begin(), distances.end(), distance) - distances.begin();
        if (distance == distances[end - 1])
            return contour.points[end - 1];
        const double ratio = (distance - distances[end - 1]) / (distances[end] - distances[end - 1]);
        return Point::new_scale(points[end - 1] + ratio * (points[end] - points[end - 1]));
    };
    auto append_distinct = [](Points& output, const Point& point) {
        if (output.empty() || output.back() != point)
            output.push_back(point);
    };

    // Preserve the complete outline, including gap boundaries, for wipe paths
    // and brim generation. Only the extrusion polylines omit the merged gaps.
    std::vector<double> outline_distances = distances;
    for (const auto& gap : gaps) {
        outline_distances.push_back(gap.first);
        outline_distances.push_back(gap.second);
    }
    std::sort(outline_distances.begin(), outline_distances.end());
    insert_skip_pg.points.clear();
    for (double distance : outline_distances) {
        if (distance < perimeter)
            append_distinct(insert_skip_pg.points, point_at_distance(distance));
    }

    Polylines result;
    auto append_wall = [&](double begin, double end) {
        if (end <= begin)
            return;
        Polyline wall;
        append_distinct(wall.points, point_at_distance(begin));
        for (size_t i = 1; i + 1 < distances.size(); ++i) {
            if (distances[i] > begin && distances[i] < end)
                append_distinct(wall.points, contour.points[i]);
        }
        append_distinct(wall.points, point_at_distance(end));
        if (wall.points.size() > 1)
            result.push_back(std::move(wall));
    };
    double begin = 0.;
    for (const auto& gap : gaps) {
        append_wall(begin, gap.first);
        begin = gap.second;
    }
    append_wall(begin, perimeter);
    return result;
}

inline Polylines contrust_gap_for_skip_points(
    const Polygon& polygon, const std::vector<Vec2f>& skip_points, float wt_width, float gap_length, Polygon& insert_skip_polygon, double corner_margin = 0.)
{
    if (skip_points.empty()) {
        insert_skip_polygon = polygon;
        return Polylines{to_polyline(polygon)};
    }
    bool        is_left = false;
    const auto& pt      = skip_points.front();
    if (abs(pt.x()) < wt_width / 2.f) {
        is_left = true;
    }
    return remove_points_from_polygon(polygon, skip_points, gap_length, is_left, insert_skip_polygon, corner_margin);
};

class WipeTowerWriterCreality
{
public:
	WipeTowerWriterCreality(float layer_height, float line_width, GCodeFlavor flavor, const std::vector<WipeTowerCreality::FilamentParameters>& filament_parameters) :
		m_current_pos(std::numeric_limits<float>::max(), std::numeric_limits<float>::max()),
		m_current_z(0.f),
		m_current_feedrate(0.f),
		m_layer_height(layer_height),
		m_extrusion_flow(0.f),
		m_preview_suppressed(false),
		m_elapsed_time(0.f),
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
        m_default_analyzer_line_width(line_width),
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
        m_gcode_flavor(flavor),
        m_filpar(filament_parameters)
        {
            // ORCA: This class is only used by non BBL printers, so set the parameter appropriately.
            // This fixes an issue where the wipe tower was using BBL tags resulting in statistics for purging in the purge tower not being displayed.
            GCodeProcessor::s_IsBBLPrinter = false;
            // adds tag for analyzer:
            std::ostringstream str;
            str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height) << m_layer_height << "\n"; // don't rely on GCodeAnalyzer knowing the layer height - it knows nothing at priming
            str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << ExtrusionEntity::role_to_string(erWipeTower) << "\n";
            m_gcode += str.str();
            change_analyzer_line_width(line_width);
    }

    WipeTowerWriterCreality& change_analyzer_line_width(float line_width) {
        // adds tag for analyzer:
        std::stringstream str;
        str << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Width) << line_width << "\n";
        m_gcode += str.str();
        return *this;
    }

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    WipeTowerWriterCreality& change_analyzer_mm3_per_mm(float len, float e) {
        const float area = m_filpar[m_current_tool].filament_area;
        float mm3_per_mm = (len == 0.f ? 0.f : area * e / len);
        // adds tag for processor:
        std::stringstream str;
        str << ";" << GCodeProcessor::Mm3_Per_Mm_Tag << mm3_per_mm << "\n";
        m_gcode += str.str();
        return *this;
    }
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

	WipeTowerWriterCreality& set_initial_position(const Vec2f &pos, float width = 0.f, float depth = 0.f, float internal_angle = 0.f) {
        m_wipe_tower_width = width;
        m_wipe_tower_depth = depth;
        m_internal_angle = internal_angle;
		m_start_pos = this->rotate(pos);
		m_current_pos = pos;
		return *this;
	}

    WipeTowerWriterCreality& set_position(const Vec2f &pos) { m_current_pos = pos; return *this; }

    WipeTowerWriterCreality& set_initial_tool(size_t tool) { m_current_tool = tool; return *this; }

	WipeTowerWriterCreality& set_z(float z)
		{ m_current_z = z; return *this; }

	WipeTowerWriterCreality& set_extrusion_flow(float flow)
		{ m_extrusion_flow = flow; return *this; }

	WipeTowerWriterCreality& set_y_shift(float shift) {
        m_current_pos.y() -= shift-m_y_shift;
        m_y_shift = shift;
        return (*this);
    }

    WipeTowerWriterCreality& disable_linear_advance() {
        if (m_gcode_flavor == gcfRepRapSprinter || m_gcode_flavor == gcfRepRapFirmware)
            m_gcode += (std::string("M572 D") + std::to_string(m_current_tool) + " S0\n");
        else if (m_gcode_flavor == gcfKlipper)
            m_gcode += "SET_PRESSURE_ADVANCE ADVANCE=0\n";
        else
            m_gcode += "M900 K0\n";
        return *this;
    }

	// Suppress / resume G-code preview in Slic3r. Slic3r will have difficulty to differentiate the various
	// filament loading and cooling moves from normal extrusion moves. Therefore the writer
	// is asked to suppres output of some lines, which look like extrusions.
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    WipeTowerWriterCreality& suppress_preview() { change_analyzer_line_width(0.f); m_preview_suppressed = true; return *this; }
    WipeTowerWriterCreality& resume_preview() { change_analyzer_line_width(m_default_analyzer_line_width); m_preview_suppressed = false; return *this; }
#else
    WipeTowerWriterCreality& suppress_preview() { m_preview_suppressed = true; return *this; }
	WipeTowerWriterCreality& resume_preview()   { m_preview_suppressed = false; return *this; }
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

	WipeTowerWriterCreality& feedrate(float f)
	{
        if (f != m_current_feedrate) {
			m_gcode += "G1" + set_format_F(f) + "\n";
            m_current_feedrate = f;
        }
		return *this;
	}
    WipeTowerWriterCreality& feedrate_(float f)
    {
        if (f != m_current_feedrate) {
            m_gcode += "G1" + set_format_F(f);
            m_current_feedrate = f;
        }
        return *this;
    }

    WipeTowerWriterCreality& set_feedrate(float f)
    {
        if (f != m_current_feedrate) {
            m_current_feedrate = f;
        }
        return *this;
    }

	const std::string&   gcode() const { return m_gcode; }
	const std::vector<WipeTower::Extrusion>& extrusions() const { return m_extrusions; }
	float                x()     const { return m_current_pos.x(); }
	float                y()     const { return m_current_pos.y(); }
	const Vec2f& 		 pos()   const { return m_current_pos; }
	const Vec2f	 		 start_pos_rotated() const { return m_start_pos; }
	const Vec2f  		 point_rotated(const Vec2f &pt) const { return this->rotate(pt); }
	const Vec2f  		 pos_rotated() const { return this->rotate(m_current_pos); }
	float 				 elapsed_time() const { return m_elapsed_time; }
    float                get_wipe_maxe_y() const { return m_wipe_max_y; }
    float                get_wipe_maxe_x() const { return m_wipe_max_x; }
    float                get_and_reset_used_filament_length() { float temp = m_used_filament_length; m_used_filament_length = 0.f; return temp; }

	// Extrude with an explicitely provided amount of extrusion.
    WipeTowerWriterCreality& extrude_explicit(float x, float y, float e, float f = 0.f, bool record_length = false, bool limit_volumetric_flow = true)
    {
		if (x == m_current_pos.x() && y == m_current_pos.y() && e == 0.f && (f == 0.f || f == m_current_feedrate))
			// Neither extrusion nor a travel move.
			return *this;

		float dx = x - m_current_pos.x();
		float dy = y - m_current_pos.y();
        float len = std::sqrt(dx*dx+dy*dy);
        const bool force_travel_coordinates = m_pending_wipe && e == 0.f && len > 0.f;
        plan_wipe_transition(e, len, f);
        if (record_length)
            m_used_filament_length += e;

		// Now do the "internal rotation" with respect to the wipe tower center
		Vec2f rotated_current_pos(this->pos_rotated());
		Vec2f rot(this->rotate(Vec2f(x,y)));                               // this is where we want to go

        if (! m_preview_suppressed && e > 0.f && len > 0.f) {
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
            change_analyzer_mm3_per_mm(len, e);
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
            // Width of a squished extrusion, corrected for the roundings of the squished extrusions.
			// This is left zero if it is a travel move.
            float width = e * m_filpar[m_current_tool].filament_area / (len * m_layer_height);
			// Correct for the roundings of a squished extrusion.
			width += m_layer_height * float(1. - M_PI / 4.);
			if (m_extrusions.empty() || m_extrusions.back().pos != rotated_current_pos)
				m_extrusions.emplace_back(WipeTower::Extrusion(rotated_current_pos, 0, m_current_tool));
			m_extrusions.emplace_back(WipeTower::Extrusion(rot, width, m_current_tool));
		}

        if (m_wipe_max_y < rot.y()) {
            m_wipe_max_y = rot.y();
        }
        if (m_wipe_max_x < rot.x()) {
            m_wipe_max_x = rot.x();
        }


		m_gcode += "G1";
        if (std::abs(rot.x() - rotated_current_pos.x()) > (float)EPSILON)
			m_gcode += set_format_X(rot.x());

        if (std::abs(rot.y() - rotated_current_pos.y()) > (float)EPSILON)
			m_gcode += set_format_Y(rot.y());


		if (e != 0.f)
			m_gcode += set_format_E(e);

		if (f != 0.f && f != m_current_feedrate) {
            if (limit_volumetric_flow) {
                float e_speed = e / (((len == 0.f) ? std::abs(e) : len) / f * 60.f);
                f /= std::max(1.f, e_speed / m_filpar[m_current_tool].max_e_speed);
            }
			m_gcode += set_format_F(f);
        }

        // An inserted wipe changes XY; retain both coordinates of the next
        // planned travel when the tower is transformed into machine coordinates.
        if (force_travel_coordinates)
            m_gcode += WipeTower::never_skip_tag();
        // Append newline if at least one of X,Y,E,F was changed.
        // Otherwise, remove the "G1".
        if (! boost::ends_with(m_gcode, "G1"))
            m_gcode += "\n";
        else
            m_gcode.erase(m_gcode.end()-2, m_gcode.end());

        m_current_pos.x() = x;
        m_current_pos.y() = y;
		// Update the elapsed time with a rough estimate.
        m_elapsed_time += ((len == 0.f) ? std::abs(e) : len) / m_current_feedrate * 60.f;
		return *this;
	}

    WipeTowerWriterCreality& extrude_explicit(const Vec2f &dest, float e, float f = 0.f, bool record_length = false, bool limit_volumetric_flow = true)
    { return extrude_explicit(dest.x(), dest.y(), e, f, record_length); }

    WipeTowerWriterCreality& extrude_arc_explicit(ArcSegment& arc,
                                          float       f             = 0.f,
                                          bool        record_length = false,
                                          LimitFlow   limit_flow    = LimitFlow::LimitPrintFlow)
    {
        float x   = (float) unscale(arc.end_point).x();
        float y   = (float) unscale(arc.end_point).y();
        float len = unscaled<float>(arc.length);
        float e   = len * m_extrusion_flow;
        if (len < (float) EPSILON && e == 0.f && (f == 0.f || f == m_current_feedrate))
            // Neither extrusion nor a travel move.
            return *this;
        plan_wipe_transition(e, len, f);
        if (record_length)
            m_used_filament_length += e;

        // Now do the "internal rotation" with respect to the wipe tower center
        Vec2f rotated_current_pos(this->pos_rotated());
        Vec2f rot(this->rotate(Vec2f(x, y))); // this is where we want to go

        if (!m_preview_suppressed && e > 0.f && len > 0.f) {
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
            change_analyzer_mm3_per_mm(len, e);
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
       // Width of a squished extrusion, corrected for the roundings of the squished extrusions.
       // This is left zero if it is a travel move.
            float width = e * m_filpar[m_current_tool].filament_area / (len * m_layer_height);
            // Correct for the roundings of a squished extrusion.
            width += m_layer_height * float(1. - M_PI / 4.);
            if (m_extrusions.empty() || m_extrusions.back().pos != rotated_current_pos)
                m_extrusions.emplace_back(WipeTower::Extrusion(rotated_current_pos, 0, m_current_tool));
            {
                int n = arc_fit_size;
                for (int j = 0; j < n; j++) {
                    float cur_angle = arc.polar_start_theta + (float) j / n * arc.angle_radians;
                    if (cur_angle > 2 * PI)
                        cur_angle -= 2 * PI;
                    else if (cur_angle < 0)
                        cur_angle += 2 * PI;
                    Point tmp = arc.center + Point{arc.radius * std::cos(cur_angle), arc.radius * std::sin(cur_angle)};
                    m_extrusions.emplace_back(WipeTower::Extrusion(this->rotate(unscaled<float>(tmp)), width, m_current_tool));
                }
                m_extrusions.emplace_back(WipeTower::Extrusion(rot, width, m_current_tool));
            }
        }

        if (e == 0.f) {
           // m_gcode += set_travel_acceleration();
        } else {
           // m_gcode += set_normal_acceleration();
        }

        m_gcode += arc.direction == ArcDirection::Arc_Dir_CCW ? "G3" : "G2";
        const Vec2f center_offset = this->rotate(unscaled<float>(arc.center)) - rotated_current_pos;
        m_gcode += set_format_X(rot.x());
        m_gcode += set_format_Y(rot.y());
        m_gcode += set_format_I(center_offset.x());
        m_gcode += set_format_J(center_offset.y());

        if (e != 0.f)
            m_gcode += set_format_E(e);

        if (f != 0.f && f != m_current_feedrate) {
            if (limit_flow != LimitFlow::None) {
                float e_speed = e / (((len == 0.f) ? std::abs(e) : len) / f * 60.f);
                float tmp     = m_filpar[m_current_tool].max_e_speed;
               /* if (limit_flow == LimitFlow::LimitRammingFlow)
                    tmp = m_filpar[m_current_tool].max_e_ramming_speed;*/
                f /= std::max(1.f, e_speed / tmp);
            }
            m_gcode += set_format_F(f);
        }

        m_current_pos.x() = x;
        m_current_pos.y() = y;
        // Update the elapsed time with a rough estimate.
        m_elapsed_time += ((len == 0.f) ? std::abs(e) : len) / m_current_feedrate * 60.f;
        m_gcode += "\n";
        return *this;
    }

    // Travel to a new XY position. f=0 means use the current value.
	WipeTowerWriterCreality& travel(float x, float y, float f = 0.f)
    { return extrude_explicit(x, y, 0.f, f); }

    WipeTowerWriterCreality& travel(const Vec2f &dest, float f = 0.f)
    { return extrude_explicit(dest.x(), dest.y(), 0.f, f); }

    // Extrude a line from current position to x, y with the extrusion amount given by m_extrusion_flow.
	WipeTowerWriterCreality& extrude(float x, float y, float f = 0.f)
	{
		float dx = x - m_current_pos.x();
		float dy = y - m_current_pos.y();
        return extrude_explicit(x, y, std::sqrt(dx*dx+dy*dy) * m_extrusion_flow, f, true);
	}

    WipeTowerWriterCreality& extrude(const Vec2f &dest, const float f = 0.f)
    { return extrude(dest.x(), dest.y(), f); }

    WipeTowerWriterCreality& extrude_arc(ArcSegment& arc, float f = 0.f, LimitFlow limit_flow = LimitFlow::LimitPrintFlow)
    {
        return extrude_arc_explicit(arc, f, false, limit_flow);
    }

    WipeTowerWriterCreality& rectangle(const Vec2f& ld,float width,float height,const float f = 0.f)
    {
        Vec2f corners[4];
        corners[0] = ld;
        corners[1] = ld + Vec2f(width,0.f);
        corners[2] = ld + Vec2f(width,height);
        corners[3] = ld + Vec2f(0.f,height);
        int index_of_closest = 0;
        if (x()-ld.x() > ld.x()+width-x())    // closer to the right
            index_of_closest = 1;
        if (y()-ld.y() > ld.y()+height-y())   // closer to the top
            index_of_closest = (index_of_closest==0 ? 3 : 2);

        travel(corners[index_of_closest].x(), y());      // travel to the closest corner
        travel(x(),corners[index_of_closest].y());

        int i = index_of_closest;
        do {
            ++i;
            if (i==4) i=0;
            extrude(corners[i], f);
        } while (i != index_of_closest);
        return (*this);
    }

    WipeTowerWriterCreality& rectangle_fill_box(
        const Vec2f& ld, float width, float height, const float retractlength, const float retractspeed, const float f = 0.f)
    {
        Vec2f corners[4];
        corners[0]           = ld;
        corners[1]           = ld + Vec2f(width, 0.f);
        corners[2]           = ld + Vec2f(width, height);
        corners[3]           = ld + Vec2f(0.f, height);
        int index_of_closest = 0;
        if (x() - ld.x() > ld.x() + width - x()) // closer to the right
            index_of_closest = 1;
        if (y() - ld.y() > ld.y() + height - y()) // closer to the top
            index_of_closest = (index_of_closest == 0 ? 3 : 2);

        travel(corners[index_of_closest].x(), y()); // travel to the closest corner
        travel(x(), corners[index_of_closest].y());

        int i = index_of_closest;
        do {
          /*  if (i == index_of_closest) {
                travel(corners[i], f);
                retract(-retractlength, retractspeed);
            }*/
            ++i;
            if (i == 4)
                i = 0;
            extrude(corners[i], f);
        } while (i != index_of_closest);
        return (*this);
    }

    WipeTowerWriterCreality& line(const WipeTowerCreality* wipe_tower, Vec2f p0, Vec2f p1, const float f = 0.f)
    {
        if (abs(x() - p0.x()) > abs(x() - p1.x()))
            std::swap(p0, p1);
        travel(p0.x(), y());
        travel(x(), p0.y());
        extrude(p1, f);
        return (*this);
    }

    WipeTowerWriterCreality& rectangle_fill_box(const WipeTowerCreality*          wipe_tower,
                                                const WipeTower::box_coordinates& fill_box,
                                                std::vector<Vec2f>&               finish_rect_wipe_path,
                                                const float                       retractlength,
                                                const float                       retractspeed,
                                                const float                       f = 0.f)
    {
        float width  = fill_box.rd.x() - fill_box.ld.x();
        float height = fill_box.ru.y() - fill_box.rd.y();
        if (height > wipe_tower->perimeter_width_for_tool(m_current_tool) - wipe_tower->WT_EPSILON) {
            rectangle_fill_box(fill_box.ld, fill_box.rd.x() - fill_box.ld.x(), fill_box.ru.y() - fill_box.rd.y(), retractlength,
                                       retractspeed, f);
            Vec2f target = (pos() == fill_box.ld ?
                                fill_box.rd :
                                (pos() == fill_box.rd ? fill_box.ru : (pos() == fill_box.ru ? fill_box.lu : fill_box.ld)));
            finish_rect_wipe_path.emplace_back(pos());
            finish_rect_wipe_path.emplace_back(target);
        } else if (height > wipe_tower->WT_EPSILON) {
            line(wipe_tower, fill_box.ld, fill_box.rd);
            Vec2f target = (pos() == fill_box.ld ? fill_box.rd : fill_box.ld);
            finish_rect_wipe_path.emplace_back(pos());
            finish_rect_wipe_path.emplace_back(target);
        }
        return (*this);
    }

    WipeTowerWriterCreality& rectangle(const WipeTower::box_coordinates& box, const float f = 0.f)
    {
        rectangle(Vec2f(box.ld.x(), box.ld.y()),
                  box.ru.x() - box.lu.x(),
                  box.ru.y() - box.rd.y(), f);
        return (*this);
    }

    WipeTowerWriterCreality& polygon(const Polygon& wall_polygon, const float f = 0.f, BrimWallStart* brim_start = nullptr)
    {
        const Point center = brim_start ? get_extents(wall_polygon).center() : Point(0, 0);
        const auto horizontal = brim_start ? find_brim_horizontal_line(wall_polygon.points, *brim_start, center.x()) : std::nullopt;
        const bool reserve_closing_line = horizontal && brim_start->outermost;
        Polyline pl = reserve_closing_line ? wall_polygon.split_at_index(int(horizontal->end_index)) : to_polyline(wall_polygon);
        if (reserve_closing_line) {
            // Fit the open outline from the end of the horizontal line back to its start.
            const size_t count = wall_polygon.points.size();
            const size_t closing_edge_count = (horizontal->end_index + count - horizontal->start_index) % count;
            pl.points.resize(pl.points.size() - closing_edge_count);
        }
        pl.simplify(WT_SIMPLIFY_TOLERANCE_SCALED);
        pl.simplify_by_fitting_arc(SCALED_WIPE_TOWER_RESOLUTION);

        std::vector<Segment> segments;
        for (int i = 0; i < pl.fitting_result.size(); i++) {
            if (pl.fitting_result[i].path_type == EMovePathType::Linear_move) {
                for (int j = pl.fitting_result[i].start_point_index; j < pl.fitting_result[i].end_point_index; j++)
                    segments.push_back({unscaled<float>(pl.points[j]), unscaled<float>(pl.points[j + 1])});
            } else {
                int beg = pl.fitting_result[i].start_point_index;
                int end = pl.fitting_result[i].end_point_index;
                segments.push_back({unscaled<float>(pl.points[beg]), unscaled<float>(pl.points[end])});
                segments.back().is_arc     = true;
                segments.back().arcsegment = pl.fitting_result[i].arc_data;
            }
        }

        const bool front = brim_start && brim_start->front;
        const Vec2f center_mm = unscaled<float>(center);
        const auto on_brim_start_side = [&](const Vec2f& point) {
            return front ? point.x() >= center_mm.x() && point.y() <= center_mm.y()
                         : point.x() <= center_mm.x() && point.y() >= center_mm.y();
        };
        const auto closest_segment_start = [&segments](const Vec2f& anchor, const auto& accepts_start) {
            int closest = -1;
            float min_distance = std::numeric_limits<float>::max();
            for (size_t i = 0; i < segments.size(); ++i) {
                const Vec2f& start = segments[i].start;
                if (!accepts_start(start))
                    continue;
                const float distance = (start - anchor).squaredNorm();
                if (distance < min_distance) {
                    min_distance = distance;
                    closest = int(i);
                }
            }
            return closest;
        };

        int start_index = -1;
        if (reserve_closing_line) {
            const Vec2f start = unscaled<float>(wall_polygon.points[horizontal->start_index]);
            const Vec2f end = unscaled<float>(wall_polygon.points[horizontal->end_index]);
            segments.emplace_back(start, end);
            start_index = 0;
            brim_start->wipe_target = start;
        } else if (brim_start != nullptr) {
            const bool prefer_same_side = horizontal && !brim_start->outermost;
            float longest = 0.f;
            for (size_t j = 0; j < segments.size(); ++j) {
                const Segment& segment = segments[j];
                if (segment.is_arc || std::abs(segment.start.y() - brim_start->wall_y) > BrimWallStart::wall_y_tolerance ||
                    std::abs(segment.end.y() - brim_start->wall_y) > BrimWallStart::wall_y_tolerance ||
                    (prefer_same_side && !on_brim_start_side(segment.end)))
                    continue;

                const float length = front ? segment.end.x() - segment.start.x() : segment.start.x() - segment.end.x();
                const size_t next = (j + 1) % segments.size();
                if (length > longest && segments[next].start == segment.end) {
                    longest = length;
                    // Starting at the next segment leaves this line as the closing move.
                    start_index = int(next);
                    if (brim_start->outermost)
                        brim_start->wipe_target = segment.start;
                }
            }
            if (start_index < 0 && prefer_same_side) {
                const Vec2f anchor = unscaled<float>(wall_polygon.points[horizontal->end_index]);
                start_index = closest_segment_start(anchor, on_brim_start_side);
            }
        }
        if (start_index < 0)
            start_index = closest_segment_start(m_current_pos, [](const Vec2f&) { return true; });

        int i = start_index;
        travel(segments[i].start);
        segments[i].is_arc ? extrude_arc(segments[i].arcsegment, f) : extrude(segments[i].end, f);
        do {
            i = (i + 1) % segments.size();
            if (i == start_index)
                break;
            segments[i].is_arc ? extrude_arc(segments[i].arcsegment, f) : extrude(segments[i].end, f);
        } while (1);
        return (*this);
    }

	WipeTowerWriterCreality& load(float e, float f = 0.f)
	{
		if (e == 0.f && (f == 0.f || f == m_current_feedrate))
			return *this;
		m_gcode += "G1";
		if (e != 0.f)
			m_gcode += set_format_E(e);
		if (f != 0.f && f != m_current_feedrate)
			m_gcode += set_format_F(f);
		m_gcode += "\n";
		return *this;
	}

	WipeTowerWriterCreality& retract(float e, float f = 0.f)
    {
        if (e < 0.f && !m_explicit_retraction) {
            if (!m_pending_wipe) {
                // Ordinary recovery depends on the actual preceding retraction,
                // including the entry travel from the model or camera position.
                const float recovery_feedrate = f > 0.f ? f : m_current_feedrate;
                m_gcode += ";deretraction_from_wipe_tower_zhop\n";
                m_current_feedrate = 0.f;
                if (recovery_feedrate > 0.f)
                    feedrate(recovery_feedrate);
            }
            // A pending path boundary emits recovery immediately before its
            // next extrusion, after the planner has measured the full travel.
            return *this;
        }
        m_explicit_retraction = e > 0.f;
        const float restart_extra = e < 0.f && m_current_tool < m_filpar.size() ?
                                        m_filpar[m_current_tool].retract_restart_extra :
                                        0.f;
        return load(-e + restart_extra, f);
    }

	// Elevate the extruder head above the current print_z position.
    WipeTowerWriterCreality& z_hop(float hop, float f = 0.f, std::string _str = "G1")
	{
		m_gcode += _str + set_format_Z(m_current_z + hop);
		if (f != 0 && f != m_current_feedrate)
			m_gcode += set_format_F(f);
		m_gcode += "\n";
		return *this;
	}

    // Elevate the extruder head above the current print_z position.
    WipeTowerWriterCreality& relative_zhop(float hop, float f = 0.f, std::string _str = "G1")
    {
        m_gcode += _str + set_format_Z(hop);
        if (f != 0 && f != m_current_feedrate)
            m_gcode += set_format_F(f);
        m_gcode += "\n";
        return *this;
    }

	// Lower the extruder head back to the current print_z position.
	WipeTowerWriterCreality& z_hop_reset(float f = 0.f)
		{ return z_hop(0, f); }

	// Move to x1, +y_increment,
	// extrude quickly amount e to x2 with feed f.
	WipeTowerWriterCreality& ram(float x1, float x2, float dy, float e0, float e, float f)
	{
        extrude_explicit(x1, m_current_pos.y() + dy, e0, f, true, false);
        extrude_explicit(x2, m_current_pos.y(), e, 0.f, true, false);
		return *this;
	}

	// Let the end of the pulled out filament cool down in the cooling tube
	// by moving up and down and moving the print head left / right
	// at the current Y position to spread the leaking material.
	WipeTowerWriterCreality& cool(float x1, float x2, float e1, float e2, float f)
	{
		extrude_explicit(x1, m_current_pos.y(), e1, f, false, false);
		extrude_explicit(x2, m_current_pos.y(), e2, false, false);
		return *this;
	}

    WipeTowerWriterCreality& set_tool(size_t tool)
	{
        if (m_pending_wipe) {
            m_wipe_retractions.back() = true; // Tool changes always retract.
            m_pending_wipe = false;
        }
		m_current_tool = tool;
		return *this;
	}

	// Set extruder temperature, don't wait by default.
	WipeTowerWriterCreality& set_extruder_temp(int temperature, bool wait = false)
	{
        m_gcode += "M" + std::to_string(wait ? 109 : 104) + " S" + std::to_string(temperature) + "\n";
        return *this;
    }

    // Wait for a period of time (seconds).
	WipeTowerWriterCreality& wait(float time)
	{
        if (time==0.f)
            return *this;
        m_gcode += "G4 S" + Slic3r::float_to_string_decimal_point(time, 3) + "\n";
		return *this;
    }

	// Set speed factor override percentage.
	WipeTowerWriterCreality& speed_override(int speed)
	{


    //creality 暂时屏蔽M220指令,固件不支持
#if 0
       m_gcode += "M220 S" + std::to_string(speed) + "\n";
#endif

		return *this;
    }

	// Let the firmware back up the active speed override value.
	WipeTowerWriterCreality& speed_override_backup()
    {
        // This is only supported by Prusa at this point (https://github.com/prusa3d/PrusaSlicer/issues/3114)
        if (m_gcode_flavor == gcfMarlinLegacy || m_gcode_flavor == gcfMarlinFirmware)
            m_gcode += "M220 B\n";
		return *this;
    }

	// Let the firmware restore the active speed override value.
	WipeTowerWriterCreality& speed_override_restore()
	{
        if (m_gcode_flavor == gcfMarlinLegacy || m_gcode_flavor == gcfMarlinFirmware)
            m_gcode += "M220 R\n";
		return *this;
    }

	WipeTowerWriterCreality& flush_planner_queue()
	{
		m_gcode += "G4 S0\n";
		return *this;
	}

	// Reset internal extruder counter.
	WipeTowerWriterCreality& reset_extruder()
	{
		m_gcode += "G92 E0\n";
		return *this;
	}

	WipeTowerWriterCreality& comment_with_value(const char *comment, int value)
    {
        m_gcode += std::string(";") + comment + std::to_string(value) + "\n";
		return *this;
    }

    WipeTowerWriterCreality& set_fan(unsigned speed)
	{
		if (speed == m_last_fan_speed)
			return *this;
		if (speed == 0)
			m_gcode += "M107\n";
        else
            m_gcode += "M106 S" + std::to_string(unsigned(255.0 * speed / 100.0)) + "\n";
		m_last_fan_speed = speed;
		return *this;
	}

	WipeTowerWriterCreality& append(const std::string& text) { m_gcode += text; return *this; }
    WipeTowerWriterCreality& prefix(const std::string& text)
    {
        m_gcode = text + m_gcode;
        return *this;
    }

    const std::vector<Vec2f>& wipe_path() const
    {
        return m_wipe_path;
    }

    const std::vector<std::vector<Vec2f>>& wipe_path_group() const
    {
        return m_wipe_path_group;
    }

    const std::vector<bool>& wipe_retractions() const { return m_wipe_retractions; }
    bool wipe_retraction_pending() const { return m_pending_wipe; }

    WipeTowerWriterCreality& add_wipe_group(const Vec2f& pt, const Vec2f& pd)
    {
        m_wipe_retractions.push_back(false);
        m_pending_wipe = true;
        m_pending_wipe_travel = 0.f;
        std::vector<Vec2f> group(2);
        group[0] = rotate(pt);
        group[1] = rotate(pd);
        m_wipe_path_group.push_back(group);
        add_wipe_point(pt);
        add_wipe_point(pd);
        return *this;
    }

    WipeTowerWriterCreality& add_wipe_point(const Vec2f& pt)
    {
        m_wipe_path.push_back(rotate(pt));
        return *this;
    }

    WipeTowerWriterCreality& add_wipe_point(float x, float y)
    {
        return add_wipe_point(Vec2f(x, y));
    }

    WipeTowerWriterCreality& add_wipe_path(const Polygon& polygon, double wipe_dist)
    {
        int      closest_idx = polygon.closest_point_index(scaled(m_current_pos));
        Polyline wipe_path   = polygon.split_at_index(closest_idx);
        wipe_path.reverse();
        for (int i = 0; i < wipe_path.size(); ++i) {
            if (wipe_dist < EPSILON)
                break;
            add_wipe_point(unscaled<float>(wipe_path[i]));
            if (i != 0)
                wipe_dist -= (unscaled(wipe_path[i]) - unscaled(wipe_path[i - 1])).norm();
        }
        return *this;
    }

    bool generate_path(Polylines& pls, float feedrate, float retract_length, float retract_speed, float travel_speed,
                       bool path_starts_result = false, bool precomputed = false, const RoundedWallStart* wall_start = nullptr)
    {
        auto get_closet_idx = [this](std::vector<Segment>& corners) -> int {
            Vec2f anchor{this->m_current_pos.x(), this->m_current_pos.y()};
            int   closestIndex = -1;
            float minDistance  = std::numeric_limits<float>::max();
            for (int i = 0; i < corners.size(); ++i) {
                float distance = (corners[i].start - anchor).squaredNorm();
                if (distance < minDistance) {
                    minDistance  = distance;
                    closestIndex = i;
                }
            }
            return closestIndex;
        };
        if (!precomputed)
            for (auto& pl : pls)
                pl.simplify_by_fitting_arc(SCALED_WIPE_TOWER_RESOLUTION);

        std::vector<Segment> segments;
        for (const auto& pl : pls) {
            if (pl.points.size() < 2)
                continue;
            for (int i = 0; i < pl.fitting_result.size(); i++) {
                if (pl.fitting_result[i].path_type == EMovePathType::Linear_move) {
                    for (int j = pl.fitting_result[i].start_point_index; j < pl.fitting_result[i].end_point_index; j++)
                        segments.push_back({unscaled<float>(pl.points[j]), unscaled<float>(pl.points[j + 1])});
                } else {
                    int beg = pl.fitting_result[i].start_point_index;
                    int end = pl.fitting_result[i].end_point_index;
                    segments.push_back({unscaled<float>(pl.points[beg]), unscaled<float>(pl.points[end])});
                    segments.back().is_arc     = true;
                    segments.back().arcsegment = pl.fitting_result[i].arc_data;
                }
            }
        }
        if (segments.empty())
            return false;

        int start_index = -1;
        if (wall_start != nullptr) {
            const Vec2f start = unscaled<float>(wall_start->wall.a);
            const Vec2f end = unscaled<float>(wall_start->wall.b);
            const auto straight = std::find_if(segments.begin(), segments.end(), [&](const Segment& segment) {
                return !segment.is_arc && segment.start == start && segment.end == end;
            });
            if (straight != segments.end()) {
                const int next = int(straight - segments.begin()) + 1;
                if (wall_start->midpoint) {
                    const Vec2f midpoint = unscaled<float>(*wall_start->midpoint);
                    straight->end = midpoint;
                    segments.emplace(segments.begin() + next, midpoint, end);
                    start_index = next;
                } else if (segments[next % segments.size()].start == end) {
                    start_index = next % segments.size();
                }
            }
        }
        const bool used_wall_start = start_index >= 0;
        if (!used_wall_start)
            start_index = get_closet_idx(segments);

        int i = start_index;
        if (path_starts_result) {
            // The caller moves to result.start_pos before appending this G-code.
            m_start_pos   = rotate(segments[i].start);
            m_current_pos = segments[i].start;
        } else {
            travel(segments[i].start); // travel to the closest points
        }

        segments[i].is_arc ? extrude_arc_explicit(segments[i].arcsegment, feedrate, precomputed) : extrude(segments[i].end, feedrate);
        do {
            i = (i + 1) % segments.size();
            if (i == start_index)
                break;
            float dx  = segments[i].start.x() - m_current_pos.x();
            float dy  = segments[i].start.y() - m_current_pos.y();
            float len = std::sqrt(dx * dx + dy * dy);
            if (len > EPSILON) {
                const bool needs_retraction = len >= m_filpar[m_current_tool].retraction_minimum_travel;
                if (needs_retraction)
                    retract(retract_length, retract_speed);
                travel(segments[i].start, travel_speed);
                if (needs_retraction)
                    retract(-retract_length, retract_speed);
            }
            segments[i].is_arc ? extrude_arc_explicit(segments[i].arcsegment, feedrate, precomputed) : extrude(segments[i].end, feedrate);
        } while (1);
        return used_wall_start;
    }

    void spiral_flat_ironing(const Vec2f& center, float area, float step_length, float feedrate)
    {
        float edge_length = std::sqrt(area);
        Vec2f box_max     = center + Vec2f{step_length, step_length};
        Vec2f box_min     = center - Vec2f{step_length, step_length};
        int   n           = std::ceil(edge_length / step_length / 2.f);
        assert(n > 0);
        while (n--) {
            travel(box_max.x(), m_current_pos.y(), feedrate);
            travel(m_current_pos.x(), box_max.y(), feedrate);
            travel(box_min.x(), m_current_pos.y(), feedrate);
            travel(m_current_pos.x(), box_min.y(), feedrate);

            box_max += Vec2f{step_length, step_length};
            box_min -= Vec2f{step_length, step_length};
        }
    }

private:
    float         m_wipe_max_y = std::numeric_limits<float>::lowest();
    float         m_wipe_max_x = std::numeric_limits<float>::lowest();
	Vec2f         m_start_pos;
	Vec2f         m_current_pos;
    std::vector<Vec2f>  m_wipe_path;
    std::vector<std::vector<Vec2f>> m_wipe_path_group;
    std::vector<bool> m_wipe_retractions;
    bool m_pending_wipe = false;
    bool m_explicit_retraction = false;
    float m_pending_wipe_travel = 0.f;

    void plan_wipe_transition(float extrusion, float length, float& feedrate)
    {
        if (!m_pending_wipe)
            return;
        if (extrusion == 0.f) {
            m_pending_wipe_travel += length;
            return;
        }
        if (extrusion > 0.f) {
            m_wipe_retractions.back() =
                m_pending_wipe_travel >= m_filpar[m_current_tool].retraction_minimum_travel;
            m_pending_wipe = false;
            if (m_wipe_retractions.back() && m_pending_wipe_travel == 0.f) {
                // A zero threshold may request wiping even between continuous
                // paths. Return to the extrusion start before recovering.
                const Vec2f start = pos_rotated();
                m_gcode += "G1 X" + Slic3r::float_to_string_decimal_point(start.x(), 3) +
                           " Y" + Slic3r::float_to_string_decimal_point(start.y(), 3) +
                           WipeTower::never_skip_tag() + "\n";
            }
            m_gcode += ";deretraction_from_wipe_tower_zhop\n";
            // Recovery can emit a different feedrate at export time.
            if (feedrate == 0.f)
                feedrate = m_current_feedrate;
            m_current_feedrate = 0.f;
        }
    }
	float    	  m_current_z;
	float 	  	  m_current_feedrate;
    size_t        m_current_tool;
	float 		  m_layer_height;
	float 	  	  m_extrusion_flow;
	bool		  m_preview_suppressed;
	std::string   m_gcode;
	std::vector<WipeTower::Extrusion> m_extrusions;
	float         m_elapsed_time;
	float   	  m_internal_angle = 0.f;
	float		  m_y_shift = 0.f;
	float 		  m_wipe_tower_width = 0.f;
	float		  m_wipe_tower_depth = 0.f;
    unsigned      m_last_fan_speed = 0;
    int           current_temp = -1;
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    const float   m_default_analyzer_line_width;
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
    float         m_used_filament_length = 0.f;
    GCodeFlavor   m_gcode_flavor;
    const std::vector<WipeTowerCreality::FilamentParameters>& m_filpar;

	std::string   set_format_X(float x)
    {
        m_current_pos.x() = x;
        return " X" + Slic3r::float_to_string_decimal_point(x, 3);
	}

	std::string   set_format_Y(float y) {
        m_current_pos.y() = y;
        return " Y" + Slic3r::float_to_string_decimal_point(y, 3);
	}

	std::string   set_format_Z(float z) {
        return " Z" + Slic3r::float_to_string_decimal_point(z, 3);
	}

	std::string   set_format_E(float e) {
        return " E" + Slic3r::float_to_string_decimal_point(e, 4);
	}

	std::string   set_format_F(float f) {
        char buf[64];
        sprintf(buf, " F%d", int(floor(f + 0.5f)));
        m_current_feedrate = f;
        return buf;
	}

    std::string set_format_I(float i) { return " I" + Slic3r::float_to_string_decimal_point(i, 3); }
    std::string set_format_J(float j) { return " J" + Slic3r::float_to_string_decimal_point(j, 3); }

	WipeTowerWriterCreality& operator=(const WipeTowerWriterCreality &rhs);

	// Rotate the point around center of the wipe tower about given angle (in degrees)
	Vec2f rotate(Vec2f pt) const
	{
		pt.x() -= m_wipe_tower_width / 2.f;
		pt.y() += m_y_shift - m_wipe_tower_depth / 2.f;
	    double angle = m_internal_angle * float(M_PI/180.);
	    double c = cos(angle);
	    double s = sin(angle);
	    return Vec2f(float(pt.x() * c - pt.y() * s) + m_wipe_tower_width / 2.f, float(pt.x() * s + pt.y() * c) + m_wipe_tower_depth / 2.f);
	}

}; // class WipeTowerWriterCreality



WipeTower::ToolChangeResult WipeTowerCreality::construct_tcr(
    WipeTowerWriterCreality& writer, bool priming, size_t old_tool, bool is_finish, float purge_volume, bool is_tool_change) const
{
    WipeTower::ToolChangeResult result;
    result.priming      = priming;
    result.initial_tool = int(old_tool);
    result.new_tool     = int(m_current_tool);
    result.print_z      = m_z_pos;
    result.layer_height = m_layer_height;
    result.elapsed_time = writer.elapsed_time();
    result.start_pos    = writer.start_pos_rotated();
    result.end_pos      = priming ? writer.pos() : writer.pos_rotated();
    result.gcode        = std::move(writer.gcode());
#if ORCA_CHECK_GCODE_PLACEHOLDERS
    result.gcode += is_finish ? ";toolchange_change finished ################\n" : ";toolchange_change ################\n";
#endif

    result.extrusions   = std::move(writer.extrusions());
    result.wipe_path    = std::move(writer.wipe_path());
    result.wipe_paths   = std::move(writer.wipe_path_group());
    result.wipe_retractions = writer.wipe_retractions();
    result.wipe_retraction_pending = writer.wipe_retraction_pending();
    result.wipe_retraction_minimum_travel = m_filpar[result.new_tool].retraction_minimum_travel;
    result.is_finish_first = is_finish;
    result.m_wipe_max_y          = writer.get_wipe_maxe_y();
    result.m_wipe_max_x          = writer.get_wipe_maxe_x();
    result.is_tool_change  = is_tool_change;
    result.tool_change_start_pos = is_tool_change ? result.start_pos : Vec2f(0, 0);
    result.purge_volume = purge_volume;
    return result;
}

WipeTower::ToolChangeResult WipeTowerCreality::construct_block_tcr(
    WipeTowerWriterCreality& writer, bool priming, size_t filament_id, bool is_finish) const
{
    WipeTower::ToolChangeResult result;
    result.priming      = priming;
    result.initial_tool = int(filament_id);
    result.new_tool     = int(filament_id);
    result.print_z      = m_z_pos;
    result.layer_height = m_layer_height;
    result.elapsed_time = writer.elapsed_time();
    result.start_pos    = writer.start_pos_rotated();
    result.end_pos      = priming ? writer.pos() : writer.pos_rotated();
    result.gcode        = std::move(writer.gcode());
#if ORCA_CHECK_GCODE_PLACEHOLDERS
    result.gcode += is_finish ? ";toolchange_change finished ################\n" : ";toolchange_change ################\n";
#endif

    result.extrusions            = std::move(writer.extrusions());
    result.wipe_path  = std::move(writer.wipe_path());
    result.wipe_paths = std::move(writer.wipe_path_group());
    result.wipe_retractions = writer.wipe_retractions();
    result.wipe_retraction_pending = writer.wipe_retraction_pending();
    result.wipe_retraction_minimum_travel = m_filpar[result.new_tool].retraction_minimum_travel;
    //result.wipe_paths.push_back(result.wipe_path);
    result.is_finish_first       = is_finish;
    result.is_tool_change        = false;
    result.m_wipe_max_y = writer.get_wipe_maxe_y();
    result.m_wipe_max_x = writer.get_wipe_maxe_x();
    //result.tool_change_start_pos = is_tool_change ? result.start_pos : Vec2f(0, 0);
    return result;
}

WipeTowerCreality::WipeTowerCreality(const PrintConfig& config, const PrintRegionConfig& default_region_config,int plate_idx, Vec3d plate_origin, const std::vector<std::vector<float>>& wiping_matrix, size_t initial_tool) :
    m_wipe_tower_pos(config.wipe_tower_x.get_at(plate_idx), config.wipe_tower_y.get_at(plate_idx)),
    m_wipe_tower_width(float(config.prime_tower_width)),
    m_wipe_tower_rotation_angle(float(config.wipe_tower_rotation_angle)),
    m_wipe_tower_brim_width(float(config.prime_tower_brim_width)),
    m_wipe_tower_cone_angle(float(config.wipe_tower_cone_angle)),
    m_wipe_tower_rib_wall(config.prime_tower_rib_wall.value || config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib),
    m_wipe_tower_gap_wall(float(config.prime_tower_skip_points.value)),
    m_use_closed_c_wall(config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib &&
                        config.prime_tower_fillet_wall.value),
    m_wipe_tower_framework(config.prime_tower_enable_framework.value),
    m_extra_flow(float(config.wipe_tower_extra_flow / 100.)),
    m_extra_spacing(float(config.wipe_tower_extra_spacing / 100.)),
    m_start_ironing_type(config.prime_tower_start_ironing.value),
    m_start_offset(float(config.prime_tower_start_offset)),
    m_toolchange_at_start(config.prime_tower_toolchange_at_start.value),
    m_wipe_tower_corner_rib_length(float(config.prime_tower_corner_rib_length)),
    m_y_shift(0.f),
    m_z_pos(0.f),
    m_z_offset(config.z_offset),
    m_bridging(float(config.wipe_tower_bridging)),
    m_no_sparse_layers(config.wipe_tower_no_sparse_layers),
    m_wipe_tower_filament(config.wipe_tower_filament.value > 0 &&
                          size_t(config.wipe_tower_filament.value) <= config.filament_diameter.size()
                              ? config.wipe_tower_filament.value : 0),
    m_gcode_flavor(config.gcode_flavor),
    m_travel_speed(float(config.travel_speed.get_at(get_physical_nozzle_index(config, initial_tool)))),
    m_infill_speed(float(default_region_config.sparse_infill_speed.get_at(get_physical_nozzle_index(config, initial_tool)))),
    m_perimeter_speed(float(default_region_config.inner_wall_speed.get_at(get_physical_nozzle_index(config, initial_tool)))),
    m_filament_map(config.filament_map.values),
    m_current_tool(initial_tool),
    wipe_volumes(wiping_matrix),
    m_wipe_tower_max_purge_speed(float(config.wipe_tower_max_purge_speed)),
    m_uniform_tower_depth(config.timelapse_type.value == TimelapseType::tlSmooth)
{
    // Read absolute value of first layer speed, if given as percentage,
    // it is taken over following default. Speeds from config are not
    // easily accessible here.
    const float default_speed = 60.f;
    m_first_layer_speed = float(config.initial_layer_speed.get_at(get_physical_nozzle_index(config, initial_tool)));
    if (m_first_layer_speed == 0.f) // just to make sure autospeed doesn't break it.
        m_first_layer_speed = default_speed / 2.f;

    // Autospeed may be used...
    if (m_infill_speed == 0.f)
        m_infill_speed = 80.f;
    if (m_perimeter_speed == 0.f)
        m_perimeter_speed = 80.f;

    // Calculate where the priming lines should be - very naive test not detecting parallelograms etc.
    const std::vector<Vec2d>& bed_points = config.printable_area.values;
    BoundingBoxf bb(bed_points);
    m_bed_width = float(bb.size().x());
    m_bed_shape = (bed_points.size() == 4 ? RectangularBed : CircularBed);

    if (m_bed_shape == CircularBed) {
        // this may still be a custom bed, check that the points are roughly on a circle
        double r2 = std::pow(m_bed_width/2., 2.);
        double lim2 = std::pow(m_bed_width/10., 2.);
        Vec2d center = bb.center();
        for (const Vec2d& pt : bed_points)
            if (std::abs(std::pow(pt.x()-center.x(), 2.) + std::pow(pt.y()-center.y(), 2.) - r2) > lim2) {
                m_bed_shape = CustomBed;
                break;
            }
    }

    m_bed_bottom_left = m_bed_shape == RectangularBed
                  ? Vec2f(bed_points.front().x(), bed_points.front().y())
                  : Vec2f::Zero();

    m_prime_tower_enhance_type = config.prime_tower_enhance_type;

    if (m_wipe_tower_rib_wall) {
        // Square shape : initialize the tower width (not the final value)
        double layer_height = config.initial_layer_print_height.value;
        float  wipe_volume  = config.prime_volume.value;

        if (layer_height > 0 && wipe_volume > 0) {
            float length_to_extrude = volume_to_length(wipe_volume, m_layout_width * m_extra_flow, layer_height);
            m_wipe_tower_width      = align_ceil(std::sqrt(length_to_extrude * m_layout_width * m_extra_flow), m_layout_width) +
                                 m_layout_width;
        }
    }
}



void WipeTowerCreality::set_extruder(size_t idx, const PrintConfig& config)
{
    //while (m_filpar.size() < idx+1)   // makes sure the required element is in the vector
    m_filpar.push_back(FilamentParameters());

    m_filpar[idx].material = config.filament_type.get_at(idx);
    m_filpar[idx].is_soluble = config.filament_soluble.get_at(idx);
    m_filpar[idx].temperature = config.nozzle_temperature.get_at(idx);
    m_filpar[idx].first_layer_temperature = config.nozzle_temperature_initial_layer.get_at(idx);
    m_filpar[idx].category                = config.filament_adhesiveness_category.get_at(idx);
    m_filpar[idx].filament_area = float((M_PI/4.f) * pow(config.filament_diameter.get_at(idx), 2));
    m_filpar[idx].pre_flush_volume = float(config.filament_pre_flush_volume.get_at(idx));
    m_filpar[idx].idle_purge_minutes = float(config.filament_pre_flush_tower_time.get_at(idx));
    m_filpar[idx].idle_purge_volume = float(config.filament_pre_flush_tower_volume.get_at(idx));
    float nozzle_diameter = float(get_physical_nozzle_diameter(config, static_cast<unsigned int>(idx)));
    m_filpar[idx].nozzle_diameter = nozzle_diameter;
    m_filpar[idx].perimeter_width = nozzle_diameter * Width_To_Nozzle_Ratio;
    const float configured_max_height = float(config.max_layer_height.get_at(get_physical_nozzle_index(config, static_cast<unsigned int>(idx))));
    const float max_height = multi_nozzle_diameter_mode_enabled(config) ?
        float(multi_nozzle_max_layer_height(nozzle_diameter, configured_max_height)) : configured_max_height;
    m_filpar[idx].max_layer_height = max_height > 0.f ? max_height : nozzle_diameter;

    float max_vol_speed = float(config.filament_max_volumetric_speed.get_at(idx));
    if (max_vol_speed!= 0.f)
        m_filpar[idx].max_e_speed = (max_vol_speed / m_filpar[idx].filament_area);

    const float ratio = float(config.filament_pre_flush_speed_ratio.get_at(idx));
    m_filpar[idx].pre_flush_max_e_speed = max_vol_speed > 0.f && ratio > 0.f
        ? m_filpar[idx].max_e_speed * ratio / 100.f : 0.f;

    {
        std::istringstream stream{config.filament_ramming_parameters.get_at(idx)};
        float speed = 0.f;
        stream >> m_filpar[idx].ramming_line_width_multiplicator >> m_filpar[idx].ramming_step_multiplicator;
        m_filpar[idx].ramming_line_width_multiplicator /= 100;
        m_filpar[idx].ramming_step_multiplicator /= 100;
        while (stream >> speed)
            m_filpar[idx].ramming_speed.push_back(speed);
        // ramming_speed now contains speeds to be used for every 0.25s piece of the ramming line.
        // This allows to have the ramming flow variable. The 0.25s value is how it is saved in config
        // and the same time step has to be used when the ramming is performed.
    }

    m_used_filament_length.resize(std::max(m_used_filament_length.size(), idx + 1)); // makes sure that the vector is big enough so we don't have to check later
    m_filpar[idx].retract_length        = config.retraction_length.get_at(idx);
    m_filpar[idx].retraction_minimum_travel = config.retraction_minimum_travel.get_at(idx);
    m_filpar[idx].retract_restart_extra = config.retract_restart_extra.get_at(idx);
    m_filpar[idx].retract_speed         = config.retraction_speed.get_at(idx);
    m_filpar[idx].wipe_dist      = config.wipe_distance.get_at(idx);
}

bool WipeTowerCreality::uses_pre_flush(size_t old_tool, size_t new_tool, float wipe_volume) const
{
    return old_tool != new_tool && wipe_volume > 0.f && m_filpar.at(new_tool).pre_flush_volume > 0.f;
}

void WipeTowerCreality::rebuild_pre_flush_layout(WipeTowerInfo::ToolChange& change, float height, bool first_layer)
{
    const auto& filament = m_filpar.at(change.new_tool);
    wipe_tower_pre_flush::Parameters p;
    p.nozzle_diameter = filament.nozzle_diameter;
    p.base_width = filament.perimeter_width;
    p.layout_width = m_layout_width;
    p.tower_width = m_wipe_tower_width;
    p.layer_height = height;
    p.filament_area = filament.filament_area;
    p.extra_flow = m_extra_flow;
    p.spacing = m_extra_spacing;
    p.start_offset = m_start_offset;
    p.pre_flush_volume = filament.pre_flush_volume;
    p.allow_fine_only = change.timed_purge_volume > 0.f;
    p.complete_last_row = p.allow_fine_only;
    if (p.allow_fine_only && p.pre_flush_volume <= 0.)
        p.coarse_width = p.base_width;
    p.wipe_volume = change.wipe_volume;
    p.first_layer = first_layer;
    try {
        // One coarse budget for the entire change, shared by the virtual purge
        // and normal wiping. The volume boundary must not restart the path.
        // Material and nozzle parameters belong to the immutable source
        // plan. The rib-wall sizing pass and the final layout can have
        // different widths even for the same change.
        const IdlePurgeCache::LayoutKey key{change.new_tool, m_wipe_tower_width, m_layout_width, height,
                                            change.wipe_volume, change.idle_purge_volume, first_layer, p.allow_fine_only};
        const auto* cached = [&]() -> const wipe_tower_pre_flush::Layout* {
            if (!m_idle_cache) return nullptr;
            const auto it = m_idle_cache->layouts.find(key);
            return it == m_idle_cache->layouts.end() ? nullptr : &it->second;
        }();
        if (cached) {
            change.pre_flush_layout = *cached;
            ++m_idle_cache->layout_hits;
        } else {
            change.pre_flush_layout = wipe_tower_pre_flush::make_layout(p);
            if (change.idle_purge_volume > 0.f)
                wipe_tower_pre_flush::mark_prefix(*change.pre_flush_layout,
                    change.idle_purge_volume, filament.filament_area);
            if (m_idle_cache) {
                const size_t bytes = sizeof(key) + sizeof(wipe_tower_pre_flush::Layout) +
                                     change.pre_flush_layout->moves.size() * sizeof(wipe_tower_pre_flush::Move);
                if (m_idle_cache->layout_bytes + bytes <= 16u * 1024u * 1024u) {
                    m_idle_cache->layouts.emplace(key, *change.pre_flush_layout);
                    m_idle_cache->layout_bytes += bytes;
                }
            }
        }
    } catch (const std::invalid_argument& error) {
        throw SlicingError(error.what());
    }
    change.nozzle_change_depth = 0.f;
    // Keep the original gap between successive toolchange regions as well.
    const auto& layout = *change.pre_flush_layout;
    const double trailing_gap = layout.fine.pitch - layout.fine.width;
    change.required_depth = float(layout.depth + trailing_gap) +
                            2.f * wipe_padding(change.new_tool, first_layer);
    change.wipe_length = 0.f;
    for (const auto& move : change.pre_flush_layout->moves)
        change.wipe_length += float(std::hypot(move.to.x - move.from.x, move.to.y - move.from.y));
}

Vec2f WipeTowerCreality::pre_flush_position(const wipe_tower_pre_flush::Layout& layout,
                                         const wipe_tower_pre_flush::Point& point, float origin_y) const
{
    const auto placed = wipe_tower_pre_flush::place(layout, point, m_wipe_tower_width,
                                                  unsigned(m_cur_layer_id % 4), origin_y);
    return Vec2f(float(placed.x), float(placed.y));
}

WipeTower::ToolChangeResult WipeTowerCreality::tool_change(size_t tool, bool extrude_perimeter, bool first_toolchange_to_nonsoluble)
{
    return generate_tool_change(tool, extrude_perimeter, first_toolchange_to_nonsoluble, nullptr);
}

WipeTower::ToolChangeResult WipeTowerCreality::generate_tool_change(
    size_t tool, bool extrude_perimeter, bool first_toolchange_to_nonsoluble,
    const WipeTowerInfo::ToolChange* planned)
{
    const float perimeter_width = perimeter_width_for_tool(tool == (unsigned int)(-1) ? m_current_tool : tool);
    size_t old_tool = m_current_tool;
    float  wipe_length = 0.f;
    float wipe_area = 0.f;
	float wipe_volume = 0.f;
    float purge_volume = 0.0f;
    size_t purge_begin = 0;
    const WipeTowerInfo::ToolChange* change = planned;
    std::optional<FilamentChangeTopology> change_topology;
    float wipe_depth  = 0.f;
    float planned_depth = 0.f;
    bool  round_wipe_wall_gap = false;
    float round_wipe_wall_bottom_depth = 0.f;
    float round_wipe_wall_top_depth = 0.f;
    // A shared layer can reach the same filament more than once with different purge volumes.
    // Keep the original lookup for ordinary layers and the unload sentinel for final purge.
    if (change) {
        if (change->old_tool != old_tool || change->new_tool != tool)
            throw Slic3r::SlicingError("Shared wipe tower tool order differs from the plan.");
    } else if (tool != static_cast<unsigned int>(-1)) {
        for (const auto& entry : m_layer_info->tool_changes)
            if (entry.new_tool == tool) {
                change = &entry;
                break;
            }
    }
    if (change) {
        wipe_length = change->wipe_length;
        wipe_volume = change->wipe_volume;
        purge_volume = change->purge_volume;
        change_topology = change->filament_change_topology;
        planned_depth = change->required_depth;
        wipe_depth = change->required_depth;
        round_wipe_wall_gap = change->round_wipe_wall;
        round_wipe_wall_bottom_depth = change->round_wipe_wall_bottom_depth;
        round_wipe_wall_top_depth = change->round_wipe_wall_top_depth;
        wipe_area = change->required_depth * m_layer_info->extra_spacing;
    }

    bool  first_layer = is_first_layer();
    float factor      = first_layer ? 2.f : (1.f + m_extra_flow);
    const float padding = tool == (unsigned int)(-1) ? 0.f : wipe_padding(tool, first_layer);
    round_wipe_wall_gap = tool != (unsigned int)(-1) && round_wipe_wall_gap;
    const float wipe_wall_gap = round_wipe_wall_gap ? round_wipe_wall_bottom_depth + round_wipe_wall_top_depth : 0.f;
    const float wipe_wall_inset = round_wipe_wall_gap ? round_wipe_wall_bottom_depth * m_layer_info->extra_spacing : 0.f;
    if (tool != (unsigned int)(-1))
        wipe_depth = std::max(0.f, planned_depth - wipe_wall_gap * m_layer_info->extra_spacing - 2.f * padding);

    WipeTower::WipeTowerBlock* block     = nullptr;
    float cur_depth = factor / 2.f * perimeter_width;
    if (tool != (unsigned) (-1)) {
        block = get_block_by_category(m_filpar[tool].category, false);
        if (!block) {
            assert(block != nullptr);
            return WipeTower::ToolChangeResult();
        }
        // m_cur_block = block;
        cur_depth = block->cur_depth;
    }

   /* WipeTower::box_coordinates cleaning_box(Vec2f(perimeter_width, cur_depth),
		m_wipe_tower_width - perimeter_width, wipe_depth);*/
    const float inset = wipe_inset(tool == (unsigned int)(-1) ? m_current_tool : tool, first_layer);
    WipeTower::box_coordinates cleaning_box(Vec2f(inset, cur_depth + wipe_wall_inset + padding), m_wipe_tower_width - 2.f * inset, wipe_depth);
    const float wipe_line_width = purge_lines().width(perimeter_width, first_layer);
    const float wipe_wall_x_outset = round_wipe_wall_gap ? wipe_line_width : 0.f;
    const float wipe_wall_bottom_outset = round_wipe_wall_gap ? round_wipe_wall_bottom_depth : 0.f;
    const float wipe_wall_top_outset = round_wipe_wall_gap ? round_wipe_wall_top_depth : 0.f;
    const auto* pre_flush = change && change->pre_flush_layout ? &*change->pre_flush_layout : nullptr;
    const float pre_flush_origin_y = pre_flush ? cleaning_box.ld.y() - 0.5f * float(pre_flush->fine.width) : 0.f;
    const WipeTower::box_coordinates actual_wipe_box = round_wipe_wall_gap ? actual_serpentine_wipe_box(cleaning_box, wipe_line_width) : cleaning_box;
    WipeTower::box_coordinates wipe_wall_box = round_wipe_wall_gap ?
        expand_wipe_box(actual_wipe_box, wipe_wall_x_outset, wipe_wall_bottom_outset, wipe_wall_top_outset) :
        cleaning_box;

    if (pre_flush && round_wipe_wall_gap) {
        // Enclose the actual mixed-width footprint. The original wall reserves
        // one full fine width per side; its center lies half a width outside.
        const float first_x = pre_flush_position(*pre_flush, {pre_flush->min_x, 0.}, pre_flush_origin_y).x();
        const float last_x = pre_flush_position(*pre_flush, {pre_flush->max_x, 0.}, pre_flush_origin_y).x();
        const WipeTower::box_coordinates footprint(
            Vec2f(std::min(first_x, last_x), pre_flush_origin_y),
            std::abs(last_x - first_x), float(pre_flush->depth));
        wipe_wall_box = expand_wipe_box(footprint, 0.5f * wipe_line_width,
                                       std::max(0.f, wipe_wall_bottom_outset - 0.5f * wipe_line_width),
                                       std::max(0.f, wipe_wall_top_outset - 0.5f * wipe_line_width));
    }
    WipeTower::box_coordinates toolchange_wipe_box = cleaning_box;

	WipeTowerWriterCreality writer(m_layer_height, perimeter_width, m_gcode_flavor, m_filpar);
    writer.prefix(";will_change_tool\n");
	writer.set_extrusion_flow(extrusion_flow())
		.set_z(m_z_pos)
		.set_initial_tool(m_current_tool)
        .set_y_shift(m_y_shift + (tool!=(unsigned int)(-1) && (m_current_shape == SHAPE_REVERSED) ? m_layer_info->depth - m_layer_info->toolchanges_depth(): 0.f))
		.append(";--------------------\n"
				"; CP TOOLCHANGE START\n")
		.comment_with_value(" toolchange #", m_num_tool_changes + 1); // the number is zero-based

    if (tool != (unsigned)(-1)){
        writer.append(std::string("; material : " + (m_current_tool < m_filpar.size() ? m_filpar[m_current_tool].material : "(NONE)") + " -> " + m_filpar[tool].material + "\n").c_str())
            .append(";--------------------\n");
        //writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
    }

    writer.speed_override_backup();
	writer.speed_override(100);

	//Vec2f initial_position = cleaning_box.ld + Vec2f(0.f, m_depth_traversed);
    //writer.set_initial_position(initial_position, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);

    //writer.travel(cleaning_box.ld);

    // Ram the hot material out of the melt zone, retract the filament into the cooling tubes and let it cool.
    if (tool != (unsigned int)-1){ 			// This is not the last change.
        Vec2f initial_position = pre_flush ?
            adjust_corner_rib_entry(pre_flush_position(*pre_flush, pre_flush->start, pre_flush_origin_y), cleaning_box, tool) :
            get_next_pos(cleaning_box, wipe_length, tool);
        writer.set_initial_position(initial_position, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);
        writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
        if (change && change->idle_purge_event != size_t(-1)) {
            writer.append((";IDLE_TOWER_CHANGE: " + std::to_string(change->idle_purge_event) + " " +
                std::to_string(old_tool) + " " + std::to_string(tool) + " " +
                float_to_string_decimal_point(m_filpar[tool].idle_purge_minutes) + " " +
                float_to_string_decimal_point(m_filpar[tool].idle_purge_volume) + "\n").c_str());
            if (pre_flush && change->timed_purge_volume > 0.f)
                writer.append((";TOWER_PURGE_VOLUME: " + float_to_string_decimal_point(change->wipe_volume) +
                    " TIME: " + float_to_string_decimal_point(change->timed_purge_volume) +
                    " ACTUAL: " + float_to_string_decimal_point(pre_flush->extruded_volume) + "\n").c_str());
            if (change->idle_purge_volume > 0.f)
                writer.append((";IDLE_TOWER_PURGE_VOLUME: " + std::to_string(change->idle_purge_volume) + "\n").c_str());
        }
        toolchange_Unload(writer, cleaning_box, m_filpar[m_current_tool].material,
                          is_first_layer() ? m_filpar[tool].first_layer_temperature : m_filpar[tool].temperature);
        const Vec2f entry_reference_pos = writer.pos();
        const float purge_width = toolchange_wipe_box.rd.x() - toolchange_wipe_box.ld.x();
        const float purge_start_offset = WipeTowerStart::offset(purge_width, m_start_offset, WT_EPSILON);
        const bool left_to_right = std::abs(entry_reference_pos.x() - toolchange_wipe_box.ld.x()) <=
                                   std::abs(entry_reference_pos.x() - toolchange_wipe_box.rd.x());
        const float purge_direction = left_to_right ? 1.f : -1.f;
        const float purge_start_base_x = left_to_right ? toolchange_wipe_box.ld.x() : toolchange_wipe_box.rd.x();
        const float purge_start_x = purge_start_base_x + purge_direction * purge_start_offset;
        float purge_start_y = entry_reference_pos.y();
        if (m_toolchange_at_start && purge_width > WT_EPSILON) {
            const float bottom_y = toolchange_wipe_box.ld.y();
            const float top_y = toolchange_wipe_box.lu.y();
            if (top_y - bottom_y > WT_EPSILON) {
                const float inner_top_y = std::max(bottom_y, top_y - wipe_line_width);
                const bool top_to_bottom = std::abs(entry_reference_pos.y() - top_y) <
                                           std::abs(entry_reference_pos.y() - bottom_y);
                purge_start_y = top_to_bottom ? inner_top_y : bottom_y;
            } else {
                purge_start_y = bottom_y;
            }
        }

        Vec2f purge_start_pos(purge_start_x, purge_start_y);
        Vec2f purge_start_pos_zero = purge_start_pos;
        purge_start_pos_zero.x() -= purge_direction * purge_start_offset;
        if (pre_flush) {
            purge_start_pos = pre_flush_position(*pre_flush, pre_flush->start, pre_flush_origin_y);
            auto zero_offset_start = pre_flush->start;
            zero_offset_start.x = pre_flush->coarse.left;
            purge_start_pos_zero = pre_flush_position(*pre_flush, zero_offset_start, pre_flush_origin_y);
        }
        toolchange_Change(writer, tool, m_filpar[tool].material, purge_start_pos_zero, purge_start_pos); // Change the tool, set a speed override for soluble and flex materials.

        if (change && change->idle_purge_event != size_t(-1))
            writer.append(";IDLE_TOWER_PURGE_BEGIN\n");
        //writer.travel(writer.x(), writer.y()-perimeter_width); // cooling and loading were done a bit down the road

        if (perimeter_width != perimeter_width_for_tool(old_tool))
            writer.change_analyzer_line_width(perimeter_width);
        purge_begin = writer.extrusions().size();
        if (pre_flush)
            toolchange_WipePreFlush(writer, *pre_flush, pre_flush_origin_y);
        else
            toolchange_Wipe(writer, toolchange_wipe_box, wipe_volume, false);

        writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");
        ++ m_num_tool_changes;
    } else {
        writer.set_initial_position(cleaning_box.ld);
        toolchange_Unload(writer, cleaning_box, m_filpar[m_current_tool].material, m_filpar[m_current_tool].temperature);
    }

    //m_depth_traversed += wipe_area;

    if (tool != (unsigned) (-1)) {
        block->cur_depth += planned_depth;
        block->last_filament_change_id = tool;
    }

	writer.speed_override_restore();
    writer.feedrate(m_travel_speed * 60.f)
          .flush_planner_queue()
          .reset_extruder()
          .append("; CP TOOLCHANGE END\n"
                  ";----------------\n"
                  "\n\n");

    // Ask our writer about how much material was consumed:
    if (m_current_tool < m_used_filament_length.size())
        add_used_filament(m_current_tool, writer.get_and_reset_used_filament_length());

    WipeTower::ToolChangeResult result = construct_tcr(writer, false, old_tool, false, purge_volume, true);
    result.idle_purge_volume = change ? change->idle_purge_volume : 0.f;
    if (pre_flush && change->timed_purge_volume > 0.f)
        result.purge_row_completion_volume = float(std::max(0., pre_flush->extruded_volume - change->wipe_volume));
    result.filament_change_topology = std::move(change_topology);
    if (tool != unsigned(-1))
        result.purge_extrusions = std::make_pair(purge_begin, result.extrusions.size());
    if (tool != (unsigned)(-1) && round_wipe_wall_gap) {
        auto rotated_point = [&writer](const Vec2f &pt) { return writer.point_rotated(pt); };
        result.wipe_tower_inner_wall_box_valid = true;
        result.wipe_tower_inner_wall_box[0] = rotated_point(wipe_wall_box.ld);
        result.wipe_tower_inner_wall_box[1] = rotated_point(wipe_wall_box.rd);
        result.wipe_tower_inner_wall_box[2] = rotated_point(wipe_wall_box.ru);
        result.wipe_tower_inner_wall_box[3] = rotated_point(wipe_wall_box.lu);
        const WipeWallEntry wall_entry = wipe_wall_entry_from_gap_points(wipe_wall_box, m_wall_skip_points);
        result.wipe_tower_inner_wall_start_pos_valid = wall_entry.valid;
        result.wipe_tower_inner_wall_start_pos = rotated_point(wall_entry.entry);
        result.wipe_tower_inner_wall_approach_pos_valid = wall_entry.valid;
        result.wipe_tower_inner_wall_approach_pos = rotated_point(wall_entry.approach);
    }
    return result;
}


// Ram the hot material out of the melt zone, retract the filament into the cooling tubes and let it cool.
void WipeTowerCreality::toolchange_Unload(
	WipeTowerWriterCreality &writer,
	const WipeTower::box_coordinates 	&cleaning_box,
	const std::string&		 current_material,
	const int 				 new_temperature)
{
#if 0
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
	float xl = cleaning_box.ld.x() + 1.f * perimeter_width;
	float xr = cleaning_box.rd.x() - 1.f * perimeter_width;

    const float line_width = perimeter_width * m_filpar[m_current_tool].ramming_line_width_multiplicator;       // desired ramming line thickness
	const float y_step = line_width * m_filpar[m_current_tool].ramming_step_multiplicator * m_extra_spacing; // spacing between lines in mm

    const Vec2f ramming_start_pos = Vec2f(xl, cleaning_box.ld.y() + m_depth_traversed + y_step/2.f);

    writer.append("; CP TOOLCHANGE UNLOAD\n")
        .change_analyzer_line_width(line_width);

	unsigned i = 0;										// iterates through ramming_speed
	m_left_to_right = true;								// current direction of ramming
	float remaining = xr - xl ;							// keeps track of distance to the next turnaround
	float e_done = 0;									// measures E move done from each segment

    writer.set_position(ramming_start_pos);

	Vec2f end_of_ramming(writer.x(),writer.y());
    writer.change_analyzer_line_width(perimeter_width);   // so the next lines are not affected by ramming_line_width_multiplier

    // Retraction:
    float old_x = writer.x();
    float turning_point = (!m_left_to_right ? xl : xr );
    // Wipe tower should only change temperature with single extruder MM. Otherwise, all temperatures should
    // be already set and there is no need to change anything. Also, the temperature could be changed
    // for wrong extruder.
    {
        if (new_temperature != 0 && (new_temperature != m_old_temperature || is_first_layer()) ) { 	// Set the extruder temperature, but don't wait.
            // If the required temperature is the same as last time, don't emit the M104 again (if user adjusted the value, it would be reset)
            // However, always change temperatures on the first layer (this is to avoid issues with priming lines turned off).
            writer.set_extruder_temp(new_temperature, false);
            m_old_temperature = new_temperature;
        }
    }

    // this is to align ramming and future wiping extrusions, so the future y-steps can be uniform from the start:
    // the perimeter_width will later be subtracted, it is there to not load while moving over just extruded material
    Vec2f pos = Vec2f(end_of_ramming.x(), end_of_ramming.y() + (y_step/m_extra_spacing-perimeter_width) / 2.f + perimeter_width);
    writer.set_position(pos);

    writer.resume_preview()
          .flush_planner_queue();
#endif
}

// Change the tool, set a speed override for soluble and flex materials.
void WipeTowerCreality::toolchange_Change(
	WipeTowerWriterCreality &writer,
    const size_t 	new_tool,
    const std::string&  new_material,
    const Vec2f&        purge_start_pos_zero,
    const Vec2f&        purge_start_pos)
{
#if ORCA_CHECK_GCODE_PLACEHOLDERS
    writer.append("; CP TOOLCHANGE CHANGE \n");
#endif
    // Ask the writer about how much of the old filament we consumed:
    if (m_current_tool < m_used_filament_length.size())
        add_used_filament(m_current_tool, writer.get_and_reset_used_filament_length());

    auto append_forced_travel = [&writer](const Vec2f& pos, float feedrate) {
        writer.set_position(pos);
        const Vec2f current_pos = writer.pos_rotated();
        writer
            .set_feedrate(feedrate) // see https://github.com/prusa3d/PrusaSlicer/issues/5483
            .append(std::string("G1 X") + Slic3r::float_to_string_decimal_point(current_pos.x()) + " Y" +
                    Slic3r::float_to_string_decimal_point(current_pos.y()) + " F" +
                    Slic3r::float_to_string_decimal_point(feedrate) + WipeTower::never_skip_tag() + "\n");
    };

    writer.append("[time_flush_toolchange_gcode]\n");
    if (!m_toolchange_at_start) {
        // These placeholders are substituted by the actual gcodes when the gcode is generated.
        writer.append("[time_flush_tower_gcode]\n");
        writer.append("[change_filament_gcode]\n");
        writer.relative_zhop(0.4f + m_z_offset, 1200.0f, "relative_zhop_up_for_firmware G0");
        writer.append("[move_around_wipe_tower]\n");
        append_forced_travel(purge_start_pos, m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
    } else {
        // Travel to the zero-offset purge start while lifted, then change filament at tower height.
        writer.append("[in_tower_lift_gcode]\n");
        writer.append("[time_flush_tower_gcode]\n");
        append_forced_travel(purge_start_pos_zero, m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
        writer.append("[change_filament_gcode]\n");
        append_forced_travel(purge_start_pos, 6000.f);
    }

    writer.append("[time_flush_toolchange_end_gcode]\n");
    writer.append("[deretraction_from_wipe_tower_generator]");

     // Orca TODO: handle multi extruders
    // The toolchange Tn command will be inserted later, only in case that the user does
    // not provide a custom toolchange gcode.
	writer.set_tool(new_tool); // This outputs nothing, the writer just needs to know the tool has changed.
    // writer.append("[filament_start_gcode]\n");


	writer.flush_planner_queue();
	m_current_tool = new_tool;
}

// Execute the exact segments used to reserve this toolchange's region.
void WipeTowerCreality::toolchange_WipePreFlush(WipeTowerWriterCreality& writer,
                                             const wipe_tower_pre_flush::Layout& layout, float origin_y)
{
    const auto& filament = m_filpar[m_current_tool];
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
    const float retract_speed = filament.retract_speed * 60.f;
    const float target_speed = is_first_layer() || (m_num_tool_changes <= 1 && m_no_sparse_layers) ?
        m_first_layer_speed * 60.f : std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
    const float coarse_fixed_speed = filament.pre_flush_max_e_speed > 0.f
        ? std::min(target_speed, 60.f * filament.pre_flush_max_e_speed / float(layout.coarse.e_per_mm))
        : 0.f;
    float wipe_speed = 0.33f * target_speed;
    float fine_wipe_speed = 0.f;
    Vec2f last_from = writer.pos();
    bool first_move = true;
    bool previous_coarse = false;
    writer.append("; CP TOOLCHANGE WIPE\n");

    if (layout.prefix_move_count > 0)
        writer.append("; CP IDLE PURGE START\n");
    size_t move_index = 0;
    for (const auto& move : layout.moves) {
        if (layout.prefix_move_count > 0 && move_index == layout.prefix_move_count) {
            writer.append("; CP IDLE PURGE END\n; CP NORMAL WIPE START\n");
            // Continue from the same point and preserve the coarse/fine phase
            // and speed ramp. This marker changes accounting only.
        }
        ++move_index;
        const bool entering_fine = !first_move && previous_coarse && !move.coarse && coarse_fixed_speed > 0.f;
        if (first_move || previous_coarse != move.coarse)
            writer.append(move.coarse ? "; CP PRE-FLUSH COARSE\n" : "; CP PRE-FLUSH FINE\n");
        previous_coarse = move.coarse;
        const Vec2f from = pre_flush_position(layout, move.from, origin_y);
        const Vec2f to = pre_flush_position(layout, move.to, origin_y);
        const float length = (to - from).norm();
        if (length <= 0.f)
            continue;
        const float e_per_mm = float(move.filament_length) / length;
        writer.set_extrusion_flow(e_per_mm).change_analyzer_line_width(float(move.width));
        if (wipe_speed < 0.34f * target_speed)
            wipe_speed = 0.375f * target_speed;
        else if (wipe_speed < 0.377f * target_speed)
            wipe_speed = 0.458f * target_speed;
        else if (wipe_speed < 0.46f * target_speed)
            wipe_speed = 0.875f * target_speed;
        else
            wipe_speed = std::min(target_speed, wipe_speed + 50.f);
        // Re-evaluate the E limit even when the requested feedrate is unchanged.
        const float speed = std::min(wipe_speed, 60.f * filament.max_e_speed / e_per_mm);
        float print_speed = move.coarse && coarse_fixed_speed > 0.f ? coarse_fixed_speed : speed;
        if (!move.coarse && (entering_fine || fine_wipe_speed > 0.f)) {
            // Restart only fine extrusion; keep the original ramp for positioning travel.
            if (entering_fine)
                fine_wipe_speed = coarse_fixed_speed;
            else if (fine_wipe_speed < 0.34f * target_speed)
                fine_wipe_speed = 0.375f * target_speed;
            else if (fine_wipe_speed < 0.377f * target_speed)
                fine_wipe_speed = 0.458f * target_speed;
            else if (fine_wipe_speed < 0.46f * target_speed)
                fine_wipe_speed = 0.875f * target_speed;
            else
                fine_wipe_speed = std::min(target_speed, fine_wipe_speed + 50.f);
            print_speed = std::min(fine_wipe_speed, 60.f * filament.max_e_speed / e_per_mm);
        }
        if ((writer.pos() - from).squaredNorm() > WT_EPSILON * WT_EPSILON)
            writer.travel(from, speed);

        if (first_move && m_start_ironing_type == PrimeTowerStartIroningType::ptsiReciprocating) {
            // Split, rather than duplicate, the first extrusion segment.
            const auto stroke = WipeTowerStart::ironing(length, float(layout.start.x - layout.coarse.left));
            const float entry_length = stroke.forward;
            const Vec2f direction = (to - from) / length;
            const Vec2f entry_to = from + direction * entry_length;
            const float entry_e = float(move.filament_length * (entry_length / length));
            writer.extrude_explicit(entry_to.x(), entry_to.y(), entry_e, print_speed, true);
            last_from = from;
            if (filament.retract_length > WT_EPSILON) {
                writer.retract(filament.retract_length, retract_speed);
                writer.travel(from - direction * stroke.behind, retract_speed * 0.25f);
                writer.travel(entry_to, retract_speed * 0.10f);
                writer.retract(-filament.retract_length, retract_speed);
            }
            if (length > entry_length) {
                last_from = entry_to;
                writer.extrude_explicit(to.x(), to.y(), float(move.filament_length) - entry_e, print_speed, true);
            }
        } else {
            last_from = from;
            writer.extrude_explicit(to.x(), to.y(), float(move.filament_length), print_speed, true);
        }
        first_move = false;
    }

    Vec2f wipe_target = writer.pos();
    const Vec2f direction = last_from - writer.pos();
    const float length = direction.norm();
    if (length > WT_EPSILON)
        wipe_target = last_from;
    writer.add_wipe_group(writer.pos(), wipe_target);
    writer.append(";wipe_finish_path\n").set_feedrate(retract_speed);
    if (layout.prefix_move_count == layout.moves.size() && layout.prefix_move_count > 0)
        writer.append("; CP IDLE PURGE END\n");
    m_left_to_right = ((m_cur_layer_id + 3) % 4 >= 2);
    if (m_layer_info != m_plan.end() && !m_layer_info->tool_changes.empty() &&
        m_current_tool != m_layer_info->tool_changes.back().new_tool)
        m_left_to_right = !m_left_to_right;
    writer.set_extrusion_flow(extrusion_flow()).change_analyzer_line_width(perimeter_width);
}

// Wipe the newly loaded filament until the end of the assigned wipe area.
void WipeTowerCreality::toolchange_Wipe(
	WipeTowerWriterCreality &writer,
	const WipeTower::box_coordinates  &cleaning_box,
	float wipe_volume,
    bool round_wipe_wall)
{
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
    // Increase flow on first layer, slow down print.
    writer.set_extrusion_flow(extrusion_flow() * (is_first_layer() ? 1.18f : 1.f)).append("; CP TOOLCHANGE WIPE\n");
    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;

    bool  first_layer = is_first_layer();
    const float line_width = purge_lines().width(perimeter_width, first_layer);
    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_width(m_current_tool, m_layer_height, line_width));
        writer.change_analyzer_line_width(line_width);
    }

    const float target_speed = first_layer || (m_num_tool_changes <= 1 && m_no_sparse_layers) ?
                                   m_first_layer_speed * 60.f :
                                   std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
    float wipe_speed = 0.33f * target_speed;

    m_left_to_right = ((m_cur_layer_id + 3) % 4 >= 2);

    const WipeTower::box_coordinates wipe_box = round_wipe_wall ? shrink_wipe_box(cleaning_box, line_width) : cleaning_box;

    const float wipe_width  = wipe_box.rd.x() - wipe_box.ld.x();
    const float wipe_height = wipe_box.lu.y() - wipe_box.ld.y();
    const float purge_start_offset = WipeTowerStart::offset(wipe_width, m_start_offset, WT_EPSILON);
    auto purge_start_pos = [&](bool left_to_right, float y) {
        const float dir = left_to_right ? 1.f : -1.f;
        return Vec2f((left_to_right ? wipe_box.ld.x() : wipe_box.rd.x()) + dir * purge_start_offset, y);
    };
    Vec2f last_wipe_extrude_from = writer.pos();
    bool  has_last_wipe_extrude = false;
    auto emit_reciprocating_ironing = [&](bool left_to_right, float y) {
        const auto stroke = WipeTowerStart::ironing(wipe_width - purge_start_offset, purge_start_offset);
        if (stroke.forward <= WT_EPSILON)
            return;

        const float dir = left_to_right ? 1.f : -1.f;
        const Vec2f entry_from = purge_start_pos(left_to_right, y);
        const Vec2f entry_to(entry_from.x() + dir * stroke.forward, y);
        writer.travel(entry_from, wipe_speed);
        writer.extrude(entry_to, wipe_speed);

        if (retract_length > WT_EPSILON) {
            writer.retract(retract_length, retract_speed);
            writer.travel(Vec2f(entry_from.x() - dir * stroke.behind, y), retract_speed * 0.25f);
            writer.travel(entry_to, retract_speed * 0.10f);
            writer.retract(-retract_length, retract_speed);
        }
    };

    if (wipe_width > WT_EPSILON && wipe_height > WT_EPSILON) {
        const float bottom_y    = wipe_box.ld.y();
        const float top_y       = wipe_box.lu.y();
        const float inner_top_y = std::max(bottom_y, top_y - line_width);
        const bool  top_to_bottom = std::abs(writer.y() - top_y) < std::abs(writer.y() - bottom_y);
        const float first_y     = top_to_bottom ? inner_top_y : bottom_y;
        const float last_y      = top_to_bottom ? bottom_y : inner_top_y;
        float y = first_y;
        const float y_step = purge_lines().pitch(top_to_bottom ? -line_width : line_width, first_layer);
        bool  left_to_right = std::abs(writer.x() - wipe_box.ld.x()) <= std::abs(writer.x() - wipe_box.rd.x());

        if (m_start_ironing_type == PrimeTowerStartIroningType::ptsiReciprocating)
            emit_reciprocating_ironing(left_to_right, y);
        else {
            const Vec2f first_wipe_start = purge_start_pos(left_to_right, y);
            if ((writer.pos() - first_wipe_start).squaredNorm() > WT_EPSILON * WT_EPSILON)
                writer.travel(first_wipe_start, wipe_speed);
        }
        while (true) {
            if (wipe_speed < 0.34f * target_speed)
                wipe_speed = 0.375f * target_speed;
            else if (wipe_speed < 0.377f * target_speed)
                wipe_speed = 0.458f * target_speed;
            else if (wipe_speed < 0.46f * target_speed)
                wipe_speed = 0.875f * target_speed;
            else
                wipe_speed = std::min(target_speed, wipe_speed + 50.f);

            last_wipe_extrude_from = writer.pos();
            has_last_wipe_extrude = true;
            writer.extrude(Vec2f(left_to_right ? wipe_box.rd.x() : wipe_box.ld.x(), y), wipe_speed);

            const float next_y = y + y_step;
            if (top_to_bottom ? next_y < last_y - WT_EPSILON : next_y > last_y + WT_EPSILON)
                break;
            y = top_to_bottom ? std::max(next_y, last_y) : std::min(next_y, last_y);
            writer.extrude(Vec2f(writer.x(), y), wipe_speed);
            left_to_right = !left_to_right;
        }
    } else if (wipe_width > WT_EPSILON) {
        const bool left_to_right = std::abs(writer.x() - wipe_box.ld.x()) <= std::abs(writer.x() - wipe_box.rd.x());
        if (m_start_ironing_type == PrimeTowerStartIroningType::ptsiReciprocating)
            emit_reciprocating_ironing(left_to_right, wipe_box.ld.y());
        else {
            const Vec2f first_wipe_start = purge_start_pos(left_to_right, wipe_box.ld.y());
            if ((writer.pos() - first_wipe_start).squaredNorm() > WT_EPSILON * WT_EPSILON)
                writer.travel(first_wipe_start, wipe_speed);
        }
        last_wipe_extrude_from = writer.pos();
        has_last_wipe_extrude = true;
        writer.extrude(left_to_right ? wipe_box.rd : wipe_box.ld, wipe_speed);
    }
    // We may be going back to the model - wipe the nozzle. If this is followed
    //擦拭完去打产品（擦拭-抬升-产品）
    //writer.add_wipe_point(writer.x(), writer.y()).add_wipe_point(!m_left_to_right ? m_wipe_tower_width : 0.f, writer.y());
    //擦拭完继续填充擦拭塔下一个block（擦拭-空走-继续填充下一block）  暂时不加  否则跳转不对
    Vec2f wipe_target = writer.pos();
    if (has_last_wipe_extrude) {
        const Vec2f wipe_dir = last_wipe_extrude_from - writer.pos();
        const float wipe_len = wipe_dir.norm();
        if (wipe_len > WT_EPSILON)
            wipe_target = last_wipe_extrude_from;
    }
    writer.add_wipe_group(writer.pos(), wipe_target);
    writer.append(";wipe_finish_path\n");
    writer.set_feedrate(retract_speed);

    if (m_layer_info != m_plan.end() && !m_layer_info->tool_changes.empty() &&
        m_current_tool != m_layer_info->tool_changes.back().new_tool)
        m_left_to_right = !m_left_to_right;

    writer.set_extrusion_flow(extrusion_flow()); // Reset the extrusion flow.
    if (!first_layer) {
        writer.change_analyzer_line_width(perimeter_width);
    }
}

// BBS
WipeTower::box_coordinates WipeTowerCreality::align_perimeter(const WipeTower::box_coordinates& perimeter_box)
{
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
    WipeTower::box_coordinates aligned_box = perimeter_box;

    float spacing = m_extra_spacing * perimeter_width;
    float up      = perimeter_box.lu(1) - perimeter_width;
    up            = align_ceil(up, spacing);
    up += perimeter_width;
    up = std::min(up, m_wipe_tower_depth);

    float down = perimeter_box.ld(1) - perimeter_width;
    down       = align_floor(down, spacing);
    down += perimeter_width;
    down = std::max(down, -m_y_shift);

    aligned_box.lu(1) = aligned_box.ru(1) = up;
    aligned_box.ld(1) = aligned_box.rd(1) = down;

    return aligned_box;
}

namespace {
enum class ConePoint { Corner, Arc, ArcEnd };

std::vector<std::pair<Vec2f, ConePoint>> cone_points(const Vec2f &lo, const Vec2f &hi,
    float width, float height, float depth, float angle, double z)
{
    const Vec2f lu(lo.x(), hi.y()), rd(hi.x(), lo.y());
    const Vec2f center = (lu + rd) / 2.;
    const double half_depth = 0.5 * (hi.y() - lo.y());
    const double r = std::tan(Geometry::deg2rad(angle / 2.f)) * (height - z);
    std::vector<std::pair<Vec2f, ConePoint>> pts{{hi, ConePoint::Corner}};
    if (r > half_depth + 0.01) {
        const auto [radius, support_scale] = WipeTower2::get_wipe_tower_cone_base(width, height, depth, angle);
        const double start = std::asin(half_depth / r);
        for (double alpha = start; alpha < M_PI - start + 0.001; alpha += (M_PI - 2 * start) / 40.)
            pts.emplace_back(Vec2f(center.x() + r * std::cos(alpha) / support_scale, center.y() + r * std::sin(alpha)), ConePoint::Arc);
        pts.back().second = ConePoint::ArcEnd;
    }
    pts.emplace_back(lu, ConePoint::Corner);
    pts.emplace_back(lo, ConePoint::Corner);
    for (int i = int(pts.size()) - 3; i > 0; --i)
        pts.emplace_back(Vec2f(pts[i].first.x(), 2 * center.y() - pts[i].first.y()), i == 1 ? ConePoint::ArcEnd : ConePoint::Arc);
    pts.emplace_back(rd, ConePoint::Corner);
    return pts;
}
} // namespace

Polygon WipeTowerCone::contour(const Vec2f &lo, const Vec2f &hi, float width, float height, float depth, float angle, double z)
{
    Polygon poly;
    for (const auto &pt : cone_points(lo, hi, width, height, depth, angle, z))
        poly.points.push_back(Point::new_scale(pt.first));
    return poly;
}

WipeTower::ToolChangeResult WipeTowerCreality::finish_layer(bool extrude_perimeter, bool extruder_fill)
{
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
	assert(! this->layer_finished());
    m_current_layer_finished = true;

    size_t old_tool = m_current_tool;

	WipeTowerWriterCreality writer(m_layer_height, perimeter_width, m_gcode_flavor, m_filpar);
	writer.set_extrusion_flow(extrusion_flow())
		.set_z(m_z_pos)
		.set_initial_tool(m_current_tool)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));


	// Slow down on the 1st layer.
    // If spare layers are excluded -> if 1 or less toolchange has been done, it must be still the first layer, too. So slow down.
    bool first_layer = is_first_layer() || (m_num_tool_changes <= 1 && m_no_sparse_layers);
    float                      feedrate      = first_layer ? m_first_layer_speed * 60.f : std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);
    float current_depth = m_layer_info->depth - m_layer_info->toolchanges_depth();
    WipeTower::box_coordinates fill_box(Vec2f(perimeter_width, m_layer_info->depth-(current_depth-perimeter_width)),
                             m_wipe_tower_width - 2 * perimeter_width, current_depth-perimeter_width);


    writer.set_initial_position((m_left_to_right ? fill_box.ru : fill_box.lu), m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);

    bool toolchanges_on_layer = m_layer_info->toolchanges_depth() > WT_EPSILON;
    const WipeTower::box_coordinates fill_wall_box = expand_wipe_block_box(fill_box, perimeter_width);
    WipeTower::box_coordinates wt_box(Vec2f(0.f, (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f)),
                        m_wipe_tower_width, m_layer_info->depth + m_layout_width);
    // Keep the public tower wall on the nominal tower boundary so it touches the inner wipe-block wall.

    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;
    // inner perimeter of the sparse section, if there is space for it:
    if (fill_wall_box.ru.y() - fill_wall_box.rd.y() > perimeter_width - WT_EPSILON)
        writer.rectangle_fill_box(fill_wall_box.ld, fill_wall_box.rd.x() - fill_wall_box.ld.x(), fill_wall_box.ru.y() - fill_wall_box.rd.y(), retract_length,
                                  retract_speed, feedrate);

    // we are in one of the corners, travel to ld along the perimeter:
    if (std::abs(writer.x() - fill_box.ld.x()) > EPSILON) writer.travel(fill_box.ld.x(),writer.y());
    if (std::abs(writer.y() - fill_box.ld.y()) > EPSILON) writer.travel(writer.x(),fill_box.ld.y());

    // Extrude infill to support the material to be printed above.
    const float dy = (fill_box.lu.y() - fill_box.ld.y() - perimeter_width);
    float left = fill_box.lu.x() + 2 * perimeter_width;
    float right = fill_box.ru.x() - 2 * perimeter_width;
    //if (extruder_fill && dy > perimeter_width)
    if ( dy > perimeter_width)
    {
        writer.travel(fill_box.ld + Vec2f(perimeter_width * 2, 0.f))
              .append(";--------------------\n"
                      "; CP EMPTY GRID START\n")
              .comment_with_value(wipe_tower_layer_change_tag, m_num_layer_changes + 1);

        // Is there a soluble filament wiped/rammed at the next layer?
        // If so, the infill should not be sparse.
        bool solid_infill = m_layer_info+1 == m_plan.end()
                          ? false
                          : std::any_of((m_layer_info+1)->tool_changes.begin(),
                                        (m_layer_info+1)->tool_changes.end(),
                                   [this](const WipeTowerInfo::ToolChange& tch) {
                                       return m_filpar[tch.new_tool].is_soluble
                                           || m_filpar[tch.old_tool].is_soluble;
                                   });
        solid_infill |= first_layer && m_adhesion;

        if (solid_infill) {
            float sparse_factor = 1.5f; // 1=solid, 2=every other line, etc.
            if (first_layer) { // the infill should touch perimeters
                left  -= perimeter_width;
                right += perimeter_width;
                sparse_factor = 1.f;
            }
            float y = fill_box.ld.y() + perimeter_width;
            int n = dy / (perimeter_width * sparse_factor);
            float spacing = n > 1 ? (dy-perimeter_width)/(n-1) : 0.f;
            int i=0;
            for (i=0; i<n; ++i) {
                writer.extrude(writer.x(), y, feedrate)
                      .extrude(i%2 ? left : right, y);
                y = y + spacing;
            }
            writer.extrude(writer.x(), fill_box.lu.y());
        } else {
            // Extrude an inverse U at the left of the region and the sparse infill.
            writer.extrude(fill_box.lu + Vec2f(perimeter_width * 2, 0.f), feedrate);

            const int n = 1+int((right-left)/sparse_grid_spacing());
            const float dx = (right-left)/n;
            for (int i=1;i<=n;++i) {
                float x=left+dx*i;
                writer.travel(x,writer.y());
                writer.extrude(x,i%2 ? fill_box.rd.y() : fill_box.ru.y());
            }
        }

        writer.append("; CP EMPTY GRID END\n"
                      ";------------------\n\n\n\n\n\n\n");
    }

    // outer perimeter (always):
    /* WipeTower::box_coordinates wt_box(Vec2f(0.f, (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f)),
                                      m_wipe_tower_width, m_layer_info->depth + m_layout_width);
    wt_box = this->align_perimeter(wt_box);
    if (extrude_perimeter) {
        writer.rectangle(wt_box, feedrate);
    }*/

    const auto brim = WipeTowerBrim::make_layout(m_wipe_tower_brim_width, perimeter_width, m_layer_height);
    const float spacing = brim.spacing;

    // This block creates the stabilization cone.
    // First define a lambda to draw the rectangle with stabilization.
    auto supported_rectangle = [this, &writer, spacing](const WipeTower::box_coordinates& wt_box, double feedrate, bool infill_cone) -> Polygon {
        const double z = m_no_sparse_layers ? (m_current_height + m_layer_info->height) : m_layer_info->z;
        const Vec2f center = (wt_box.lu + wt_box.rd) / 2.;
        const auto pts = cone_points(wt_box.ld, wt_box.ru, m_wipe_tower_width, m_wipe_tower_height,
                                     m_wipe_tower_depth, m_wipe_tower_cone_angle, z);

        // Create a Polygon from the points.
        Polygon poly;
        for (const auto& [pt, tag] : pts)
            poly.points.push_back(Point::new_scale(pt));

        // Prepare polygons to be filled by infill.
        Polylines polylines;
        if (infill_cone && m_wipe_tower_width > 2*spacing && m_wipe_tower_depth > 2*spacing) {
            ExPolygons infill_areas;
            ExPolygon wt_contour(poly);
            Polygon wt_rectangle(Points{Point::new_scale(wt_box.ld), Point::new_scale(wt_box.rd), Point::new_scale(wt_box.ru), Point::new_scale(wt_box.lu)});
            wt_rectangle = offset(wt_rectangle, scale_(-spacing/2.)).front();
            wt_contour = offset_ex(wt_contour, scale_(-spacing/2.)).front();
            infill_areas = diff_ex(wt_contour, wt_rectangle);
            if (infill_areas.size() == 2) {
                ExPolygon& bottom_expoly = infill_areas.front().contour.points.front().y() < infill_areas.back().contour.points.front().y() ? infill_areas[0] : infill_areas[1];
                std::unique_ptr<Fill> filler(Fill::new_from_type(ipMonotonicLine));
                filler->angle = Geometry::deg2rad(45.f);
                filler->spacing = spacing;
                FillParams params;
                params.density = 1.f;
                Surface surface(stBottom, bottom_expoly);
                filler->bounding_box = get_extents(bottom_expoly);
                polylines = filler->fill_surface(&surface, params);
                if (! polylines.empty()) {
                    if (polylines.front().points.front().x() > polylines.back().points.back().x()) {
                        std::reverse(polylines.begin(), polylines.end());
                        for (Polyline& p : polylines)
                            p.reverse();
                    }
                }
            }
        }

        // Find the closest corner and travel to it.
        int start_i = 0;
        double min_dist = std::numeric_limits<double>::max();
        for (int i=0; i<int(pts.size()); ++i) {
            if (pts[i].second == ConePoint::Corner) {
                double dist = (pts[i].first - Vec2f(writer.x(), writer.y())).squaredNorm();
                if (dist < min_dist) {
                    min_dist = dist;
                    start_i = i;
                }
            }
        }
        writer.travel(pts[start_i].first);

        // Now actually extrude the boundary (and possibly infill):
        int i = start_i+1 == int(pts.size()) ? 0 : start_i + 1;
        while (i != start_i) {
            writer.extrude(pts[i].first, feedrate);
            if (pts[i].second == ConePoint::ArcEnd) {
                // Extrude the infill.
                if (! polylines.empty()) {
                    // Extrude the infill and travel back to where we were.
                    bool mirror = ((pts[i].first.y() - center.y()) * (unscale(polylines.front().points.front()).y() - center.y())) < 0.;
                    for (const Polyline& line : polylines) {
                        writer.travel(center - (mirror ? 1.f : -1.f) * (unscale(line.points.front()).cast<float>() - center));
                        for (size_t i=0; i<line.points.size(); ++i)
                            writer.extrude(center - (mirror ? 1.f : -1.f) * (unscale(line.points[i]).cast<float>() - center));
                    }
                    writer.travel(pts[i].first);
                }
            }
            if (++i == int(pts.size()))
                i = 0;
        }
        writer.extrude(pts[start_i].first, feedrate);
        return poly;
    };

    auto chamfer = [this, &writer, spacing, first_layer, &brim](const WipeTower::box_coordinates& wt_box, double feedrate) -> Polygon {
        Polygon poly = generate_rectange_polygon(wt_box.ld, wt_box.ru);
        writer.polygon(poly, feedrate);

        const int loops_num = first_layer ? brim.loops :
            brim.chamfer_loops(int(m_layer_info - m_plan.begin() - m_first_layer_idx), m_layer_info->depth == m_plan.front().depth);

        if (loops_num > 0) {
            for (size_t i = 0; i < loops_num; ++i) {
                poly = offset(poly, scaled(spacing)).front();
                writer.polygon(poly);
            }
        }

        if (first_layer)
            m_wipe_tower_brim_width_real += loops_num * spacing;
        return poly;
    };

    feedrate = first_layer ? m_first_layer_speed * 60.f : m_perimeter_speed * 60.f;

    if(first_layer)
        m_wipe_tower_brim_width_real = 0.0f;
    // outer contour (always)
    bool use_cone = m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone;
    Polygon poly;
    if(use_cone){
        bool infill_cone = first_layer && m_wipe_tower_width > 2*spacing && m_wipe_tower_depth > 2*spacing;
        poly = supported_rectangle(wt_box, feedrate, infill_cone);
    }else{
        poly = chamfer(wt_box, feedrate);
    }


    // brim (first layer only)
    if (first_layer) {
        const size_t loops_num = size_t(brim.loops);

        for (size_t i = 0; i < loops_num; ++ i) {
            poly = offset(poly, scale_(spacing)).front();
            int cp = poly.closest_point_index(Point::new_scale(writer.x(), writer.y()));
            writer.travel(unscale(poly.points[cp]).cast<float>());
            for (int i=cp+1; true; ++i ) {
                if (i==int(poly.points.size()))
                    i = 0;
                writer.extrude(unscale(poly.points[i]).cast<float>());
                if (i == cp)
                    break;
            }
        }

        // Save actual brim width to be later passed to the Print object, which will use it
        // for skirt calculation and pass it to GLCanvas for precise preview box
        m_wipe_tower_brim_width_real += loops_num * spacing;
    }

    // Now prepare future wipe.
    int i = poly.closest_point_index(Point::new_scale(writer.x(), writer.y()));
    writer.add_wipe_point(writer.pos()).add_wipe_point(unscale(poly.points[i==0 ? int(poly.points.size())-1 : i-1]).cast<float>());

    // Ask our writer about how much material was consumed.
    // Skip this in case the layer is sparse and config option to not print sparse layers is enabled.
    if (!m_no_sparse_layers || toolchanges_on_layer || is_first_layer()) {
        if (m_current_tool < m_used_filament_length.size())
            add_used_filament(m_current_tool, writer.get_and_reset_used_filament_length());
        m_current_height += m_layer_info->height;
    }
    //writer.append(";current_path_finish\n");
    return construct_tcr(writer,false, old_tool, true, 0.f);
}

// Appends a toolchange into m_plan and calculates neccessary depth of the corresponding box
void WipeTowerCreality::plan_toolchange(float z_par, float layer_height_par, unsigned int old_tool, unsigned int new_tool,
                                        float wipe_volume, float purge_volume, bool flush_into_skeleton, bool round_wipe_wall,
                                        bool extra_interlayer_wipe)
{
    plan_toolchange(z_par, layer_height_par, old_tool, new_tool, wipe_volume, purge_volume,
                    flush_into_skeleton, round_wipe_wall, std::nullopt);
    if (!m_plan.empty())
        m_plan.back().extra_interlayer_wipe = m_plan.back().extra_interlayer_wipe || extra_interlayer_wipe;
}

void WipeTowerCreality::plan_toolchange(float z_par,
                                        float layer_height_par,
                                        unsigned int old_tool,
                                        unsigned int new_tool,
                                        float wipe_volume,
                                        float purge_volume,
                                        bool flush_into_skeleton,
                                        bool round_wipe_wall,
                                        const std::optional<FilamentChangeTopology>& topology)
{
	assert(m_plan.empty() || m_plan.back().z <= z_par + WT_EPSILON);	// refuses to add a layer below the last one

	if (m_plan.empty() || m_plan.back().z + WT_EPSILON < z_par) // if we moved to a new layer, we'll add it to m_plan first
		m_plan.push_back(WipeTowerInfo(z_par, layer_height_par));

    m_plan.back().round_wipe_wall = m_plan.back().round_wipe_wall || round_wipe_wall;
    if (m_first_layer_idx == size_t(-1) && (! m_no_sparse_layers || old_tool != new_tool || m_plan.size() == 1))
        m_first_layer_idx = m_plan.size() - 1;

    if (old_tool == new_tool)	// new layer without toolchanges - we are done
        return;

    if (uses_pre_flush(old_tool, new_tool, wipe_volume)) {
        WipeTowerInfo::ToolChange change(old_tool, new_tool, 0.f, 0.f, 0.f, wipe_volume, 0.f,
                                         purge_volume, flush_into_skeleton, round_wipe_wall, topology);
        rebuild_pre_flush_layout(change, layer_height_par, m_plan.size() - 1 == m_first_layer_idx);
        m_plan.back().tool_changes.push_back(std::move(change));
        return;
    }

    const float perimeter_width = perimeter_width_for_tool(new_tool);
    float depth = 0.f;
    // The first layer does not use wipe_tower_extra_flow.
    float first_layer_z = m_plan[m_first_layer_idx].z;
    bool  first_layer   = first_layer_z - WT_EPSILON <= z_par && z_par <= first_layer_z + WT_EPSILON;
    // The width of outer wall is not affected by wipe_tower_extra_flow.
    float width = m_wipe_tower_width - perimeter_width - purge_lines().width(perimeter_width, first_layer);

    // BBS: if the wipe tower width is too small, the depth will be infinity
    if (width <= EPSILON)
        return;

    float length_to_extrude = volume_to_length(wipe_volume, perimeter_width * m_extra_flow, layer_height_par);
    depth += std::ceil(length_to_extrude / width) * perimeter_width * m_extra_flow;
	m_plan.back().tool_changes.push_back(WipeTowerInfo::ToolChange(old_tool, new_tool, depth, 0.0f, 0.0f, wipe_volume,
                                                               length_to_extrude, purge_volume, flush_into_skeleton,
                                                               round_wipe_wall, topology));
}

void WipeTowerCreality::plan_idle_purges(const std::vector<float>& timed_volumes, std::vector<float>* normal_volumes)
{
    if (normal_volumes) normal_volumes->clear();
    size_t id = 0;
    for (size_t layer = 0; layer < m_plan.size(); ++layer)
        for (auto& change : m_plan[layer].tool_changes) {
            if (change.old_tool == change.new_tool)
                continue;
            change.idle_purge_event = id++;
            if (normal_volumes) normal_volumes->push_back(change.wipe_volume);
            if (change.idle_purge_event >= timed_volumes.size() || timed_volumes[change.idle_purge_event] <= 0.f)
                continue;
            const float normal_volume = change.wipe_volume;
            change.timed_purge_volume = timed_volumes[change.idle_purge_event];
            // The normal plan already accounts for prime volume, the filament minimum and any purge routed to the tower.
            change.wipe_volume = std::max(normal_volume, change.timed_purge_volume);
            change.idle_purge_volume = std::max(0.f, change.wipe_volume - normal_volume);
            rebuild_pre_flush_layout(change, m_plan[layer].height, layer == m_first_layer_idx);
        }
}

void WipeTowerCreality::plan_active_tool_layer(float print_z, float layer_height, unsigned int tool)
{
    plan_toolchange(print_z, layer_height, tool, tool);
    m_plan.back().active_tower_tool = tool;
    m_uniform_tower_depth = true;
    m_wipe_tower_filament = 0;
    m_no_sparse_layers = false;
}

void WipeTowerCreality::plan_tower()
{
    if (m_wipe_tower_brim_width < 0)
        m_wipe_tower_brim_width = WipeTower::get_auto_brim_by_height(m_wipe_tower_height);

    auto clear_round_wipe_wall_depths = [this]() {
        for (WipeTowerInfo& info : m_plan) {
            for (WipeTowerInfo::ToolChange& toolchange : info.tool_changes) {
                toolchange.required_depth -= toolchange.round_wipe_wall_bottom_depth + toolchange.round_wipe_wall_top_depth;
                toolchange.round_wipe_wall_bottom_depth = 0.f;
                toolchange.round_wipe_wall_top_depth = 0.f;
            }
        }
    };

    auto apply_round_wipe_wall_depths = [this]() {
        for (size_t layer_idx = 0; layer_idx < m_plan.size(); ++layer_idx) {
            WipeTowerInfo& info = m_plan[layer_idx];
            const bool first_layer = m_first_layer_idx != size_t(-1) && layer_idx == m_first_layer_idx;

            for (WipeTowerInfo::ToolChange& toolchange : info.tool_changes) {
                if (!toolchange.round_wipe_wall)
                    continue;

                const float side_depth = wipe_block_wall_side_depth(
                    first_layer, perimeter_width_for_tool(toolchange.new_tool), m_extra_flow);
                toolchange.round_wipe_wall = true;
                toolchange.round_wipe_wall_bottom_depth = side_depth;
                toolchange.round_wipe_wall_top_depth = side_depth;
                toolchange.required_depth += toolchange.round_wipe_wall_bottom_depth + toolchange.round_wipe_wall_top_depth;
            }
        }
    };

    if (m_wipe_tower_rib_wall) {
        clear_round_wipe_wall_depths();
        for (size_t idx = 0; idx < m_plan.size(); ++idx) {
            for (auto& change : m_plan[idx].tool_changes) {
                if (change.pre_flush_layout)
                    rebuild_pre_flush_layout(change, m_plan[idx].height, idx == m_first_layer_idx);
            }
        }
        apply_round_wipe_wall_depths();

        // Pre-flush paths already include their row spacing. Only the ordinary
        // toolchange estimates from plan_toolchange() still use unspaced rows.
        for (auto& layer : m_plan)
            for (auto& change : layer.tool_changes)
                if (!change.pre_flush_layout)
                    change.required_depth *= m_extra_spacing;

        generate_wipe_tower_blocks();
        const float depth = std::accumulate(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
            m_layout_width * m_extra_spacing, [](float sum, const auto& block) { return sum + block.depth; });
        m_wipe_tower_width = square_wipe_tower_width(depth * m_wipe_tower_width, m_layout_width);
    }

    // Use the final tower width and the actual line pitch as the single source
    // of truth for toolchange, block, layer and tower depths.
    clear_round_wipe_wall_depths();
    for (size_t idx = 0; idx < m_plan.size(); ++idx) {
        WipeTowerInfo& info        = m_plan[idx];
        const bool     first_layer = m_first_layer_idx != size_t(-1) && idx == m_first_layer_idx;
        for (auto& toolchange : info.tool_changes) {
            if (toolchange.pre_flush_layout) {
                rebuild_pre_flush_layout(toolchange, info.height, first_layer);
                continue;
            }
            const float perimeter_width = perimeter_width_for_tool(toolchange.new_tool);
            const float line_width = purge_lines().width(perimeter_width, first_layer);
            const float line_pitch = purge_lines().pitch(line_width, first_layer);
            const float width = m_wipe_tower_width - 2.f * wipe_inset(toolchange.new_tool, first_layer);
            if (width <= WT_EPSILON)
                throw SlicingError(_u8L("The prime tower is too narrow for the active nozzle widths."));
            float length_to_extrude   = volume_to_length(toolchange.wipe_volume, line_width, info.height);
            const float start_offset = WipeTowerStart::offset(width, m_start_offset, WT_EPSILON);
            float depth = std::ceil((length_to_extrude + start_offset) / width) * line_pitch +
                          2.f * wipe_padding(toolchange.new_tool, first_layer);
            float nozzle_change_depth = 0.f;
            if (!m_filament_map.empty() && m_filament_map[toolchange.old_tool] != m_filament_map[toolchange.new_tool]) {
                /*double e_flow                   = nozzle_change_extrusion_flow(info.height);
                double length                   = m_filaments_change_length[toolchange.old_tool] / e_flow;
                int    nozzle_change_line_count = std::ceil(length / (m_wipe_tower_width - 2 * m_nozzle_change_perimeter_width));
                if (m_need_reverse_travel)
                    nozzle_change_depth = m_tpu_fixed_spacing * nozzle_change_line_count * m_nozzle_change_perimeter_width;
                else
                    nozzle_change_depth = nozzle_change_line_count * m_nozzle_change_perimeter_width;*/
                depth += nozzle_change_depth;
            }
            toolchange.wipe_length         = length_to_extrude;
            toolchange.nozzle_change_depth = nozzle_change_depth;
            toolchange.required_depth      = depth;
        }
    }
    apply_round_wipe_wall_depths();

    size_t last_wipe_tool = size_t(-1);
    float last_wipe_volume = 0.f;
    float last_wipe_start_depth = 0.f;
    size_t layer_idx = 0;
    for (WipeTowerInfo& info : m_plan) {
        const bool reverse_y = layer_idx++ % 2 != 0;
        std::unordered_map<int, float> category_depths;
        for (const WipeTowerInfo::ToolChange& change : info.tool_changes) {
            const int new_category = get_filament_category(int(change.new_tool));
            last_wipe_start_depth = category_depths[new_category];
            if (is_in_same_extruder(int(change.old_tool), int(change.new_tool))) {
                category_depths[new_category] += change.required_depth;
            } else {
                category_depths[get_filament_category(int(change.old_tool))] += change.nozzle_change_depth;
                category_depths[new_category] += change.required_depth - change.nozzle_change_depth;
            }
            last_wipe_tool = change.new_tool;
            // Only ordinary wiping is repeated on the extra interlayer layers.
            // Keep its position; the virtual-purge footprint is completed as grid.
            last_wipe_volume = std::max(0.f, change.wipe_volume - change.idle_purge_volume);
            if (change.pre_flush_layout && !reverse_y)
                last_wipe_start_depth += float(change.pre_flush_layout->prefix_depth);
        }
        if (!info.extra_interlayer_wipe || !info.tool_changes.empty() ||
            last_wipe_tool == size_t(-1) || last_wipe_volume <= WT_EPSILON)
            continue;

        const float line_width = perimeter_width_for_tool(last_wipe_tool) * m_extra_flow;
        const float width = m_wipe_tower_width - 2.f * wipe_inset(last_wipe_tool, false);
        if (width <= WT_EPSILON)
            throw SlicingError(_u8L("The prime tower is too narrow for the active nozzle widths."));
        const float length = volume_to_length(last_wipe_volume, line_width, info.height);
        const float start_offset = WipeTowerStart::offset(width, m_start_offset, WT_EPSILON);
        info.extra_interlayer_wipe_tool = last_wipe_tool;
        info.extra_interlayer_wipe_volume = last_wipe_volume;
        info.extra_interlayer_wipe_start_depth = last_wipe_start_depth;
        info.extra_interlayer_wipe_depth =
            std::ceil((length + start_offset) / width) * line_width * m_extra_spacing +
            2.f * wipe_padding(last_wipe_tool, false);
    }
    generate_wipe_tower_blocks();

    // BBS
    // calculate extra spacing
    float max_depth = 0.f;
    for (const auto& block : m_wipe_tower_blocks) {
        max_depth += block.depth;
    }

    float min_wipe_tower_depth = 0.f;
    auto  iter                 = WipeTower::min_depth_per_height.begin();
    while (iter != WipeTower::min_depth_per_height.end()) {
        auto curr_height_to_depth = *iter;

        // This is the case that wipe tower height is lower than the first min_depth_to_height member.
        if (curr_height_to_depth.first >= m_wipe_tower_height) {
            min_wipe_tower_depth = curr_height_to_depth.second;
            break;
        }

        iter++;

        // If curr_height_to_depth is the last member, use its min_depth.
        if (iter == WipeTower::min_depth_per_height.end()) {
            min_wipe_tower_depth = curr_height_to_depth.second;
            break;
        }

        // If wipe tower height is between the current and next member, set the min_depth as linear interpolation between them
        auto next_height_to_depth = *iter;
        if (next_height_to_depth.first > m_wipe_tower_height) {
            float height_base    = curr_height_to_depth.first;
            float height_diff    = next_height_to_depth.first - curr_height_to_depth.first;
            float min_depth_base = curr_height_to_depth.second;
            float depth_diff     = next_height_to_depth.second - curr_height_to_depth.second;

            min_wipe_tower_depth = min_depth_base + (m_wipe_tower_height - curr_height_to_depth.first) / height_diff * depth_diff;
            break;
        }
    }

    if (max_depth < EPSILON && m_uniform_tower_depth)
    {
        max_depth = min_wipe_tower_depth;
        if (m_wipe_tower_rib_wall)
            m_wipe_tower_width = max_depth;

        if (max_depth + EPSILON < min_wipe_tower_depth)
            m_extra_spacing = min_wipe_tower_depth / max_depth;
        else
            m_extra_spacing = 1.f;

        for (int idx = 0; idx < m_plan.size(); idx++) {
            auto& info = m_plan[idx];
            if (idx == 0 && m_extra_spacing > 1.f + EPSILON) {
                // apply solid fill for the first layer
                info.extra_spacing = 1.f;
                for (auto& toolchange : info.tool_changes) {
                    float x_to_wipe     = volume_to_length(toolchange.wipe_volume, perimeter_width_for_tool(toolchange.new_tool) * m_extra_flow, info.height);
                    float line_len      = m_wipe_tower_width - 2.f * wipe_inset(toolchange.new_tool, true);
                    float x_to_wipe_new = x_to_wipe * m_extra_spacing;
                    x_to_wipe_new       = std::floor(x_to_wipe_new / line_len) * line_len;
                    x_to_wipe_new       = std::max(x_to_wipe_new, x_to_wipe);

                    int line_count            = std::ceil((x_to_wipe_new - WT_EPSILON) / line_len);
                    toolchange.required_depth = line_count * perimeter_width_for_tool(toolchange.new_tool) * m_extra_flow;
                    toolchange.wipe_volume    = x_to_wipe_new / x_to_wipe * toolchange.wipe_volume;
                    //toolchange.wipe_length    = x_to_wipe_new;
                }
            } else {
                info.extra_spacing = m_extra_spacing;
                for (auto& toolchange : info.tool_changes) {
                    toolchange.required_depth *= m_extra_spacing;
                    toolchange.wipe_length = volume_to_length(toolchange.wipe_volume, perimeter_width_for_tool(toolchange.new_tool) * m_extra_flow, info.height);
                }
            }
        }
    }

    update_all_layer_depth(max_depth);
}

// Return index of first toolchange that switches to non-soluble extruder
// ot -1 if there is no such toolchange.
int WipeTowerCreality::first_toolchange_to_nonsoluble(
        const std::vector<WipeTowerInfo::ToolChange>& tool_changes) const
{
    for (size_t idx=0; idx<tool_changes.size(); ++idx)
#if 1
        return 0;
#else
        if (! m_filpar[tool_changes[idx].new_tool].is_soluble)
            return idx;
#endif

    return -1;
}

static WipeTower::ToolChangeResult merge_tcr(WipeTower::ToolChangeResult& first,
                                             WipeTower::ToolChangeResult& second)
{
    //assert(first.new_tool == second.initial_tool);
    WipeTower::ToolChangeResult out = first;
    out.m_wipe_max_x = std::max(first.m_wipe_max_x, second.m_wipe_max_x);
    out.m_wipe_max_y = std::max(first.m_wipe_max_y, second.m_wipe_max_y);
    if (out.outer_wall_wipe_segments.empty())
        out.outer_wall_wipe_segments = second.outer_wall_wipe_segments;
    if (out.wipe_retraction_pending && !out.wipe_retractions.empty()) {
        // The next block's entry is known here, while the final tower exit is
        // deliberately left for the main travel planner.
        out.wipe_retractions.back() = first.new_tool != second.new_tool || second.is_tool_change ||
            (second.start_pos - first.end_pos).norm() >= first.wipe_retraction_minimum_travel;
    }
    /*if ((first.end_pos - second.start_pos).norm() > (float) EPSILON)*/ {
        std::string travel_gcode = "G1 X" + Slic3r::float_to_string_decimal_point(second.start_pos.x(), 3) + " Y" +
                                   Slic3r::float_to_string_decimal_point(second.start_pos.y(), 3) + " F5400" + WipeTower::never_skip_tag() +
                                   "\n";
        bool need_insert_travel = true;
        if (second.is_tool_change && is_approx(second.start_pos.x(), second.tool_change_start_pos.x()) &&
            is_approx(second.start_pos.y(), second.tool_change_start_pos.y())) {
            // will insert travel in gcode.cpp
            need_insert_travel = false;
        }

        if (need_insert_travel)
            out.gcode += travel_gcode;
    }
    if (!second.is_tool_change && first.wipe_retraction_pending && !first.wipe_retractions.empty())
        out.gcode += ";deretraction_from_wipe_tower_zhop\nG1 F5400\n";
    out.gcode += second.gcode;
    out.wipe_retractions.insert(out.wipe_retractions.end(),
                               second.wipe_retractions.begin(), second.wipe_retractions.end());
    out.wipe_retraction_minimum_travel = second.wipe_retraction_minimum_travel;
    out.wipe_retraction_pending = second.wipe_retraction_pending;
    out.extrusions.insert(out.extrusions.end(), second.extrusions.begin(), second.extrusions.end());
    out.end_pos = second.end_pos;
    out.wipe_path = second.wipe_path;
    out.initial_tool = first.initial_tool;
    out.new_tool = second.new_tool;
    out.idle_purge_volume = first.idle_purge_volume + second.idle_purge_volume;
    out.purge_row_completion_volume = first.purge_row_completion_volume + second.purge_row_completion_volume;
    auto copy_inner_wall_box = [](WipeTower::ToolChangeResult& dst, const WipeTower::ToolChangeResult& src) {
        dst.wipe_tower_inner_wall_box_valid = src.wipe_tower_inner_wall_box_valid;
        for (int i = 0; i < 4; ++i)
            dst.wipe_tower_inner_wall_box[i] = src.wipe_tower_inner_wall_box[i];
        dst.wipe_tower_inner_wall_start_pos_valid = src.wipe_tower_inner_wall_start_pos_valid;
        dst.wipe_tower_inner_wall_start_pos = src.wipe_tower_inner_wall_start_pos;
        dst.wipe_tower_inner_wall_approach_pos_valid = src.wipe_tower_inner_wall_approach_pos_valid;
        dst.wipe_tower_inner_wall_approach_pos = src.wipe_tower_inner_wall_approach_pos;
    };
    if (second.is_tool_change && second.wipe_tower_inner_wall_box_valid)
        copy_inner_wall_box(out, second);
    else if (first.is_tool_change && first.wipe_tower_inner_wall_box_valid)
        copy_inner_wall_box(out, first);
    else if (second.wipe_tower_inner_wall_box_valid && !out.wipe_tower_inner_wall_box_valid)
        copy_inner_wall_box(out, second);

    if (first.is_tool_change)
    {
        out.is_tool_change        = true;
        out.tool_change_start_pos = first.tool_change_start_pos;
        out.purge_volume = first.purge_volume;
        out.filament_change_topology = first.filament_change_topology;
    }
    else if (second.is_tool_change)
    {
        out.is_tool_change        = true;
        out.tool_change_start_pos = second.tool_change_start_pos;
        out.purge_volume = second.purge_volume;
        out.filament_change_topology = second.filament_change_topology;
        if (second.purge_extrusions) {
            const auto [begin, end] = *second.purge_extrusions;
            out.purge_extrusions = std::make_pair(first.extrusions.size() + begin, first.extrusions.size() + end);
        } else {
            out.purge_extrusions.reset();
        }
    }
    else
    {
        out.is_tool_change = false;
        out.purge_volume = 0.0;
        out.filament_change_topology.reset();
    }
    out.wipe_paths = first.wipe_paths;
    for (auto & it : second.wipe_paths)
    {
        out.wipe_paths.push_back(it);
    }

    return out;
}

// Processes vector m_plan and calls respective functions to generate G-code for the wipe tower
// Resulting ToolChangeResults are appended into vector "result"
void WipeTowerCreality::prepare_layout()
{
	if (m_plan.empty())
        return;
    m_base_outer_wall_box.reset();
    m_layout_width = perimeter_width_for_tool(m_current_tool);
    for (const auto& layer : m_plan) {
        if (layer.active_tower_tool)
            m_layout_width = std::max(m_layout_width, perimeter_width_for_tool(*layer.active_tower_tool));
        for (const auto& change : layer.tool_changes)
            m_layout_width = std::max(m_layout_width, std::max(
                perimeter_width_for_tool(change.old_tool), perimeter_width_for_tool(change.new_tool)));
    }
    m_wipe_tower_height = m_plan.back().z; // real wipe_tower_height
	plan_tower();
    if (m_use_closed_c_wall && m_wipe_tower_depth > WT_EPSILON)
        plan_closed_c_walls();
}

void WipeTowerCreality::plan_closed_c_walls()
{
    std::vector<Polygon> bases;
    bases.reserve(m_plan.size());
    std::vector<coord_t> y_shifts;
    y_shifts.reserve(m_plan.size());

    const auto saved_layer = m_layer_info;
    const size_t saved_layer_id = m_cur_layer_id;
    const float saved_z = m_z_pos;
    const float saved_height = m_layer_height;
    const float saved_current_height = m_current_height;
    const float saved_shift = m_y_shift;
    const auto saved_shape = m_current_shape;

    m_current_height = 0.f;
    m_current_shape = SHAPE_NORMAL;
    for (size_t i = 0; i < m_plan.size(); ++i) {
        m_cur_layer_id = i;
        m_layer_info = m_plan.begin() + i;
        m_z_pos = m_layer_info->z;
        m_layer_height = m_layer_info->height;
        m_y_shift = m_wipe_tower_blocks.size() == 1
            ? 0.5f * std::max(0.f, m_wipe_tower_depth - m_layer_info->depth - m_layout_width) : 0.f;
        const auto box = layer_wall_box(m_layout_width, false);
        y_shifts.push_back(scaled(m_y_shift));
        bases.push_back(generate_rectange_polygon(box.ld, box.ru, true));
        bases.back().translate(0, y_shifts.back());
        if (!m_no_sparse_layers || i <= m_first_layer_idx || m_layer_info->toolchanges_depth() > WT_EPSILON
            || m_layer_info->extra_interlayer_wipe)
            m_current_height += m_layer_height;
    }

    m_layer_info = saved_layer;
    m_cur_layer_id = saved_layer_id;
    m_z_pos = saved_z;
    m_layer_height = saved_height;
    m_current_height = saved_current_height;
    m_y_shift = saved_shift;
    m_current_shape = saved_shape;

    // Apply the first structural wall's bounds before computing any tangencies.
    const size_t first_layer = m_first_layer_idx < bases.size() ? m_first_layer_idx : 0;
    const BoundingBox footprint = get_extents(bases[first_layer]);
    for (size_t i = 0; i < bases.size(); ++i) {
        for (Point& point : bases[i].points) {
            point.x() = std::clamp(point.x(), footprint.min.x(), footprint.max.x());
            point.y() = std::clamp(point.y(), footprint.min.y(), footprint.max.y()) - y_shifts[i];
        }
    }

    m_closed_c_walls.clear();
    m_closed_c_walls.reserve(bases.size());
    for (size_t i = 0; i < bases.size(); ++i) {
        Polyline wall = make_closed_c_wall(bases[i], WT_EPSILON);
        if (wall.empty()) {
            m_closed_c_walls.clear();
            throw SlicingError(_u8L("The rounded wipe tower wall does not fit on layer ") + std::to_string(i + 1));
        }
        m_closed_c_walls.push_back(std::move(wall));
    }
}

std::map<float, Polylines> WipeTowerCreality::preview_outer_wall()
{
    std::map<float, Polylines> walls;
    if (m_plan.empty() || m_wipe_tower_depth <= WT_EPSILON)
        return walls;
    const float bottom_z = m_plan.front().z;
    const float perimeter_width = m_layout_width;
    BoundingBox base_box;
    // A fixed number of samples keeps this independent of the model's layer count.
    const size_t steps = m_use_closed_c_wall ? std::min<size_t>(24, m_plan.size() - 1) : 24;
    for (size_t i = 0; i <= steps; ++i) {
        m_cur_layer_id = m_use_closed_c_wall
            ? (steps == 0 ? 0 : i * (m_plan.size() - 1) / steps)
            : (i == 24 ? m_plan.size() - 1 : 0);
        const float z = m_use_closed_c_wall ? m_plan[m_cur_layer_id].z
            : bottom_z + (m_wipe_tower_height - bottom_z) * float(i) / 24.f;
        m_layer_info = m_plan.begin() + m_cur_layer_id;
        m_z_pos = z;
        m_layer_height = m_layer_info->height;
        m_current_height = z - m_layer_height;
        m_y_shift = m_wipe_tower_blocks.size() == 1 ?
            0.5f * std::max(0.f, m_wipe_tower_depth - m_layer_info->depth - m_layout_width) : 0.f;
        const auto box = layer_wall_box(perimeter_width, false);
        // Cone generation reads the planned layer Z (not m_z_pos). Supply the
        // sampled height, then restore the plan used by the corner-rib taper.
        const float planned_z = m_layer_info->z;
        if (m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone)
            m_layer_info->z = z;
        Polygon polygon = m_use_closed_c_wall
            ? sample_closed_c_wall(fit_closed_c_front_rear(
                m_closed_c_walls[m_cur_layer_id], generate_rectange_polygon(box.ld, box.ru),
                box.ld.y(), box.ru.y(), m_cur_layer_id, WT_EPSILON))
            : m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone
                ? generate_cone_polygon(box) : generate_rectange_polygon(box.ld, box.ru);
        m_layer_info->z = planned_z;
        polygon.translate(0, scaled(m_y_shift));
        if (i == 0)
            base_box = get_extents(polygon);
        else if (!m_use_closed_c_wall && m_prime_tower_enhance_type != PrimeTowerEnhanceType::pteCone)
            for (Point& point : polygon.points) {
                point.x() = std::clamp(point.x(), base_box.min.x(), base_box.max.x());
                point.y() = std::clamp(point.y(), base_box.min.y(), base_box.max.y());
            }
        walls[z] = {polygon.split_at_first_point()};
        if (i == 0) {
            const auto brim = WipeTowerBrim::make_layout(m_wipe_tower_brim_width, perimeter_width, m_layer_height);
            m_wipe_tower_brim_width_real = brim.width();
            const auto outline = brim.centerlines(polygon, WipeTowerBrim::Output::PreviewOutline);
            if (!outline.empty())
                walls[z].push_back(outline.front().split_at_first_point());
        }
        if (m_wipe_tower_height <= bottom_z + WT_EPSILON)
            break;
    }
    return walls;
}

void WipeTowerCreality::IdlePurgeCache::select_envelope(std::vector<float> key, Results& previous)
{
    if (layers.empty()) {
        envelope = std::move(key);
        return;
    }
    if (key == envelope) return;
    // A square tower can alternate between two rounded widths. Move the
    // outgoing result into a second slot without duplicating its paths.
    constexpr size_t limit = 32u * 1024u * 1024u;
    size_t bytes = previous.capacity() * sizeof(Results::value_type) + layers.capacity() * sizeof(Layer)
                 + envelope.capacity() * sizeof(float);
    for (const auto& layer : previous) {
        bytes += layer.capacity() * sizeof(WipeTower::ToolChangeResult);
        for (const auto& change : layer) {
            bytes += change.gcode.capacity() + change.extrusions.capacity() * sizeof(WipeTower::Extrusion)
                   + change.wipe_path.capacity() * sizeof(Vec2f) + change.wipe_paths.capacity() * sizeof(std::vector<Vec2f>)
                   + change.outer_wall_wipe_segments.capacity() * sizeof(std::pair<Vec2f, Vec2f>)
                   + change.wipe_retractions.capacity() / 8;
            for (const auto& path : change.wipe_paths) bytes += path.capacity() * sizeof(Vec2f);
        }
        if (bytes > limit) break;
    }
    for (const auto& layer : layers) {
        bytes += layer.inputs.capacity() * sizeof(float) + layer.filament.capacity() * sizeof(std::pair<size_t, float>)
               + layer.solid_blocks.capacity() * sizeof(int) + layer.finish_depths.capacity() * sizeof(float)
               + layer.walls.capacity() * sizeof(Polyline);
        for (const auto& wall : layer.walls)
            bytes += wall.points.capacity() * sizeof(Point) + wall.fitting_result.capacity() * sizeof(PathFittingData);
        if (bytes > limit) break;
    }
    previous.swap(alternate);
    layers.swap(alternate_layers);
    envelope.swap(alternate_envelope);
    if (bytes > limit) {
        Results{}.swap(alternate);
        std::vector<Layer>{}.swap(alternate_layers);
        alternate_envelope.clear();
    }
    if (key != envelope) {
        previous.clear();
        layers.clear();
        envelope = std::move(key);
    }
}

void WipeTowerCreality::regenerate_idle_purges(const std::vector<float>& timed_volumes,
                                              std::vector<std::vector<WipeTower::ToolChangeResult>>& result,
                                              IdlePurgeCache& cache)
{
    // Each candidate is a fresh copy of the pre-generation tower. Never
    // associate a partially generated result with checkpoints after an error.
    cache.reused = cache.layout_hits = 0;
    if (result.data() != cache.result_data || result.size() != m_plan.size())
        cache = {};
    cache.result_data = nullptr;
    ScopeGuard detach([this] { m_idle_cache = nullptr; });
    m_idle_cache = &cache;
    plan_idle_purges(timed_volumes, nullptr);
    generate(result);
    cache.result_data = result.data();
    BOOST_LOG_TRIVIAL(debug) << "[IdlePurgeTower] reused_layers=" << cache.reused << "/" << result.size()
                             << " layout_hits=" << cache.layout_hits;
}

void WipeTowerCreality::add_used_filament(size_t tool, float length)
{
    m_used_filament_length[tool] += length;
    // Reapply each float addition in writer order. Subtracting two rounded
    // cumulative totals would lose precision after an earlier layer changed.
    if (m_idle_cache)
        m_idle_cache->layers[m_cur_layer_id].filament.emplace_back(tool, length);
}

std::vector<float> WipeTowerCreality::idle_purge_envelope() const
{
    std::vector<float> key{m_wipe_tower_width, m_wipe_tower_depth, m_layout_width, m_extra_spacing, m_plan.front().depth};
    for (const auto& block : m_wipe_tower_blocks) {
        key.push_back(block.start_depth);
        key.push_back(block.depth);
        // Corner ribs fit a common taper to every layer, including the
        // footprint used for clamping the filleted walls.
        if (m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib)
            key.insert(key.end(), block.layer_depths.begin(), block.layer_depths.end());
    }
    return key;
}

std::vector<float> WipeTowerCreality::idle_layer_inputs(const std::unordered_set<int>& solid_blocks) const
{
    // The tool order, material settings and layer heights are frozen. Compare
    // the final row plans and propagated block depths, including sparse layers.
    const auto& layer = *m_layer_info;
    std::vector<float> key;
    key.reserve(5 + 5 * layer.tool_changes.size() + 4 * m_wipe_tower_blocks.size());
    key.insert(key.end(), {layer.depth, layer.extra_spacing, layer.extra_interlayer_wipe_volume,
                           layer.extra_interlayer_wipe_depth, layer.extra_interlayer_wipe_start_depth});
    for (const auto& change : layer.tool_changes)
        key.insert(key.end(), {change.timed_purge_volume, change.wipe_volume, change.idle_purge_volume,
                               change.required_depth, change.nozzle_change_depth});
    for (size_t i = 0; i < m_wipe_tower_blocks.size(); ++i) {
        const auto& block = m_wipe_tower_blocks[i];
        key.insert(key.end(), {block.layer_depths[m_cur_layer_id], float(block.solid_infill[m_cur_layer_id]),
                               float(m_cur_layer_id && block.solid_infill[m_cur_layer_id - 1]), float(solid_blocks.count(int(i)))});
    }
    return key;
}

void WipeTowerCreality::generate(std::vector<std::vector<WipeTower::ToolChangeResult>> &result)
{
    std::vector<std::vector<WipeTower::ToolChangeResult>> previous;
    if (m_idle_cache) {
        if (m_idle_cache->layers.empty())
            result.clear();
        else
            previous.swap(result);
    }
    if (m_plan.empty())
        return;
    prepare_layout();
    // Thin geometry may eliminate every requested inner-wall tool change while
    // leaving placeholder layers in the plan. There is no tower to extrude.
    if (m_wipe_tower_depth <= WT_EPSILON)
        return;
    // for (int i=0;i<5;++i) {
    //     save_on_last_wipe();
    //     plan_tower();
    // }
    bool can_reuse = false;
    if (m_idle_cache) {
        m_idle_cache->select_envelope(idle_purge_envelope(), previous);
        can_reuse = m_idle_cache->layers.size() == m_plan.size() && previous.size() == m_plan.size();
        m_idle_cache->layers.resize(m_plan.size());
        result.reserve(m_plan.size());
    }
    m_layer_info = m_plan.begin();
    m_current_height = 0.f;

    // we don't know which extruder to start with - we'll set it according to the first toolchange
    for (const auto& layer : m_plan) {
        if (!layer.tool_changes.empty()) {
            m_current_tool = layer.tool_changes.front().old_tool;
            break;
        }
    }

    for (auto& used : m_used_filament_length) // reset used filament stats
        used = 0.f;

    m_old_temperature = -1; // reset last temperature written in the gcode
    int                                      wall_filament = get_wall_filament_for_all_layer();
    int                                      index = 0;
    std::vector<WipeTower::ToolChangeResult> layer_result;
    std::unordered_set<int>                  solid_blocks_id; // The contact surface of different bonded materials is solid.
	for (const WipeTowerCreality::WipeTowerInfo& layer : m_plan)
	{
        if (layer.active_tower_tool)
            m_current_tool = *layer.active_tower_tool;
        reset_block_status();
        m_cur_layer_id = index++;
        set_layer(layer.z, layer.height, 0, false/*layer.z == m_plan.front().z*/, layer.z == m_plan.back().z);
        //m_internal_rotation += 180.f;

        m_y_shift = 0.f;
        if (m_wipe_tower_blocks.size() == 1) {
            const float wall_depth = m_layer_info->depth + m_layout_width;
            m_y_shift = 0.5f * std::max(0.f, m_wipe_tower_depth - wall_depth);
        }


        // The base owns brim and cone state, and the last layer feeds the
        // final unload. Always run both through their original writers.
        auto state = std::tie(m_current_tool, m_num_tool_changes, m_old_temperature, m_left_to_right, m_current_height);
        IdlePurgeCache::Layer* checkpoint = nullptr;
        if (m_idle_cache) {
            auto& saved = m_idle_cache->layers[m_cur_layer_id];
            if (m_cur_layer_id > m_first_layer_idx && m_cur_layer_id + 1 < m_plan.size() &&
                !(m_no_sparse_layers && m_num_tool_changes <= 1)) {
                checkpoint = &saved;
                auto inputs = idle_layer_inputs(solid_blocks_id);
                if (can_reuse && saved.entry == state && saved.inputs == inputs &&
                    saved.finish_depths.size() == m_wipe_tower_blocks.size()) {
                    state = saved.exit;
                    for (const auto& use : saved.filament)
                        m_used_filament_length[use.first] += use.second;
                    for (size_t i = 0; i < saved.finish_depths.size(); ++i)
                        m_wipe_tower_blocks[i].finish_depth[m_cur_layer_id] = saved.finish_depths[i];
                    if (!saved.walls.empty()) m_outer_wall.emplace(m_z_pos, saved.walls);
                    solid_blocks_id.clear();
                    solid_blocks_id.insert(saved.solid_blocks.begin(), saved.solid_blocks.end());
                    result.emplace_back(std::move(previous[m_cur_layer_id]));
                    ++m_idle_cache->reused;
                    continue;
                }
                saved.entry = state;
                saved.inputs = std::move(inputs);
            }
            saved.filament.clear();
        }
        get_wall_skip_points(layer);

        //int idx = first_toolchange_to_nonsoluble(layer.tool_changes);
        WipeTower::ToolChangeResult finish_layer_tcr;

        auto get_wall_filament_for_this_layer = [this, &layer, &wall_filament]() -> int {
            // Keep the current filament for tower completion on layers without tool changes.
            if (layer.tool_changes.empty())
                return -1;

            if (m_wipe_tower_filament > 0) {
                const int selected = m_wipe_tower_filament - 1;
                const bool available = layer.tool_changes.front().old_tool == selected ||
                    std::any_of(layer.tool_changes.begin(), layer.tool_changes.end(),
                                [selected](const WipeTowerInfo::ToolChange &change) { return change.new_tool == selected; });
                if (!available || !is_valid_last_layer(selected))
                    throw SlicingError(_u8L("The selected wipe tower filament cannot print the tower wall on this layer."));
                return selected;
            }

            int candidate_id = -1;
            for (size_t idx = 0; idx < layer.tool_changes.size(); ++idx) {
                if (idx == 0) {
                    if (layer.tool_changes[idx].old_tool == wall_filament && is_valid_last_layer(layer.tool_changes[idx].old_tool))
                        return wall_filament;
                    else if (m_filpar[layer.tool_changes[idx].old_tool].category == m_filpar[wall_filament].category &&
                             is_valid_last_layer(layer.tool_changes[idx].old_tool)) {
                        candidate_id = layer.tool_changes[idx].old_tool;
                    }
                }
                if (layer.tool_changes[idx].new_tool == wall_filament) {
                    return wall_filament;
                }

                if ((candidate_id == -1) && (m_filpar[layer.tool_changes[idx].new_tool].category == m_filpar[wall_filament].category))
                    candidate_id = layer.tool_changes[idx].new_tool;
            }
            return candidate_id == -1 ? layer.tool_changes[0].new_tool : candidate_id;
        };

        int wall_idx = get_wall_filament_for_this_layer();

         // this layer has no tool_change
        if (wall_idx == -1 && layer.extra_interlayer_wipe && layer.extra_interlayer_wipe_tool != size_t(-1))
            wall_idx = int(layer.extra_interlayer_wipe_tool);

        if (wall_idx == -1) {
            bool need_insert_solid_infill = false;
            for (const WipeTower::WipeTowerBlock& block : m_wipe_tower_blocks) {
                if (block.solid_infill[m_cur_layer_id] && (block.filament_adhesiveness_category != m_filament_categories[m_current_tool])) {
                    need_insert_solid_infill = true;
                    break;
                }
            }

            if (need_insert_solid_infill) {
                wall_idx = m_current_tool;
            } else {
                finish_layer_tcr = finish_layer_new(true, layer.extruder_fill);
                std::for_each(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
                              [this](WipeTower::WipeTowerBlock& block) { block.finish_depth[this->m_cur_layer_id] = block.start_depth; });
            }
        }

        int insert_finish_layer_idx = -1;
        bool wall_printed = false;
        float layer_max_y = std::numeric_limits<float>::lowest();
        float layer_max_x = std::numeric_limits<float>::lowest();
        int   num_tool_change = int(layer.tool_changes.size());

        for (int i = 0; i < num_tool_change; ++i) {

            if (i == 0 && (layer.tool_changes[i].old_tool == wall_idx)) {
                finish_layer_tcr = finish_layer_new(true, false, false);//不生成格子
                wall_printed = true;
            }

           const auto* block = get_block_by_category(m_filpar[layer.tool_changes[i].new_tool].category, false);
            int         id    = std::find_if(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
                                             [&](const WipeTower::WipeTowerBlock& b) { return &b == block; }) -
                     m_wipe_tower_blocks.begin();
            bool solid_toolchange = solid_blocks_id.count(id);

            const auto* block2 = get_block_by_category(m_filpar[layer.tool_changes[i].old_tool].category, false);
            id                 = std::find_if(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
                                              [&](const WipeTower::WipeTowerBlock& b) { return &b == block2; }) -
                 m_wipe_tower_blocks.begin();
            bool solid_nozzlechange = solid_blocks_id.count(id);

            const auto& entry = layer.tool_changes[i];
            layer_result.emplace_back(generate_tool_change(entry.new_tool, solid_toolchange, solid_nozzlechange,
                                                           layer.shared_by_print_layers ? &entry : nullptr));
            if (i == 0 && (layer.tool_changes[i].old_tool == wall_idx)) {
            } else if (layer.tool_changes[i].new_tool == wall_idx && (m_wipe_tower_filament == 0 || !wall_printed)) {
               finish_layer_tcr = finish_layer_new(true, false, false);
               insert_finish_layer_idx = i;
               wall_printed = true;
            }
        }

       std::unordered_set<int> next_solid_blocks_id;
       if (wall_idx != -1) {
            if (layer.tool_changes.empty()) {
                finish_layer_tcr = finish_layer_new(true, false, false);
            }

            for (WipeTower::WipeTowerBlock& block : m_wipe_tower_blocks) {
                block.finish_depth[m_cur_layer_id] = block.start_depth + block.depth;
                if (block.cur_depth + EPSILON >= block.start_depth + block.layer_depths[m_cur_layer_id] - m_layout_width) {
                    continue;
                }
                int id = std::find_if(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
                                      [&](const WipeTower::WipeTowerBlock& b) { return &b == &block; }) -
                         m_wipe_tower_blocks.begin();
                bool interface_solid       = solid_blocks_id.count(id);
                int  finish_layer_filament = -1;
                if (block.last_filament_change_id != -1) {
                    finish_layer_filament = block.last_filament_change_id;
                } else if (block.last_nozzle_change_id != -1) {
                    finish_layer_filament = block.last_nozzle_change_id;
                }

                if (!layer.tool_changes.empty()) {
                    WipeTower::WipeTowerBlock* last_layer_finish_block = get_block_by_category(get_filament_category(
                                                                                        layer.tool_changes.front().old_tool),
                                                                                    false);
                    if (last_layer_finish_block && last_layer_finish_block->block_id == block.block_id && finish_layer_filament == -1)
                        finish_layer_filament = layer.tool_changes.front().old_tool;
                }

                if (finish_layer_filament == -1) {
                    finish_layer_filament = wall_idx;
                }
                // Cancel the block of the last layer
                if (!is_valid_last_layer(finish_layer_filament))
                    continue;
                const float fill_inset = wipe_inset(finish_layer_filament, is_first_layer());
                if (m_wipe_tower_width <= 2.f * fill_inset + WT_EPSILON ||
                    block.start_depth + block.layer_depths[m_cur_layer_id] - block.cur_depth <= fill_inset + WT_EPSILON)
                    continue;
                const bool print_extra_wipe = layer.extra_interlayer_wipe_depth > WT_EPSILON &&
                    layer.extra_interlayer_wipe_tool == size_t(finish_layer_filament) &&
                    block.filament_adhesiveness_category == get_filament_category(finish_layer_filament);
                const bool solid_fill = interface_solid || (block.solid_infill[m_cur_layer_id] &&
                    block.filament_adhesiveness_category != m_filament_categories[finish_layer_filament]);
                if (solid_fill) {
                    interface_solid = interface_solid && !(block.solid_infill[m_cur_layer_id] &&
                        block.filament_adhesiveness_category != m_filament_categories[finish_layer_filament]);
                    if (!interface_solid)
                        next_solid_blocks_id.insert(id);
                }
                auto fill_segment = [&](const WipeTower::WipeTowerBlock& segment) {
                    return solid_fill ? finish_block_solid(segment, finish_layer_filament, layer.extruder_fill, interface_solid)
                                      : finish_block(segment, finish_layer_filament, layer.extruder_fill);
                };

                WipeTower::ToolChangeResult finish_block_tcr;
                if (print_extra_wipe) {
                    const float wipe_start = block.start_depth + layer.extra_interlayer_wipe_start_depth;
                    const float line_width = perimeter_width_for_tool(finish_layer_filament) * m_extra_flow;
                    bool has_segment = false;
                    if (wipe_start - block.cur_depth > fill_inset + 2.f * line_width) {
                        WipeTower::WipeTowerBlock lower_segment = block;
                        lower_segment.layer_depths[m_cur_layer_id] = wipe_start - block.start_depth;
                        finish_block_tcr = fill_segment(lower_segment);
                        has_segment = true;
                    }
                    block.cur_depth = wipe_start;
                    WipeTower::ToolChangeResult wipe_tcr = extra_interlayer_wipe(block, finish_layer_filament);
                    finish_block_tcr = has_segment ? merge_tcr(finish_block_tcr, wipe_tcr) : std::move(wipe_tcr);
                    if (block.start_depth + block.layer_depths[m_cur_layer_id] - block.cur_depth >
                        fill_inset + 2.f * line_width) {
                        WipeTower::ToolChangeResult upper_segment = fill_segment(block);
                        finish_block_tcr = merge_tcr(finish_block_tcr, upper_segment);
                    }
                } else {
                    finish_block_tcr = fill_segment(block);
                }
                block.finish_depth[m_cur_layer_id] = solid_fill ? block.start_depth + block.depth : block.cur_depth;

                bool has_inserted = false;
                {
                    auto fc_iter = std::find_if(layer_result.begin(), layer_result.end(),
                                                [&finish_layer_filament](const WipeTower::ToolChangeResult& item) {
                                                    return item.new_tool == finish_layer_filament;
                                                });
                    if (fc_iter != layer_result.end()) {
                        *fc_iter     = merge_tcr(*fc_iter, finish_block_tcr);
                        has_inserted = true;
                    }
                }

                if (block.last_filament_change_id == -1 && !has_inserted) {
                    auto nc_iter = std::find_if(layer_result.begin(), layer_result.end(),
                                                [&finish_layer_filament](const WipeTower::ToolChangeResult& item) {
                                                    return item.initial_tool == finish_layer_filament;
                                                });
                    if (nc_iter != layer_result.end()) {
                        *nc_iter     = merge_tcr(finish_block_tcr, *nc_iter);
                        has_inserted = true;
                    }
                }

                if (!has_inserted) {
                    if (finish_block_tcr.gcode.empty())
                        finish_block_tcr = finish_block_tcr;
                    else
                        finish_layer_tcr = merge_tcr(finish_layer_tcr, finish_block_tcr);
                }
            }
        }

        //record the contact layers of different categories
        solid_blocks_id = next_solid_blocks_id;

        if (layer_result.empty()) {
            // there is nothing to merge finish_layer with
            layer_result.emplace_back(std::move(finish_layer_tcr));
        }
        else {
            if (insert_finish_layer_idx == -1) {
                layer_result[0] = merge_tcr(finish_layer_tcr, layer_result[0]);
            }
            else
                layer_result[insert_finish_layer_idx] = merge_tcr(layer_result[insert_finish_layer_idx], finish_layer_tcr);
        }

        // Restore the legacy per-layer bounds after all wall/block results have been merged.
        std::vector<std::pair<Vec2f, Vec2f>> outer_wall_wipe_segments;
        for (const auto& tcr : layer_result) {
            layer_max_x = std::max(layer_max_x, tcr.m_wipe_max_x);
            layer_max_y = std::max(layer_max_y, tcr.m_wipe_max_y);
            if (!tcr.outer_wall_wipe_segments.empty())
                outer_wall_wipe_segments = tcr.outer_wall_wipe_segments;
        }
        // Empty writers have no extrema; keep their placeholders at an actual tower position.
        if (layer_max_x == std::numeric_limits<float>::lowest())
            layer_max_x = layer_result.front().start_pos.x();
        if (layer_max_y == std::numeric_limits<float>::lowest())
            layer_max_y = layer_result.front().start_pos.y();
        for (auto& tcr : layer_result) {
            tcr.outer_wall_wipe_segments = outer_wall_wipe_segments;
            tcr.m_wipe_max_y = layer_max_y;
            tcr.m_wipe_max_x = layer_max_x;
            tcr.extra_interlayer_wipe = layer.extra_interlayer_wipe;
        }
        if (checkpoint) {
            checkpoint->exit = state;
            checkpoint->finish_depths.clear();
            for (const auto& block : m_wipe_tower_blocks)
                checkpoint->finish_depths.push_back(block.finish_depth[m_cur_layer_id]);
            checkpoint->solid_blocks.assign(solid_blocks_id.begin(), solid_blocks_id.end());
            const auto wall = m_outer_wall.find(m_z_pos);
            checkpoint->walls = wall == m_outer_wall.end() ? Polylines{} : wall->second;
        }
        result.emplace_back(std::move(layer_result));
	}
}

std::vector<std::pair<float, float>> WipeTowerCreality::get_z_and_depth_pairs() const
{
    std::vector<std::pair<float, float>> out = {{0.f, m_wipe_tower_depth}};
    for (const WipeTowerInfo& wti : m_plan) {
        assert(wti.depth < wti.depth + WT_EPSILON);
        if (wti.depth < out.back().second - WT_EPSILON)
            out.emplace_back(wti.z, wti.depth);
    }
    if (out.back().first < m_wipe_tower_height - WT_EPSILON)
        out.emplace_back(m_wipe_tower_height, 0.f);
    return out;
}


void WipeTowerCreality::generate_wipe_tower_blocks()
{
    // 1. generate all layer depth
    m_all_layers_depth.clear();
    m_all_layers_depth.resize(m_plan.size());
    m_cur_layer_id = 0;
    for (auto& info : m_plan) {
        for (const WipeTowerInfo::ToolChange& tool_change : info.tool_changes) {
            if (is_in_same_extruder(tool_change.old_tool, tool_change.new_tool)) {
                int filament_adhesiveness_category = get_filament_category(tool_change.new_tool);
                add_depth_to_block(tool_change.new_tool, filament_adhesiveness_category, tool_change.required_depth);
            } else {
                int old_filament_category = get_filament_category(tool_change.old_tool);
                add_depth_to_block(tool_change.old_tool, old_filament_category, tool_change.nozzle_change_depth, true);
                int new_filament_category = get_filament_category(tool_change.new_tool);
                add_depth_to_block(tool_change.new_tool, new_filament_category,
                                   tool_change.required_depth - tool_change.nozzle_change_depth);
            }
        }
        if (info.extra_interlayer_wipe_depth > WT_EPSILON && info.extra_interlayer_wipe_tool != size_t(-1))
            add_depth_to_block(int(info.extra_interlayer_wipe_tool),
                               get_filament_category(int(info.extra_interlayer_wipe_tool)),
                               info.extra_interlayer_wipe_start_depth + info.extra_interlayer_wipe_depth);
        ++m_cur_layer_id;
    }

    // 2. generate all layer depth
    std::vector<std::unordered_map<int, float>> all_layer_category_to_depth(m_plan.size());
    for (size_t layer_id = 0; layer_id < m_all_layers_depth.size(); ++layer_id) {
        const auto&                     layer_blocks      = m_all_layers_depth[layer_id];
        std::unordered_map<int, float>& category_to_depth = all_layer_category_to_depth[layer_id];
        for (auto block : layer_blocks) {
            category_to_depth[block.category] = block.depth; // m_all_layers_depth    bambu是统一值
        }
    }

    // 3. generate wipe tower block
    m_wipe_tower_blocks.clear();
    for (int layer_id = 0; layer_id < all_layer_category_to_depth.size(); ++layer_id) {
        const auto& layer_category_depths = all_layer_category_to_depth[layer_id];
        for (auto iter = layer_category_depths.begin(); iter != layer_category_depths.end(); ++iter) {
            auto* block = get_block_by_category(iter->first, true);
            if (block->layer_depths.empty()) {
                block->layer_depths.resize(all_layer_category_to_depth.size(), 0);
                block->solid_infill.resize(all_layer_category_to_depth.size(), false);
                block->finish_depth.resize(all_layer_category_to_depth.size(), 0);
            }
            block->depth                  = std::max(block->depth, iter->second);
            block->layer_depths[layer_id] = iter->second;
        }
    }

    // add solid infill flag
    int solid_infill_layer = 4;
    for (WipeTower::WipeTowerBlock& block : m_wipe_tower_blocks) {
        for (int layer_id = 0; layer_id < all_layer_category_to_depth.size(); ++layer_id) {
            std::unordered_map<int, float>& category_to_depth = all_layer_category_to_depth[layer_id];
            if (is_approx(category_to_depth[block.filament_adhesiveness_category], 0.f)) {
                int layer_count = solid_infill_layer;
                while (layer_count > 0) {
                    if (layer_id + layer_count < all_layer_category_to_depth.size()) {
                        std::unordered_map<int, float>& up_layer_depth = all_layer_category_to_depth[layer_id + layer_count];
                        if (!is_approx(up_layer_depth[block.filament_adhesiveness_category], 0.f)) {
                            block.solid_infill[layer_id] = true;
                            break;
                        }
                    }
                    --layer_count;
                }
            }
        }
    }

    // 4. get real depth for every layer
    for (int layer_id = m_plan.size() - 1; layer_id >= 0; --layer_id) {
        m_plan[layer_id].depth = 0;
        for (auto& block : m_wipe_tower_blocks) {
            if (layer_id < m_plan.size() - 1)
                block.layer_depths[layer_id] = std::max(block.layer_depths[layer_id], block.layer_depths[layer_id + 1]);
            m_plan[layer_id].depth += block.layer_depths[layer_id];
        }
    }

    // Extra terminal layers have no tool change above them to propagate a footprint downward from.
    // Keep the previous physical tower footprint so these layers remain printable.
    for (size_t layer_id = 1; layer_id < m_plan.size(); ++layer_id) {
        if (!m_plan[layer_id].extra_interlayer_wipe)
            continue;

        m_plan[layer_id].depth = 0.f;
        for (WipeTower::WipeTowerBlock& block : m_wipe_tower_blocks) {
            block.layer_depths[layer_id] = std::max(block.layer_depths[layer_id], block.layer_depths[layer_id - 1]);
            if (m_plan[layer_id].extra_interlayer_wipe_depth > WT_EPSILON &&
                m_plan[layer_id].extra_interlayer_wipe_tool != size_t(-1) &&
                get_filament_category(int(m_plan[layer_id].extra_interlayer_wipe_tool)) ==
                    block.filament_adhesiveness_category)
                block.layer_depths[layer_id] = std::max(block.layer_depths[layer_id],
                    m_plan[layer_id].extra_interlayer_wipe_start_depth +
                    m_plan[layer_id].extra_interlayer_wipe_depth);
            m_plan[layer_id].depth += block.layer_depths[layer_id];
        }
    }

    if (m_wipe_tower_framework) {
        for (int layer_id = 1; layer_id < m_plan.size(); ++layer_id) {
            m_plan[layer_id].depth = 0;
            for (auto& block : m_wipe_tower_blocks) {
                block.layer_depths[layer_id] = block.layer_depths[0];
                m_plan[layer_id].depth += block.layer_depths[layer_id];
            }
        }
    }
}

void WipeTowerCreality::reset_block_status()
{
    for (auto& block : m_wipe_tower_blocks) {
        block.cur_depth               = block.start_depth;
        block.last_filament_change_id = -1;
        block.last_nozzle_change_id   = -1;
    }
}

bool WipeTowerCreality::is_in_same_extruder(int filament_id_1, int filament_id_2)
{
    if (filament_id_1 >= m_filament_map.size() || filament_id_2 >= m_filament_map.size())
        return true;

    return m_filament_map[filament_id_1] == m_filament_map[filament_id_2];
}

void WipeTowerCreality::add_depth_to_block(int filament_id, int filament_adhesiveness_category, float depth, bool is_nozzle_change)
{
    std::vector<WipeTower::BlockDepthInfo>& layer_depth = m_all_layers_depth[m_cur_layer_id];
    auto                                    iter        = std::find_if(layer_depth.begin(), layer_depth.end(),
                                                                       [&filament_adhesiveness_category](const WipeTower::BlockDepthInfo& item) {
                                 return item.category == filament_adhesiveness_category;
                             });

    if (iter != layer_depth.end()) {
        iter->depth += depth;
        if (is_nozzle_change)
            iter->nozzle_change_depth += depth;
    } else {
        WipeTower::BlockDepthInfo new_block;
        new_block.category = filament_adhesiveness_category;
        new_block.depth    = depth;
        if (is_nozzle_change)
            new_block.nozzle_change_depth += depth;
        layer_depth.emplace_back(std::move(new_block));
    }
}

int WipeTowerCreality::get_filament_category(int filament_id)
{
    if (filament_id >= m_filament_categories.size())
        return 0;
    return m_filament_categories[filament_id];
}

WipeTower::WipeTowerBlock* WipeTowerCreality::get_block_by_category(int filament_adhesiveness_category, bool create)
{
    auto iter = std::find_if(m_wipe_tower_blocks.begin(), m_wipe_tower_blocks.end(),
                             [&filament_adhesiveness_category](const WipeTower::WipeTowerBlock& item) {
                                 return item.filament_adhesiveness_category == filament_adhesiveness_category;
                             });

    if (iter != m_wipe_tower_blocks.end()) {
        return &(*iter);
    }

    if (create) {
        WipeTower::WipeTowerBlock new_block;
        new_block.block_id                       = m_wipe_tower_blocks.size();
        new_block.filament_adhesiveness_category = filament_adhesiveness_category;
        m_wipe_tower_blocks.emplace_back(new_block);
        return &m_wipe_tower_blocks.back();
    }

    return nullptr;
}

void WipeTowerCreality::update_all_layer_depth(float wipe_tower_depth)
{
    m_wipe_tower_depth = 0.f;
    float start_offset = m_layout_width;
    float start_depth  = start_offset;
    for (auto& block : m_wipe_tower_blocks) {
        block.start_depth = start_depth;
        start_depth += block.depth;
        m_wipe_tower_depth += block.depth;
    }
    if (m_wipe_tower_depth > 0)
        m_wipe_tower_depth += start_offset;

    if (m_uniform_tower_depth) {
        if (is_approx(m_wipe_tower_depth, 0.f))
            m_wipe_tower_depth = wipe_tower_depth;
        for (WipeTowerInfo& plan_info : m_plan) {
            plan_info.depth = m_wipe_tower_depth;
        }
    }
}

int WipeTowerCreality::get_wall_filament_for_all_layer()
{
    if (m_wipe_tower_filament > 0)
        return m_wipe_tower_filament - 1;

    std::map<int, int> category_counts;
    std::map<int, int> filament_counts;
    int                current_tool = m_current_tool;
    for (const auto& layer : m_plan) {
        if (layer.tool_changes.empty()) {
            filament_counts[current_tool]++;
            category_counts[get_filament_category(current_tool)]++;
            continue;
        }
        std::unordered_set<int> used_tools;
        std::unordered_set<int> used_category;
        for (size_t i = 0; i < layer.tool_changes.size(); ++i) {
            if (i == 0) {
                filament_counts[layer.tool_changes[i].old_tool]++;
                category_counts[get_filament_category(layer.tool_changes[i].old_tool)]++;
                used_tools.insert(layer.tool_changes[i].old_tool);
                used_category.insert(get_filament_category(layer.tool_changes[i].old_tool));
            }
            if (!used_category.count(get_filament_category(layer.tool_changes[i].new_tool)))
                category_counts[get_filament_category(layer.tool_changes[i].new_tool)]++;
            if (!used_tools.count(layer.tool_changes[i].new_tool))
                filament_counts[layer.tool_changes[i].new_tool]++;
            used_tools.insert(layer.tool_changes[i].new_tool);
            used_category.insert(get_filament_category(layer.tool_changes[i].new_tool));
        }
        current_tool = layer.tool_changes.empty() ? current_tool : layer.tool_changes.back().new_tool;
    }

    // std::vector<std::pair<int, int>> category_counts_vec;
    int selected_category = -1;
    int selected_count    = 0;

    for (auto iter = category_counts.begin(); iter != category_counts.end(); ++iter) {
        if (iter->second > selected_count) {
            selected_category = iter->first;
            selected_count    = iter->second;
        }
    }

    // std::sort(category_counts_vec.begin(), category_counts_vec.end(), [](const std::pair<int, int> &left, const std::pair<int, int>&
    // right) {
    //     return left.second > right.second;
    // });

    int filament_id    = -1;
    int filament_count = 0;
    for (auto iter = filament_counts.begin(); iter != filament_counts.end(); ++iter) {
        if (m_filament_categories[iter->first] == selected_category && iter->second > filament_count) {
            filament_id    = iter->first;
            filament_count = iter->second;
        }
    }
    return filament_id;
}

bool WipeTowerCreality::is_valid_last_layer(int tool) const
{
    int nozzle_id = -1;
    if (tool >= 0 && tool < m_filament_map.size())
        nozzle_id = m_filament_map[tool] - 1;
    if (nozzle_id < 0 || nozzle_id >= m_printable_height.size())
        return true;
    if (m_last_layer_id[nozzle_id] == m_cur_layer_id && m_z_pos > m_printable_height[nozzle_id])
        return false;
    return true;
}

WipeTower::ToolChangeResult WipeTowerCreality::extra_interlayer_wipe(WipeTower::WipeTowerBlock& block, int filament_id)
{
    const float planned_depth = m_layer_info->extra_interlayer_wipe_depth;
    const float padding = wipe_padding(filament_id, false);
    const float inset = wipe_inset(filament_id, false);
    const float wipe_depth = planned_depth - 2.f * padding;
    const float line_width = perimeter_width_for_tool(filament_id);
    WipeTowerWriterCreality writer(m_layer_height, line_width, m_gcode_flavor, m_filpar);
    writer.set_extrusion_flow(extrusion_flow())
        .set_z(m_z_pos)
        .set_initial_tool(filament_id)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));

    const WipeTower::box_coordinates wipe_box(
        Vec2f(inset, block.cur_depth + padding), m_wipe_tower_width - 2.f * inset, wipe_depth);
    writer.set_initial_position(wipe_box.ld, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);
    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
    writer.append("; CP EXTRA INTERLAYER WIPE\n");
    toolchange_Wipe(writer, wipe_box, m_layer_info->extra_interlayer_wipe_volume, false);
    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");

    block.cur_depth += planned_depth;
    if (filament_id < m_used_filament_length.size())
        add_used_filament(filament_id, writer.get_and_reset_used_filament_length());
    return construct_block_tcr(writer, false, filament_id, false);
}
WipeTower::ToolChangeResult WipeTowerCreality::finish_block(const WipeTower::WipeTowerBlock& block, int filament_id, bool extrude_fill)
{
    const float tool_flow = extrusion_flow_for_tool(filament_id, m_layer_height);
    const float perimeter_width = perimeter_width_for_tool(filament_id);
    WipeTowerWriterCreality writer(m_layer_height, perimeter_width, m_gcode_flavor, m_filpar);
    writer.set_extrusion_flow(tool_flow)
        .set_z(m_z_pos)
        .set_initial_tool(filament_id)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
    writer.append(";avoiding_repeat_unretract\n");

    // Slow down on the 1st layer.
    bool first_layer = is_first_layer();
    // Limit non-first-layer completion by the configured tower speed.
    float feedrate = first_layer
        ? std::min(m_first_layer_speed * 60.f, m_max_speed)
        : std::min(60.f * m_filpar[filament_id].max_e_speed / tool_flow,
                   m_wipe_tower_max_purge_speed * 60.f);

    const float inset = wipe_inset(filament_id, first_layer);

    WipeTower::box_coordinates fill_box(Vec2f(0, 0), 0, 0);
    fill_box = WipeTower::box_coordinates(Vec2f(inset,  block.cur_depth),
                                          m_wipe_tower_width - 2.f * inset,
                               block.start_depth + block.layer_depths[m_cur_layer_id] - block.cur_depth - inset);

    const float line_width = purge_lines().width(perimeter_width, first_layer);
    // fill_box already keeps the frame tangent to, but not overlapping, the public tower wall.
    const WipeTower::box_coordinates block_wall_box = fill_box;
    Vec2f initial_pos = m_left_to_right ? fill_box.ru : fill_box.lu;
    if (block_wall_box.ru.y() - block_wall_box.rd.y() > WT_EPSILON)
        initial_pos = m_left_to_right ? block_wall_box.ru : block_wall_box.lu;
    writer.set_initial_position(initial_pos, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);



    float retract_length = m_filpar[filament_id].retract_length;
    float retract_speed  = m_filpar[filament_id].retract_speed * 60;
    /* if (m_no_sparse_layers) {
        writer.travel(writer.pos(), m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
        writer.retract(-retract_length, retract_speed);
    } else {
        writer.travel(writer.pos(), m_travel_speed * 60.f);
    }*/

    writer.travel(writer.pos(), m_travel_speed * 60.f);
    writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
    writer.retract(-retract_length, retract_speed); // 装填

    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_width(filament_id, m_layer_height, line_width));
        writer.change_analyzer_line_width(line_width);
    }

    bool toolchanges_on_layer = m_layer_info->toolchanges_depth() > WT_EPSILON;

    std::vector<Vec2f> finish_rect_wipe_path;
    // inner perimeter of the sparse section, if there is space for it:
    if (block_wall_box.ru.y() - block_wall_box.rd.y() > WT_EPSILON) {
        //writer.rectangle_fill_box(fill_box.ld, fill_box.rd.x() - fill_box.ld.x(), fill_box.ru.y() - fill_box.rd.y(), retract_length,
        //                          retract_speed, feedrate);//格子外框
       // writer.retract(-retract_length, retract_speed);
        writer.rectangle_fill_box(this, block_wall_box, finish_rect_wipe_path, retract_length, retract_speed, feedrate);//格子外框
    }

    WipeTower::box_coordinates wt_box(block_wall_box.ld, block_wall_box.ru.x() - block_wall_box.lu.x(), block_wall_box.ru.y() - block_wall_box.rd.y());
    wt_box = align_perimeter(wt_box);

    // Now prepare future wipe. box contains rectangle that was extruded last (ccw).逆时针
    Vec2f target = (writer.pos() == wt_box.ld ?
                        wt_box.rd :
                        (writer.pos() == wt_box.rd ? wt_box.ru : (writer.pos() == wt_box.ru ? wt_box.lu : wt_box.ld)));

    // Extrude infill to support the material to be printed above.
    const float dy    = (fill_box.lu.y() - fill_box.ld.y() - line_width);
    float       left  = fill_box.lu.x() + 2 * line_width;
    float       right = fill_box.ru.x() - 2 * line_width;
    if (extrude_fill && dy > line_width) {
        float distance = (fill_box.ld - writer.pos()).norm();
        if (distance > line_width) {
            const bool has_frame_wipe_path =
                finish_rect_wipe_path.size() == 2 &&
                finish_rect_wipe_path.front() == writer.pos() &&
                finish_rect_wipe_path.front() != finish_rect_wipe_path.back();
            const Vec2f& frame_wipe_target = has_frame_wipe_path ? finish_rect_wipe_path.back() : target;
            writer.add_wipe_group(Vec2f(writer.x(), writer.y()), frame_wipe_target);
            writer.append(";wipe_finish_path\n");//框结束擦拭，为打印栅格填充做准备
            writer.set_feedrate(retract_speed);
        }

        writer.travel(fill_box.ld + Vec2f(line_width * 2, 0.f), feedrate)
            .append(";---------------\n"
                    "; CP EMPTY GRID START\n")
            .comment_with_value(" level #", m_num_layer_changes + 1);
        if (distance > perimeter_width) {

            writer.retract(-retract_length, retract_speed);
        }
        // Is there a soluble filament wiped/rammed at the next layer?
        // If so, the infill should not be sparse.
        bool solid_infill = m_layer_info + 1 == m_plan.end() ?
                                false :
                                std::any_of((m_layer_info + 1)->tool_changes.begin(), (m_layer_info + 1)->tool_changes.end(),
                                            [this](const WipeTowerInfo::ToolChange& tch) {
                                                return m_filpar[tch.new_tool].is_soluble || m_filpar[tch.old_tool].is_soluble;
                                            });
        solid_infill |= first_layer && m_adhesion;

        if (solid_infill) {
            float sparse_factor = 1.5f; // 1=solid, 2=every other line, etc.
            if (first_layer) {          // the infill should touch perimeters
                left -= line_width;
                right += line_width;
                sparse_factor = 1.f;
            }
            float y       = fill_box.ld.y() + line_width;
            int   n       = dy / (line_width * sparse_factor);
            float spacing = n > 1 ? (dy - line_width) / (n - 1) : 0.f;
            int   i       = 0;

            //finish_rect_wipe_path.clear();
            for (i = 0; i < n; ++i) {
                writer.extrude(writer.x(), y, feedrate).extrude(i % 2 ? left : right, y);
                //finish_rect_wipe_path.emplace_back(Vec2f(writer.x(), y));
                y = y + spacing;
            }
            //writer.extrude(writer.x(), fill_box.lu.y());
            //finish_rect_wipe_path.emplace_back(writer.x(), fill_box.lu.y());
            //添加擦拭路径
            //writer/*.add_wipe_point(writer.x(), writer.y())*/
            //    .add_wipe_point(writer.x(), writer.y() - line_width)
            //    .add_wipe_point(!m_left_to_right ? m_wipe_tower_width : 0.f, writer.y() - line_width);
            //writer.add_wipe_point(writer.x(), writer.y()).add_wipe_point(!m_left_to_right ? m_wipe_tower_width : 0.f, writer.y());
            //writer.retract(retract_length * 0.7, retract_speed);
            writer.add_wipe_group(Vec2f(writer.x(), writer.y()), Vec2f(!m_left_to_right ? m_wipe_tower_width : 0.f, writer.y()));
            writer.append(";wipe_finish_path\n");
            writer.set_feedrate(retract_speed);

        } else {
            // Extrude an inverse U at the left of the region and the sparse infill.
            writer.extrude(fill_box.lu + Vec2f(line_width * 2, 0.f), feedrate);

            const int   n  = 1 + int((right - left) / sparse_grid_spacing());
            const float dx = (right - left) / n;
            for (int i = 1; i <= n; ++i) {
                float x = left + dx * i;
                writer.travel(x, writer.y());
                writer.extrude(x, i % 2 ? fill_box.rd.y() : fill_box.ru.y());
            }
            finish_rect_wipe_path.clear();
            // BBS: add wipe_path for this case: only with finish rectangle
            finish_rect_wipe_path.emplace_back(writer.pos());
            finish_rect_wipe_path.emplace_back(Vec2f(left + dx * n, n % 2 ? fill_box.ru.y() : fill_box.rd.y()));

                // BBS: add wipe_path for this case: only with finish rectangle
            if (finish_rect_wipe_path.size() == 2 && finish_rect_wipe_path[0] == writer.pos())
                target = finish_rect_wipe_path[1];
            // 添加擦拭路径
            //writer.add_wipe_point(writer.x(), writer.y()).add_wipe_point(target);
            //writer.retract(retract_length * 0.7, retract_speed);
            writer.add_wipe_group(Vec2f(writer.x(), writer.y()), target);
            writer.append(";wipe_finish_path\n");
            writer.set_feedrate(retract_speed);
        }

        writer.append("; CP EMPTY GRID END\n"
                      ";-------------\n\n\n\n\n\n\n");
    }

    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_tool(filament_id, m_layer_height));
        writer.change_analyzer_line_width(perimeter_width);
    }

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");

    // Ask our writer about how much material was consumed.
    // Skip this in case the layer is sparse and config option to not print sparse layers is enabled.
    if (!m_no_sparse_layers || toolchanges_on_layer)
        if (filament_id < m_used_filament_length.size())
            add_used_filament(filament_id, writer.get_and_reset_used_filament_length());

    return construct_tcr(writer, false, filament_id, true, 0.f);
}

WipeTower::ToolChangeResult WipeTowerCreality::finish_block_solid(const WipeTower::WipeTowerBlock& block,
                                                          int                   filament_id,
                                                          bool                  extrude_fill,
                                                          bool                  interface_solid)
{
    const float tool_flow = extrusion_flow_for_tool(filament_id, m_layer_height);
    const float perimeter_width = perimeter_width_for_tool(filament_id);
    float layer_height = m_layer_height;
    float e_flow       = tool_flow;
    const float support_height = std::min(0.2f, m_filpar[filament_id].max_layer_height);
    if (m_cur_layer_id > 1 && !block.solid_infill[m_cur_layer_id - 1] && m_layer_height < support_height) {
        layer_height = support_height;
        e_flow = extrusion_flow_for_tool(filament_id, layer_height);
    }

    WipeTowerWriterCreality writer(layer_height, perimeter_width, m_gcode_flavor, m_filpar);
    writer.set_extrusion_flow(e_flow)
        .set_z(m_z_pos)
        .set_initial_tool(filament_id)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));

    //set_for_wipe_tower_writer(writer);

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n");
    // toolchange_Change(writer, m_current_tool, "", m_travel_speed * 60.f); // Change the tool, set a speed override for soluble and flex materials.

    // Slow down on the 1st layer.
    bool first_layer = is_first_layer();
    // Limit non-first-layer completion by the configured tower speed.
    float feedrate = first_layer
        ? std::min(m_first_layer_speed * 60.f, m_max_speed)
        : std::min(60.f * m_filpar[filament_id].max_e_speed / e_flow,
                   m_wipe_tower_max_purge_speed * 60.f);

    // Keep the interface slowdown within the calculated speed limit.
    if (interface_solid)
        feedrate = std::min(feedrate, 20.f * 60.f);

    const float inset = wipe_inset(filament_id, first_layer);
    WipeTower::box_coordinates fill_box(Vec2f(0, 0), 0, 0);
    fill_box = WipeTower::box_coordinates(Vec2f(inset, block.cur_depth), m_wipe_tower_width - 2.f * inset,
                               block.start_depth + block.layer_depths[m_cur_layer_id] - block.cur_depth - inset);

    const float line_width = purge_lines().width(perimeter_width, first_layer);
    // For increased wipe-line spacing, keep the block frame one line inside the public tower wall.
    const WipeTower::box_coordinates block_wall_box =
        m_extra_spacing > 1.f + WT_EPSILON ? fill_box : expand_wipe_block_box(fill_box, line_width);
    Vec2f initial_pos = m_left_to_right ? fill_box.rd : fill_box.ld;
    if (block_wall_box.ru.y() - block_wall_box.rd.y() > line_width - WT_EPSILON)
        initial_pos = m_left_to_right ? block_wall_box.rd : block_wall_box.ld;
    writer.set_initial_position(initial_pos, m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);


    /* if (m_no_sparse_layers) {
        writer.travel(writer.pos(), m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
    } else {
        writer.travel(writer.pos(), m_travel_speed * 60.f);
    }*/
    writer.travel(writer.pos(), m_travel_speed * 60.f);
    writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");

    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_width(filament_id, layer_height, line_width));
        writer.change_analyzer_line_width(line_width);
    }

    float retract_speed  = m_filpar[filament_id].retract_speed * 60;
    float retract_length = m_filpar[filament_id].retract_length;
    writer.retract(-retract_length, retract_speed);

    m_left_to_right           = !m_left_to_right;
    bool toolchanges_on_layer = m_layer_info->toolchanges_depth() > WT_EPSILON;

    // Extrude infill to support the material to be printed above.
    const float        dy    = (fill_box.lu.y() - fill_box.ld.y());
    float              left  = fill_box.lu.x();
    float              right = fill_box.ru.x();
    std::vector<Vec2f> finish_rect_wipe_path;
    if (block_wall_box.ru.y() - block_wall_box.rd.y() > line_width - WT_EPSILON)
        writer.rectangle_fill_box(this, block_wall_box, finish_rect_wipe_path, retract_length, retract_speed, feedrate);
    writer.travel(Vec2f(m_left_to_right ? left : right, fill_box.ld.y()), feedrate);
    {
        writer
            .append(";----------------\n"
                    "; CP EMPTY GRID START\n")
            .comment_with_value(" level #", m_num_layer_changes + 1);

        float y       = fill_box.ld.y();
        int   n       = int(dy / line_width) + 1;
        float spacing = line_width;
        int   i       = 0;
        for (i = 0; i < n; ++i) {
            writer.extrude(m_left_to_right ? right : left, writer.y(), feedrate);
            if (i == n - 1) {
                writer.add_wipe_point(writer.pos()).add_wipe_point(Vec2f(m_left_to_right ? left : right, writer.y()));
                finish_rect_wipe_path.emplace_back(Vec2f(m_left_to_right ? left : right, writer.y()));
                break;
            }
            m_left_to_right = !m_left_to_right;
            y               = y + spacing;
            writer.extrude(writer.x(), y, feedrate);
        }

        writer.append("; CP EMPTY GRID END\n"
                      ";---------------\n\n\n\n\n\n\n");
    }



    writer.add_wipe_group(Vec2f(writer.x(), writer.y()), finish_rect_wipe_path.back());
    writer.append(";wipe_finish_path\n"); // 框结束擦拭，为打印栅格填充做准备
    writer.set_feedrate(retract_speed);


    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_tool(filament_id, layer_height));
        writer.change_analyzer_line_width(perimeter_width);
    }

    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n");

    //writer.retract(retract_length, retract_speed);

    // Ask our writer about how much material was consumed.
    // Skip this in case the layer is sparse and config option to not print sparse layers is enabled.
    if (!m_no_sparse_layers || toolchanges_on_layer)
        if (filament_id < m_used_filament_length.size())
            add_used_filament(filament_id, writer.get_and_reset_used_filament_length());

    return construct_block_tcr(writer, false, filament_id, true);
}

WipeTower::ToolChangeResult WipeTowerCreality::finish_layer_new(bool extrude_perimeter, bool extrude_fill, bool extrude_fill_wall,
                                                               bool continuous_serpentine)
{
    const float perimeter_width = perimeter_width_for_tool(m_current_tool);
    assert(!this->layer_finished());
    m_current_layer_finished = true;

    size_t old_tool = m_current_tool;

    WipeTowerWriterCreality writer(m_layer_height, perimeter_width, m_gcode_flavor, m_filpar);
    writer.set_extrusion_flow(extrusion_flow())
        .set_z(m_z_pos)
        .set_initial_tool(m_current_tool)
        .set_y_shift(m_y_shift - (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f));

    writer.append(";avoiding_repeat_unretract\n");

    // Slow down on the 1st layer.
    // If spare layers are excluded -> if 1 or less toolchange has been done, it must be still the first layer, too. So slow down.
    bool  first_layer   = is_first_layer() || (m_num_tool_changes <= 1 && m_no_sparse_layers);
    float feedrate      = first_layer ? m_first_layer_speed * 60.f : std::min(m_wipe_tower_max_purge_speed * 60.f, m_infill_speed * 60.f);

    const float inset = wipe_inset(m_current_tool, first_layer);

    float fill_box_depth = m_wipe_tower_depth - 2.f * inset;
    if (m_wipe_tower_blocks.size() == 1) {
        fill_box_depth = m_layer_info->depth + m_layout_width - 2.f * inset;
    }
    WipeTower::box_coordinates fill_box(Vec2f(inset, inset), m_wipe_tower_width - 2.f * inset,
                                      fill_box_depth);

    const float line_width = purge_lines().width(perimeter_width, first_layer);
    const bool has_toolchange_round_wipe_wall =
        std::any_of(m_layer_info->tool_changes.begin(), m_layer_info->tool_changes.end(),
                    [](const WipeTowerInfo::ToolChange& tc) { return tc.round_wipe_wall; });
    const bool print_standalone_round_wipe_wall = m_layer_info->round_wipe_wall && !has_toolchange_round_wipe_wall;
    const WipeTower::box_coordinates fill_wall_box =
        print_standalone_round_wipe_wall ? expand_wipe_block_box(fill_box, line_width) : fill_box;
    Vec2f initial_pos = m_left_to_right ? fill_box.ru : fill_box.lu;
    if (extrude_fill_wall && fill_wall_box.ru.y() - fill_wall_box.rd.y() > line_width - WT_EPSILON)
        initial_pos = m_left_to_right ? fill_wall_box.ru : fill_wall_box.lu;
    else if (extrude_fill && (fill_box.lu.y() - fill_box.ld.y() - line_width) > line_width)
        initial_pos = fill_box.ld + Vec2f(line_width * 2, 0.f);
    writer.set_initial_position(initial_pos,  m_wipe_tower_width, m_wipe_tower_depth, m_internal_rotation);

    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;

     /* if (m_no_sparse_layers) {
       // writer.comment_with_value("test---------------", m_num_layer_changes + 1);
        writer.travel(writer.pos(), m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
        writer.retract(-retract_length, retract_speed);
    } else {
        writer.travel(writer.pos(), m_travel_speed * 60.f);
        writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
        writer.retract(-retract_length, retract_speed);
    }*/
    //writer.travel(writer.pos(), m_travel_speed * 60.f);

    writer.relative_zhop(m_z_offset, 0.0, "relative_zhop_recovery_for_firmware G1");
    if (m_no_sparse_layers) {
        writer.append(";deretraction_from_wipe_tower_zhop\n");
    }else
        writer.retract(-retract_length, retract_speed);

    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_width(m_current_tool, m_layer_height, line_width));
        writer.change_analyzer_line_width(line_width);
    }

    bool                       toolchanges_on_layer = m_layer_info->toolchanges_depth() > WT_EPSILON;
    //writer.append("[deretraction_from_wipe_tower_generator]");


    // inner perimeter of the sparse section, if there is space for it:
    std::vector<Vec2f> finish_rect_wipe_path;
    if (extrude_fill_wall) {
        if (fill_wall_box.ru.y() - fill_wall_box.rd.y() > line_width - WT_EPSILON) {
            if (print_standalone_round_wipe_wall)
                writer.append("; CP SKELETON FLUSH WIPE WALL\n");
            writer.rectangle_fill_box(this, fill_wall_box, finish_rect_wipe_path, retract_length, retract_speed, feedrate);

            Vec2f target = (writer.pos() == fill_wall_box.ld ?
                                fill_wall_box.rd :
                                (writer.pos() == fill_wall_box.rd ? fill_wall_box.ru : (writer.pos() == fill_wall_box.ru ? fill_wall_box.lu : fill_wall_box.ld)));

            // BBS: add wipe_path for this case: only with finish rectangle
            if (finish_rect_wipe_path.size() == 2 && finish_rect_wipe_path[0] == writer.pos())
                 target = finish_rect_wipe_path[1];
            writer.add_wipe_group(writer.pos(), target);
            writer.append(";wipe_finish_path\n");
            writer.set_feedrate(retract_speed);
        }
    }

    // Extrude infill to support the material to be printed above.
    const float dy    = (fill_box.lu.y() - fill_box.ld.y() - line_width);
    float       left  = fill_box.lu.x() + 2 * line_width;
    float       right = fill_box.ru.x() - 2 * line_width;
    if (extrude_fill && dy > line_width) {
        const float fill_start_inset = first_layer && print_standalone_round_wipe_wall ? 0.f : 2.f * line_width;
        writer.travel(fill_box.ld + Vec2f(fill_start_inset, 0.f), feedrate)
            .append(";--------------\n"
                    "; CP EMPTY GRID START\n")
            .comment_with_value(wipe_tower_layer_change_tag, m_num_layer_changes + 1);


        writer.retract(-retract_length, retract_speed);
        // Is there a soluble filament wiped/rammed at the next layer?
        // If so, the infill should not be sparse.
        bool solid_infill = m_layer_info + 1 == m_plan.end() ?
                                false :
                                std::any_of((m_layer_info + 1)->tool_changes.begin(), (m_layer_info + 1)->tool_changes.end(),
                                            [this](const WipeTowerInfo::ToolChange& tch) {
                                                return m_filpar[tch.new_tool].is_soluble || m_filpar[tch.old_tool].is_soluble;
                                            });
        solid_infill |= first_layer && m_adhesion;

        if (solid_infill) {
            float sparse_factor = 1.5f; // 1=solid, 2=every other line, etc.
            if (first_layer) {          // the infill should touch perimeters
                left -= line_width;
                right += line_width;
                if (print_standalone_round_wipe_wall) {
                    left -= line_width;
                    right += line_width;
                }
                sparse_factor = 1.f;
            }
            float y       = fill_box.ld.y() + line_width;
            int   n       = dy / (line_width * sparse_factor);
            float spacing = n > 1 ? (dy - line_width) / (n - 1) : 0.f;
            int   i       = 0;
            for (i = 0; i < n; ++i) {
                writer.extrude(writer.x(), y, feedrate).extrude(i % 2 ? left : right, y);
                y = y + spacing;
            }
            writer.extrude(writer.x(), fill_box.lu.y());
        } else {
            // Extrude an inverse U at the left of the region and the sparse infill.
            writer.extrude(fill_box.lu + Vec2f(line_width * 2, 0.f), feedrate);

            const int   n  = 1 + int((right - left) / sparse_grid_spacing());
            const float dx = (right - left) / n;
            for (int i = 1; i <= n; ++i) {
                float x = left + dx * i;
                if (continuous_serpentine)
                    writer.extrude(x, writer.y());
                else
                    writer.travel(x, writer.y());
                writer.extrude(x, i % 2 ? fill_box.rd.y() : fill_box.ru.y());
            }

            finish_rect_wipe_path.clear();
            // BBS: add wipe_path for this case: only with finish rectangle
            finish_rect_wipe_path.emplace_back(writer.pos());
            finish_rect_wipe_path.emplace_back(Vec2f(left + dx * n, n % 2 ? fill_box.ru.y() : fill_box.rd.y()));
        }

        writer.append("; CP EMPTY GRID END\n"
                      ";------------------\n\n\n\n\n\n\n");
    }

    if (!first_layer) {
        writer.set_extrusion_flow(extrusion_flow_for_tool(m_current_tool, m_layer_height));
        writer.change_analyzer_line_width(perimeter_width);
    }

    auto brim = WipeTowerBrim::make_layout(m_wipe_tower_brim_width, perimeter_width, m_layer_height);
    const float spacing = brim.spacing;
    WipeTower::box_coordinates wt_box = layer_wall_box(perimeter_width, extrude_fill || extrude_fill_wall);

    feedrate = first_layer ? m_first_layer_speed * 60.f : m_perimeter_speed * 60.f;

    if (first_layer)
        m_wipe_tower_brim_width_real = 0.0f;
    // outer contour (always)
    const bool use_cone = m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone;
    Polyline fitted_c;
    Polygon ordinary_wall;
    Polygon poly;
    if (use_cone) {
        poly = generate_cone_polygon(wt_box);
    } else {
        ordinary_wall = generate_rectange_polygon(wt_box.ld, wt_box.ru);
        if (m_use_closed_c_wall) {
            fitted_c = fit_closed_c_front_rear(
                m_closed_c_walls[m_cur_layer_id], ordinary_wall,
                wt_box.ld.y(), wt_box.ru.y(), m_cur_layer_id, WT_EPSILON);
            poly = sample_closed_c_wall(fitted_c);
        } else {
            poly = std::move(ordinary_wall);
        }
    }

    if ((!m_use_closed_c_wall || m_wipe_tower_gap_wall) && !use_cone && extrude_perimeter) {
        const coord_t y_shift = scaled(m_y_shift);
        if (is_first_layer()) {
            // The gap entry calculation still uses the ordinary corner-rib footprint.
            Polygon shifted_poly = m_use_closed_c_wall ? std::move(ordinary_wall) : poly;
            shifted_poly.translate(0, y_shift);
            m_base_outer_wall_box = get_extents(shifted_poly);
        } else if (!m_use_closed_c_wall && m_base_outer_wall_box.defined) {
            // Constrain in tower-local coordinates. Rotation is applied later by the writer.
            for (Point& point : poly.points) {
                point.x() = std::clamp(point.x(), m_base_outer_wall_box.min.x(), m_base_outer_wall_box.max.x());
                const coord_t shifted_y = point.y() + y_shift;
                point.y() = std::clamp(shifted_y, m_base_outer_wall_box.min.y(),
                                       m_base_outer_wall_box.max.y()) - y_shift;
            }
        }
    }

    Polylines skip_wall;
    Polygon   outer_skip_wall;
    if (m_use_closed_c_wall) {
        if (m_wipe_tower_gap_wall && !m_wall_skip_points.empty()) {
            skip_wall = contrust_gap_for_skip_points(fitted_c, m_wall_skip_points, m_wipe_tower_width,
                                                     2.5 * m_layout_width, outer_skip_wall, m_layout_width, WT_EPSILON);
        } else {
            skip_wall.push_back(std::move(fitted_c));
            outer_skip_wall = poly;
        }
    } else if (m_wipe_tower_gap_wall)
    {
        skip_wall = contrust_gap_for_skip_points(poly, m_wall_skip_points, m_wipe_tower_width, 2.5 * m_layout_width, outer_skip_wall,
            m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib && poly.points.size() > 4 ? m_layout_width : 0.);
    }
    else
    {
        skip_wall.push_back(to_polyline(poly));
        outer_skip_wall = poly;
    }

    // Keep the actual rear-wall intervals: gaps and corner ribs are already resolved here.
    std::vector<std::pair<Vec2f, Vec2f>> outer_wall_wipe_segments;
    float rear_y = std::numeric_limits<float>::lowest();
    for (const Polyline& wall : skip_wall) {
        for (size_t i = 1; i < wall.points.size(); ++i) {
            if (m_use_closed_c_wall && wall.fitting_result[i - 1].path_type != EMovePathType::Linear_move)
                continue;
            Vec2f a = unscaled<float>(wall.points[i - 1]);
            Vec2f b = unscaled<float>(wall.points[i]);
            if (std::abs(a.y() - b.y()) > WT_EPSILON ||
                std::abs(a.x() - b.x()) <= 2.f * perimeter_width)
                continue;
            if (a.y() > rear_y + WT_EPSILON) {
                rear_y = a.y();
                outer_wall_wipe_segments.clear();
            }
            if (std::abs(a.y() - rear_y) > WT_EPSILON)
                continue;
            if (a.x() < b.x())
                std::swap(a, b);
            a.x() -= perimeter_width;
            b.x() += perimeter_width;
            const Vec2f offset(0.f, 0.1f);
            outer_wall_wipe_segments.emplace_back(writer.point_rotated(a + offset), writer.point_rotated(b + offset));
        }
    }
    std::sort(outer_wall_wipe_segments.begin(), outer_wall_wipe_segments.end(),
              [](const auto& a, const auto& b) { return a.first.x() > b.first.x(); });
    std::optional<RoundedWallStart> wall_start;
    std::optional<size_t> midpoint_outline_index;
    if (m_use_closed_c_wall) {
        const bool front_wall = m_left_to_right;
        const double wall_y = front_wall ? wt_box.ld.y() : wt_box.ru.y();
        double longest = 0.;
        for (const Polyline& wall : skip_wall) {
            for (const PathFittingData& move : wall.fitting_result) {
                if (move.path_type != EMovePathType::Linear_move)
                    continue;
                const Point& a = wall.points[move.start_point_index];
                const Point& b = wall.points[move.end_point_index];
                const double length = unscaled<double>(front_wall ? b.x() - a.x() : a.x() - b.x());
                if (a.y() == b.y() && std::abs(unscaled<double>(a.y()) - wall_y) <= WT_EPSILON && length > longest) {
                    wall_start = RoundedWallStart{Line(a, b), std::nullopt};
                    longest = length;
                }
            }
        }

        if (wall_start && longest > 10.) {
            const Line& straight = wall_start->wall;
            const Points& outline = outer_skip_wall.points;
            for (size_t i = 0; i < outline.size(); ++i) {
                if (outline[i] == straight.a && outline[(i + 1) % outline.size()] == straight.b) {
                    wall_start->midpoint = Point(straight.a.x() + (straight.b.x() - straight.a.x()) / 2, straight.a.y());
                    midpoint_outline_index = i + 1;
                    break;
                }
            }
            if (!midpoint_outline_index)
                wall_start.reset();
        }
    }

    const bool outer_wall_is_first_path = !extrude_fill && !extrude_fill_wall;
    const bool used_wall_start = writer.generate_path(skip_wall, feedrate, retract_length, retract_speed, m_travel_speed * 60.0,
                                                      outer_wall_is_first_path, m_use_closed_c_wall, wall_start ? &*wall_start : nullptr);

    if (extrude_perimeter) {
        Polyline shift_polyline = to_polyline(outer_skip_wall);
        shift_polyline.translate(0, scaled(m_y_shift));
        m_outer_wall[m_z_pos].push_back(shift_polyline);
    }

#if 1 //"外墙缺口"
    if (!first_layer && brim.loops > 0)
        brim.loops = brim.chamfer_loops(int(m_layer_info - m_plan.begin() - m_first_layer_idx), m_layer_info->depth == m_plan.front().depth);

    std::optional<Vec2f> brim_wipe_target;
    if (brim.loops > 0) {
        Polygons paths = brim.centerlines(outer_skip_wall);
        if (paths.empty())
            throw SlicingError(_u8L("The prime tower is too narrow for the active nozzle widths."));
        for (size_t i = 0; i < paths.size(); ++i) {
            outer_skip_wall = std::move(paths[i]);
            if (m_use_closed_c_wall) {
                const bool front_wall = m_left_to_right;
                const float brim_offset = float(i + 1) * spacing;
                const float wall_y = front_wall ? wt_box.ld.y() - brim_offset : wt_box.ru.y() + brim_offset;
                BrimWallStart brim_start{wall_y, front_wall, i + 1 == paths.size(), std::nullopt};
                writer.polygon(outer_skip_wall, feedrate, &brim_start);
                if (brim_start.outermost)
                    brim_wipe_target = brim_start.wipe_target;
            } else {
                writer.polygon(outer_skip_wall, feedrate);
            }
            m_outer_wall[m_z_pos].push_back(to_polyline(outer_skip_wall));
        }
        if (first_layer)
            m_wipe_tower_brim_width_real = brim.width();
    }

    if (extrude_perimeter) {
        if (brim_wipe_target) {
            writer.add_wipe_group(writer.pos(), *brim_wipe_target);
        } else {
            if (brim.loops <= 0 && used_wall_start && midpoint_outline_index)
                outer_skip_wall.points.insert(outer_skip_wall.points.begin() + *midpoint_outline_index, *wall_start->midpoint);
            const int wall_pos_idx = outer_skip_wall.closest_point_index(scaled(writer.pos()));
            const int previous_wall_pos_idx = wall_pos_idx == 0 ? int(outer_skip_wall.points.size()) - 1 : wall_pos_idx - 1;
            writer.add_wipe_group(writer.pos(), unscaled<float>(outer_skip_wall.points[previous_wall_pos_idx]));
        }
        writer.append(";wipe_finish_path\n");
        writer.set_feedrate(retract_speed);
    }
    else
    {
        //Now prepare future wipe. box contains rectangle that was extruded last (ccw).
        //Vec2f target = (writer.pos() == wt_box.ld ?
        //                    wt_box.rd :
        //                    (writer.pos() == wt_box.rd ? wt_box.ru : (writer.pos() == wt_box.ru ? wt_box.lu : wt_box.ld)));

        //// BBS: add wipe_path for this case: only with finish rectangle
        //if (finish_rect_wipe_path.size() == 2 && finish_rect_wipe_path[0] == writer.pos())
        //    target = finish_rect_wipe_path[1];

        //writer.add_wipe_group(writer.pos(), target);
        //BoundingBox skip_wall_vertex = get_extents(outer_skip_wall);
        //Vec2f       corners[4];
        //corners[0]           = unscaled<float>(skip_wall_vertex[0]);
        //corners[1]           = unscaled<float>(skip_wall_vertex[1]);
        //corners[2]           = unscaled<float>(skip_wall_vertex[2]);
        //corners[3]           = unscaled<float>(skip_wall_vertex[3]);
        //int index_of_closest = 0;
        //if (writer.x() - corners[0].x() > corners[0].x() + corners[2].x() - writer.x()) // closer to the right
        //    index_of_closest = 1;
        //if (writer.y() - corners[0].y() > corners[0].y() + corners[2].y() - writer.y()) // closer to the top
        //    index_of_closest = (index_of_closest == 0 ? 3 : 2);

        //writer.add_wipe_group(writer.pos(), corners[(index_of_closest + 4 - 1) % 4]);
        //writer.append(";wipe_finish_path\n");
    }



    writer.append(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n\n\n");

#endif
    // Ask our writer about how much material was consumed.
    // Skip this in case the layer is sparse and config option to not print sparse layers is enabled.
    if (!m_no_sparse_layers || toolchanges_on_layer || first_layer || m_layer_info->extra_interlayer_wipe) {
        if (m_current_tool < m_used_filament_length.size())
            add_used_filament(m_current_tool, writer.get_and_reset_used_filament_length());
        m_current_height += m_layer_info->height;
    }

    auto result = construct_tcr(writer, false, old_tool, true, 0.f);
    if (m_use_closed_c_wall) {
        for (const Point& point : poly.points) {
            const Vec2f position = writer.point_rotated(unscaled<float>(point));
            result.m_wipe_max_x = std::max(result.m_wipe_max_x, position.x());
            result.m_wipe_max_y = std::max(result.m_wipe_max_y, position.y());
        }
    }
    result.outer_wall_wipe_segments = std::move(outer_wall_wipe_segments);
    return result;
}

void WipeTowerCreality::get_wall_skip_points(const WipeTowerInfo& layer)
{
    m_wall_skip_points.clear();
    std::unordered_map<int, float> cur_block_depth;
    for (int i = 0; i < int(layer.tool_changes.size()); ++i) {
        const WipeTowerInfo::ToolChange& tool_change  = layer.tool_changes[i];
        size_t                           old_filament = tool_change.old_tool;
        size_t                           new_filament = tool_change.new_tool;
        float                            spacing      = m_layer_info->extra_spacing;
      /*  if (m_need_reverse_travel && m_layer_info->extra_spacing < m_tpu_fixed_spacing)
            spacing = 1;
        else if (m_need_reverse_travel)
            spacing = spacing / m_tpu_fixed_spacing;*/
        float nozzle_change_depth = tool_change.nozzle_change_depth * spacing;
        // float                            nozzle_change_depth = tool_change.nozzle_change_depth * (has_tpu_filament() ?
        // m_tpu_fixed_spacing : layer.extra_spacing);
        auto* block = get_block_by_category(m_filpar[new_filament].category, false);
        if (!block)
            continue;
        float process_depth = 0.f;
        if (!cur_block_depth.count(m_filpar[new_filament].category))
            cur_block_depth[m_filpar[new_filament].category] = block->start_depth;
        process_depth = cur_block_depth[m_filpar[new_filament].category];
        if (!m_filament_map.empty() && new_filament < m_filament_map.size() &&
            m_filament_map[old_filament] != m_filament_map[new_filament]) {
            if (m_filament_categories[new_filament] == m_filament_categories[old_filament])
                process_depth += nozzle_change_depth;
            else {
                if (!cur_block_depth.count(m_filpar[old_filament].category)) {
                    auto* old_block = get_block_by_category(m_filpar[old_filament].category, false);
                    if (!old_block)
                        continue;
                    cur_block_depth[m_filpar[old_filament].category] = old_block->start_depth;
                }
                cur_block_depth[m_filpar[old_filament].category] += nozzle_change_depth;
            }
        }

        {
            const bool  first_layer = is_first_layer();
            const float inset = wipe_inset(new_filament, first_layer);
            const float wipe_wall_gap = tool_change.round_wipe_wall ?
                                            tool_change.round_wipe_wall_bottom_depth + tool_change.round_wipe_wall_top_depth :
                                            0.f;
            const float wipe_wall_inset = tool_change.round_wipe_wall ?
                                              tool_change.round_wipe_wall_bottom_depth * layer.extra_spacing :
                                              0.f;
            const float padding = wipe_padding(new_filament, first_layer);
            const float cleaning_depth = std::max(0.f, tool_change.required_depth - wipe_wall_gap * layer.extra_spacing - 2.f * padding);
            const WipeTower::box_coordinates cleaning_box(
                Vec2f(inset, process_depth + wipe_wall_inset + padding),
                m_wipe_tower_width - 2.f * inset,
                cleaning_depth);

            // Use the same entry as tool_change(), including any local corner
            // clearance adjustment. Do not reconstruct a different block depth.
            const auto* pre_flush = tool_change.pre_flush_layout ? &*tool_change.pre_flush_layout : nullptr;
            const Vec2f wipe_start = pre_flush ?
                adjust_corner_rib_entry(pre_flush_position(*pre_flush, pre_flush->start,
                    cleaning_box.ld.y() - 0.5f * float(pre_flush->fine.width)), cleaning_box, new_filament) :
                get_next_pos(cleaning_box, tool_change.wipe_length, new_filament);
            const bool  enter_from_left = m_cur_layer_id % 4 == 0 || m_cur_layer_id % 4 == 3;
            m_wall_skip_points.emplace_back(enter_from_left ? 0.f : m_wipe_tower_width, wipe_start.y());
        }

        cur_block_depth[m_filpar[new_filament].category] = process_depth + tool_change.required_depth -
                                                           tool_change.nozzle_change_depth * layer.extra_spacing;
    }
}

WipeTower::box_coordinates WipeTowerCreality::layer_wall_box(float perimeter_width, bool sparse_fill) const
{
    float wipe_tower_bottom = 0.f;
    float wipe_tower_depth  = m_wipe_tower_depth;
    if (m_wipe_tower_blocks.size() == 1) {
        wipe_tower_depth = m_layer_info->depth + m_layout_width;
    } else if (m_prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib &&
               !sparse_fill) {
        const auto [min_depth, max_depth] = wipe_tower_layer_bounds(
            m_wipe_tower_blocks, m_cur_layer_id, m_layout_width, m_wipe_tower_depth);
        wipe_tower_bottom = min_depth;
        wipe_tower_depth  = max_depth - min_depth;
    }
    WipeTower::box_coordinates wt_box(
        Vec2f(0.f, wipe_tower_bottom + (m_current_shape == SHAPE_REVERSED ? m_layer_info->toolchanges_depth() : 0.f)),
        m_wipe_tower_width, wipe_tower_depth);
    // Keep every tower layer at the wider skeleton-flush contour. Only the side walls
    // need clearance; the depth endpoints already have the normal tower wall.
    if (m_layer_info->round_wipe_wall)
        wt_box = expand_wipe_block_box(wt_box, perimeter_width - m_layer_height * float(1. - M_PI_4));
    return wt_box;
}

Vec2f WipeTowerCreality::adjust_corner_rib_entry(
    const Vec2f& entry, const WipeTower::box_coordinates& cleaning_box, size_t tool)
{
    if (!m_wipe_tower_gap_wall || m_prime_tower_enhance_type != PrimeTowerEnhanceType::pteCornerRib)
        return entry;
    const auto box = layer_wall_box(perimeter_width_for_tool(tool), false);
    Polygon wall = generate_rectange_polygon(box.ld, box.ru);
    if (wall.points.size() <= 4)
        return entry;
    if (m_base_outer_wall_box.defined) {
        const coord_t shift = scaled(m_y_shift);
        for (Point& p : wall.points) {
            p.x() = std::clamp(p.x(), m_base_outer_wall_box.min.x(), m_base_outer_wall_box.max.x());
            p.y() = std::clamp(p.y() + shift, m_base_outer_wall_box.min.y(), m_base_outer_wall_box.max.y()) - shift;
        }
    }
    const bool left = m_cur_layer_id % 4 == 0 || m_cur_layer_id % 4 == 3;
    const double margin = m_layout_width;
    const double line_width = purge_lines().width(perimeter_width_for_tool(tool), is_first_layer());
    const double bottom = cleaning_box.ld.y();
    const double top = std::max(bottom, double(cleaning_box.lu.y()) - line_width);
    Vec2f best = entry;
    double best_distance = std::numeric_limits<double>::max();
    for (size_t i = 0; i < wall.points.size(); ++i) {
        const Vec2d a = unscale(wall.points[i]);
        const Vec2d b = unscale(wall.points[(i + 1) % wall.points.size()]);
        if (std::abs(a.x() - b.x()) > EPSILON ||
            (left ? a.x() > 0.5 * m_wipe_tower_width : a.x() < 0.5 * m_wipe_tower_width))
            continue;
        const double lo = std::max(bottom, std::min(a.y(), b.y()) + 2. * margin);
        const double hi = std::min(top, std::max(a.y(), b.y()) - 2. * margin);
        const auto candidate_y = clamp_wipe_tower_entry(entry.y(), lo, hi);
        if (!candidate_y)
            continue;
        const double y = *candidate_y;
        // Only use the first wall encountered from outside at this height.
        bool outermost = true;
        for (size_t j = 0; j < wall.points.size(); ++j) {
            const Vec2d c = unscale(wall.points[j]);
            const Vec2d d = unscale(wall.points[(j + 1) % wall.points.size()]);
            if (std::abs(d.y() - c.y()) < EPSILON || y < std::min(c.y(), d.y()) || y > std::max(c.y(), d.y()))
                continue;
            const double x = c.x() + (y - c.y()) * (d.x() - c.x()) / (d.y() - c.y());
            if (left ? x < a.x() - EPSILON : x > a.x() + EPSILON) {
                outermost = false;
                break;
            }
        }
        if (outermost && std::abs(y - entry.y()) < best_distance) {
            best.y() = *candidate_y;
            best_distance = std::abs(y - entry.y());
        }
    }
    if (best_distance == std::numeric_limits<double>::max())
        throw SlicingError("Unable to place a wipe tower opening within the unprinted area while preserving corner rib clearance.");
    return best;
}

Vec2f WipeTowerCreality::get_next_pos(const WipeTower::box_coordinates& cleaning_box, float wipe_length, size_t tool)
{
    const float perimeter_width = perimeter_width_for_tool(tool);
    const float& xl         = cleaning_box.ld.x();
    const float& xr         = cleaning_box.rd.x();
    int          line_count = wipe_length / (xr - xl);

    float       dy         = m_layer_info->extra_spacing * perimeter_width * m_extra_flow;
    float       y_offset   = float(line_count) * dy;
    const Vec2f pos_offset = Vec2f(0.f, m_depth_traversed);

    Vec2f res;
    int   index = m_cur_layer_id % 4;
    // Vec2f offset = m_use_gap_wall ? Vec2f(5 * perimeter_width, 0) : Vec2f{0, 0};
    Vec2f offset = Vec2f{0, 0};
    switch (index % 4) {
    case 0: res = offset + cleaning_box.ld + pos_offset; break;
    case 1: res = -offset + cleaning_box.rd + pos_offset + Vec2f(0, y_offset); break;
    case 2: res = -offset + cleaning_box.rd + pos_offset; break;
    case 3: res = offset + cleaning_box.ld + pos_offset + Vec2f(0, y_offset); break;
    default: break;
    }

    // y_offset selects which side of the block to start from, but it is not an
    // actual purge-line coordinate when the line spacing is enlarged. Start
    // from the real first purge row before applying the corner clearance rule.
    const float line_width = purge_lines().width(perimeter_width, is_first_layer());
    const float bottom_y = cleaning_box.ld.y() + pos_offset.y();
    const float top_y = cleaning_box.lu.y() + pos_offset.y();
    const bool top_to_bottom = std::abs(res.y() - top_y) < std::abs(res.y() - bottom_y);
    res.y() = top_to_bottom ? std::max(bottom_y, top_y - line_width) : bottom_y;
    // Shift only the entry inside this still-unprinted block. toolchange_Wipe
    // travels to the first real purge row before extruding, without extra Z moves.
    return adjust_corner_rib_entry(res, cleaning_box, tool);
}

Polygon WipeTowerCreality::generate_support_wall_new(WipeTowerWriterCreality&  writer,
                                             const WipeTower::box_coordinates& wt_box,
                                             double                 feedrate,
                                             bool                   first_layer,
                                             bool                   cone_wall,
                                             bool                   extrude_perimeter,
                                             bool                   skip_points)
{
    auto get_closet_idx = [this, &writer](Polylines& pls) -> std::pair<int, int> {
        Vec2f anchor{writer.x(), writer.y()};
        int   closestIndex = -1;
        int   closestPl    = -1;
        float minDistance  = std::numeric_limits<float>::max();
        for (int i = 0; i < pls.size(); ++i) {
            for (int j = 0; j < pls[i].size(); ++j) {
                float distance = (unscaled<float>(pls[i][j]) - anchor).squaredNorm();
                if (distance < minDistance) {
                    minDistance  = distance;
                    closestPl    = i;
                    closestIndex = j;
                }
            }
        }
        return {closestPl, closestIndex};
    };

    float retract_length = m_filpar[m_current_tool].retract_length;
    float retract_speed  = m_filpar[m_current_tool].retract_speed * 60;
    Polygon wall_polygon = cone_wall ? generate_cone_polygon(wt_box) : generate_rectange_polygon(wt_box.ld, wt_box.ru);

    Polylines result_wall;
    Polygon   insert_skip_polygon;

    if (skip_points) {
        result_wall = contrust_gap_for_skip_points(wall_polygon, m_wall_skip_points, m_wipe_tower_width, 2.5 * m_layout_width,
                                                   insert_skip_polygon);
    }
    else
    {
        result_wall.push_back(to_polyline(wall_polygon));
        insert_skip_polygon = wall_polygon;
    }
    writer.generate_path(result_wall, feedrate, retract_length, retract_speed, m_travel_speed * 60.0);

    // if (m_cur_layer_id == 0) {
    //     BoundingBox bbox = get_extents(result_wall);
    //     m_rib_offset     = Vec2f(-unscaled<float>(bbox.min.x()), -unscaled<float>(bbox.min.y()));
    // }

    return insert_skip_polygon;
}

Polygon WipeTowerCreality::generate_cone_polygon(const WipeTower::box_coordinates& wt_box)
{
    const double z = m_no_sparse_layers ? (m_current_height + m_layer_info->height) : m_layer_info->z;
    Polygon poly = WipeTowerCone::contour(wt_box.ld, wt_box.ru, m_wipe_tower_width, m_wipe_tower_height,
                                          m_wipe_tower_depth, m_wipe_tower_cone_angle, z);
    if (is_first_layer() || (m_num_tool_changes <= 1 && m_no_sparse_layers))
        m_wipe_tower_stable_cone = poly;
    return poly;
}

static std::pair<float, float> corner_rib_dimensions(float rib_length, float wall_width, float layer_height,
                                                     float tower_width, float taper_height, float layer_ratio, bool for_fillet)
{
    if (rib_length <= 1e-3f)
        rib_length = 2.f * (wall_width - layer_height * float(1. - M_PI_4));
    if (for_fillet)
        rib_length = std::max(1.f, rib_length);

    const float requested_rib_half = 0.5f * rib_length;
    const float max_rib_inset = std::max(0.f, 0.25f * tower_width - 1e-3f);
    const float rib_inset = std::min(requested_rib_half, max_rib_inset);
    const float requested_rib_outset_at_bottom = std::max(0.f, rib_length - rib_inset);
    const float max_rib_outset_at_bottom = taper_height > 1e-3f ? taper_height * 1.7320508075688772f : requested_rib_outset_at_bottom;
    const float rib_outset_at_bottom = std::min(requested_rib_outset_at_bottom, max_rib_outset_at_bottom);
    constexpr float rib_outset_at_top = 2.f;
    const float rib_outset = rib_outset_at_bottom * (1.f - layer_ratio) +
                             rib_outset_at_top * layer_ratio;
    return {rib_inset, rib_outset};
}

Polygon WipeTowerCornerRibs::contour(const Vec2f &min_center, const Vec2f &max_center, float wall_width,
                                     float layer_height, float rib_length, float z, float first_wall_z, float tower_height, bool fillet)
{
    const float taper_height = std::max(0.f, tower_height - first_wall_z);
    const float ratio = taper_height > 1e-3f ? std::clamp((z - first_wall_z) / taper_height, 0.f, 1.f) : 1.f;
    const auto [inset, outset] = corner_rib_dimensions(rib_length, wall_width, layer_height,
        std::max(0.f, max_center.x() - min_center.x()), taper_height, ratio, fillet);
    Polygon loop = generate_corner_rib_rectangle_polygon(min_center, max_center, min_center, max_center, min_center, max_center, inset, outset);
    if (fillet)
        return sample_closed_c_wall(make_closed_c_wall(loop, 1e-3));
    // The shared tower extrudes an open polyline with coincident flat ends.
    // Put that seam on the fixed lower shoulder; an outward taper at a moving
    // convex corner could otherwise start beyond both flat ends below it.
    const auto seam = std::find_if(loop.points.begin(), loop.points.end(),
        [&](const Point &p) { return p.y() == scaled(min_center).y(); });
    std::rotate(loop.points.begin(), seam, loop.points.end());
    return loop;
}

Polygon WipeTowerCreality::generate_rectange_polygon(const Vec2f& wt_box_min, const Vec2f& wt_box_max, bool for_fillet)
{
    if (m_prime_tower_enhance_type != PrimeTowerEnhanceType::pteCornerRib)
        return generate_rectangle_polygon(wt_box_min, wt_box_max);

    const float bottom_z = !m_plan.empty() ? m_plan.front().z : 0.f;
    const float taper_height = std::max(0.f, m_wipe_tower_height - bottom_z);
    float layer_ratio = 0.f;
    if (!m_plan.empty() && m_wipe_tower_height > WT_EPSILON) {
        const float height = taper_height;
        const float z = m_no_sparse_layers ? m_current_height + m_layer_info->height : m_z_pos;
        layer_ratio = height > WT_EPSILON ? std::min(std::max((z - bottom_z) / height, 0.f), 1.f) : 1.f;
    }
    const auto [rib_inset, rib_outset] = corner_rib_dimensions(m_wipe_tower_corner_rib_length, m_layout_width, m_layer_height,
        std::max(0.f, wt_box_max.x() - wt_box_min.x()), taper_height, layer_ratio, for_fillet);

    Vec2f rib_box_min = wt_box_min;
    Vec2f rib_box_max = wt_box_max;
    Vec2f side_box_min = wt_box_min;
    Vec2f side_box_max = wt_box_max;
    if (!m_plan.empty() && m_layer_info != m_plan.end() && !m_wipe_tower_blocks.empty() && m_wipe_tower_depth > WT_EPSILON) {
        auto wall_bounds_for_layer = [this](size_t layer_id) {
            auto bounds = wipe_tower_layer_bounds(m_wipe_tower_blocks, layer_id, m_layout_width, m_wipe_tower_depth);
            if (m_wipe_tower_blocks.size() != 1)
                return bounds;

            const WipeTowerInfo& info = m_plan[layer_id];
            const float wall_depth = info.depth + m_layout_width;
            const float y_shift = 0.5f * std::max(0.f, m_wipe_tower_depth - wall_depth);
            bounds.first += y_shift;
            bounds.second += y_shift;
            return bounds;
        };

        const auto [bottom_min_y, bottom_max_y] = wall_bounds_for_layer(0);
        auto [top_min_y, top_max_y] = wall_bounds_for_layer(m_plan.size() - 1);

        const float bottom_z = m_plan.front().z;
        const float height = m_wipe_tower_height - bottom_z;
        if (height > WT_EPSILON) {
            for (size_t layer_id = 0; layer_id < m_plan.size(); ++layer_id) {
                const WipeTowerInfo& info = m_plan[layer_id];
                const float ratio = std::min(std::max((info.z - bottom_z) / height, 0.f), 1.f);
                if (ratio <= WT_EPSILON)
                    continue;

                const auto [min_y, max_y] = wall_bounds_for_layer(layer_id);
                top_min_y = std::min(top_min_y, (min_y - bottom_min_y * (1.f - ratio)) / ratio);
                top_max_y = std::max(top_max_y, (max_y - bottom_max_y * (1.f - ratio)) / ratio);
            }
        }

        // The virtual top may shrink relative to the first layer, but must never grow beyond it.
        top_min_y = std::clamp(top_min_y, bottom_min_y, bottom_max_y);
        top_max_y = std::clamp(top_max_y, bottom_min_y, bottom_max_y);
        if (top_min_y > top_max_y) {
            const float center_y = 0.5f * (top_min_y + top_max_y);
            top_min_y = center_y;
            top_max_y = center_y;
        }

        const float smooth_min_y = bottom_min_y + (top_min_y - bottom_min_y) * layer_ratio;
        const float smooth_max_y = bottom_max_y + (top_max_y - bottom_max_y) * layer_ratio;
        const float current_y_shift = m_wipe_tower_blocks.size() == 1 ? m_y_shift - wt_box_min.y() : m_y_shift;
        rib_box_min.y() = smooth_min_y - current_y_shift;
        rib_box_max.y() = smooth_max_y - current_y_shift;
        side_box_min.y() = bottom_min_y - current_y_shift;
        side_box_max.y() = bottom_max_y - current_y_shift;
    }

    rib_box_min.y() = std::min(rib_box_min.y(), wt_box_min.y());
    rib_box_max.y() = std::max(rib_box_max.y(), wt_box_max.y());
    side_box_min.y() = std::min(side_box_min.y(), wt_box_min.y());
    side_box_max.y() = std::max(side_box_max.y(), wt_box_max.y());

    if (for_fillet)
        return generate_corner_rib_rectangle_polygon(rib_box_min, rib_box_max, rib_box_min, rib_box_max,
                                                     rib_box_min, rib_box_max, rib_inset, rib_outset);

    return generate_corner_rib_rectangle_polygon(rib_box_min, rib_box_max, side_box_min, side_box_max, wt_box_min, wt_box_max, rib_inset, rib_outset);
}
} // namespace Slic3r
