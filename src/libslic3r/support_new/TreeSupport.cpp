// [FORMATTED BY CLANG-FORMAT 2026-05-19 19:45:15]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <math.h>
#include <map>
#include <mutex>
#include <unordered_set>
#include <unordered_map>

#include "format.hpp"
#include "ClipperUtils.hpp"
#include "Clipper2Utils.hpp"
#include "Fill/FillBase.hpp"
#include "Fill/FillConcentric.hpp"
#include "Fill/FillCross.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "MinimumSpanningTree.hpp"
#include "Print.hpp"
#include "ShortestPath.hpp"

#include "SupportCommon.hpp"
#include "SVG.hpp"
#include "TreeSupportCommon.hpp"
#include "TreeSupport.hpp"
#include <array>
#include "TreeSupport3D.hpp"
#include <libnest2d/backends/libslic3r/geometries.hpp>
#include <libnest2d/placers/nfpplacer.hpp>

#include <tbb/blocked_range.h>
#include <tbb/concurrent_unordered_set.h>
#include <tbb/concurrent_vector.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_for_each.h>
#include <tbb/parallel_invoke.h>

#include <boost/log/trivial.hpp>

#include "../FDM/FlushReceiver/Program.hpp"
#include "../Diagnostics/Plot.hpp"

#ifndef M_PI
#define M_PI 3.1415926535897932384626433832795
#endif
#ifndef SIGN
#define SIGN(x) (x >= 0 ? 1 : -1)
#endif
#define TAU (2.0 * M_PI)
#define NO_INDEX (std::numeric_limits<unsigned int>::max())

// #define SUPPORT_TREE_DEBUG_TO_SVG

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
#include "nlohmann/json.hpp"
#endif
namespace Slic3r {
extern bool compSecondMoment(const ExPolygons& expolys, double& smExpolysX, double& smExpolysY); // Brim.cpp
#define unscale_(val) ((val) * SCALING_FACTOR)

inline double dot_with_unscale(const Point a, const Point b) { return unscale_(a(0)) * unscale_(b(0)) + unscale_(a(1)) * unscale_(b(1)); }

inline double vsize2_with_unscale(const Point pt) { return dot_with_unscale(pt, pt); }

static int64_t floor_div_coord(coord_t value, coord_t divisor)
{
    assert(divisor > 0);
    const int64_t v = int64_t(value);
    const int64_t d = int64_t(divisor);
    return v >= 0 ? v / d : -((-v + d - 1) / d);
}

static uint64_t vertical_enforcer_grid_cell_key(const Point& point, coord_t grid_size)
{
    const int64_t cell_x = floor_div_coord(point.x(), grid_size);
    const int64_t cell_y = floor_div_coord(point.y(), grid_size);
    return (uint64_t(uint32_t(cell_x)) << 32) ^ uint64_t(uint32_t(cell_y));
}

inline Point normal(Point pt, double scale)
{
    double length = scale_(sqrt(vsize2_with_unscale(pt)));

    // Ensure normal length is not zero; normal is undefined when length is zero.
    // Fix for bug https://zentao.creality.com/zentao/bug-view-13831.html (call at line 2785).
    if (length > std::numeric_limits<double>::epsilon()) {
        return pt * (scale / length);
    }

    // When length is zero, return a zero-length vector at origin as a fallback.
    return Point(0, 0);
}

Lines spanning_tree_to_lines(const std::vector<MinimumSpanningTree>& spanning_trees)
{
    Lines polylines;
    for (const MinimumSpanningTree& mst : spanning_trees) {
        std::vector<Point>                   points = mst.vertices();
        std::unordered_set<Point, PointHash> to_ignore;
        for (Point pt1 : points) {
            if (to_ignore.find(pt1) != to_ignore.end())
                continue;

            const std::vector<Point>& neighbours = mst.adjacent_nodes(pt1);
            if (neighbours.empty())
                continue;

            for (Point pt2 : neighbours) {
                if (to_ignore.find(pt2) != to_ignore.end())
                    continue;

                Line line(pt1, pt2);
                polylines.push_back(line);
            }

            to_ignore.insert(pt1);
        }
    }
    return polylines;
}

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
static void draw_contours_and_nodes_to_svg(std::string                      fname,
                                           const ExPolygons&                overhangs,
                                           const ExPolygons&                overhangs_after_offset,
                                           const ExPolygons&                outlines_below,
                                           const std::vector<SupportNode*>& layer_nodes,
                                           const std::vector<SupportNode*>& lower_layer_nodes,
                                           std::vector<std::string>         legends = {"overhang", "avoid", "outlines"},
                                           std::vector<std::string>         colors  = {"blue", "red", "yellow"})
{
    BoundingBox bbox = get_extents(overhangs);
    bbox.merge(get_extents(overhangs_after_offset));
    bbox.merge(get_extents(outlines_below));
    Points layer_pts;
    for (SupportNode* node : layer_nodes) {
        layer_pts.push_back(node->position);
    }
    bbox.merge(get_extents(layer_pts));
    bbox.inflated(scale_(1));
    bbox.max.x() = std::max(bbox.max.x(), (coord_t) scale_(10));
    bbox.max.y() = std::max(bbox.max.y(), (coord_t) scale_(10));

    SVG svg;
    svg.open(fname, bbox);
    if (!svg.is_opened())
        return;

    // draw grid
    svg.draw_grid(bbox, "gray", coord_t(scale_(0.05)));

    // draw overhang areas
    svg.draw_outline(overhangs, colors[0]);
    svg.draw_outline(overhangs_after_offset, colors[1]);
    svg.draw_outline(outlines_below, colors[2]);

    // draw legend
    svg.draw_text(bbox.min + Point(scale_(0), scale_(0)), format("nPoints: %1%->%2%", layer_nodes.size(), lower_layer_nodes.size()).c_str(),
                  "green", 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(2)), legends[0].c_str(), colors[0].c_str(), 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(4)), legends[1].c_str(), colors[1].c_str(), 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(6)), legends[2].c_str(), colors[2].c_str(), 2);

    // draw layer nodes
    svg.draw(layer_pts, "green", coord_t(scale_(0.1)));
    for (SupportNode* node : layer_nodes) {
        svg.draw({node->overhang}, "green", 0.5);
    }

    // lower layer points
    layer_pts.clear();
    for (SupportNode* node : lower_layer_nodes) {
        layer_pts.push_back(node->position);
    }
    svg.draw(layer_pts, "black", coord_t(scale_(0.1)));

    //// higher layer points
    // layer_pts.clear();
    // for (SupportNode* node : layer_nodes) {
    //     if(node->parent)
    //         layer_pts.push_back(node->parent->position);
    // }
    // svg.draw(layer_pts, "blue", coord_t(scale_(0.1)));
}

static void draw_layer_mst(const std::string& fname, const std::vector<MinimumSpanningTree>& spanning_trees, const ExPolygons& outline)
{
    auto        lines = spanning_tree_to_lines(spanning_trees);
    BoundingBox bbox  = get_extents(lines);
    for (auto& poly : outline) {
        BoundingBox bb = poly.contour.bounding_box();
        bbox.merge(bb);
    }

    SVG svg(fname, bbox);
    if (!svg.is_opened())
        return;

    svg.draw(lines, "blue", coord_t(scale_(0.05)));
    svg.draw_outline(outline, "yellow");
    for (auto& spanning_tree : spanning_trees)
        svg.draw(spanning_tree.vertices(), "black", coord_t(scale_(0.1)));
}

#endif

// Move point from inside polygon if distance>0, outside if distance<0.
// Special case: distance=0 means find the nearest point of from on the polygon contour.
// The max move distance should not excceed max_move_distance.
// @return success(true) or not(false)
static bool move_inside_expoly(const ExPolygon& polygon,
                               Point&           from,
                               double           distance          = 0,
                               double           max_move_distance = std::numeric_limits<double>::max())
{
    // TODO: This is copied from the moveInside of Polygons.
    /*
    We'd like to use this function as subroutine in moveInside(Polygons...), but
    then we'd need to recompute the distance of the point to the polygon, which
    is expensive. Or we need to return the distance. We need the distance there
    to compare with the distance to other polygons.
    */
    Point          ret                                    = from;
    double         bestDist2                              = std::numeric_limits<double>::max();
    bool           is_already_on_correct_side_of_boundary = false; // whether [from] is already on the right side of the boundary
    const Polygon& contour                                = polygon.contour;

    if (contour.points.size() < 2) {
        return false;
    }
    Point p0 = contour.points[polygon.contour.size() - 2];
    Point p1 = contour.points.back();
    // because we compare with vsize2_with_unscale here (no division by zero), we also need to compare by vsize2_with_unscale inside the
    // loop to avoid integer rounding edge cases
    bool projected_p_beyond_prev_segment = dot_with_unscale(p1 - p0, from - p0) >= vsize2_with_unscale(p1 - p0);
    for (const Point& p2 : polygon.contour.points) {
        // X = A + Normal(B-A) * (((B-A) dot_with_unscale (P-A)) / VSize(B-A));
        //   = A +       (B-A) *  ((B-A) dot_with_unscale (P-A)) / VSize2(B-A);
        // X = P projected on AB
        const Point& a          = p1;
        const Point& b          = p2;
        const Point& p          = from;
        Point        ab         = b - a;
        Point        ap         = p - a;
        double       ab_length2 = vsize2_with_unscale(ab);
        if (ab_length2 <= 0) // A = B, i.e. the input polygon had two adjacent points on top of each other.
        {
            p1 = p2; // Skip only one of the points.
            continue;
        }
        double dot_prod = dot_with_unscale(ab, ap);
        if (dot_prod <= 0) // x is projected to before ab
        {
            if (projected_p_beyond_prev_segment) { //  case which looks like:   > .
                projected_p_beyond_prev_segment = false;
                Point& x                        = p1;

                double dist2 = vsize2_with_unscale(x - p);
                if (dist2 < bestDist2) {
                    bestDist2 = dist2;
                    if (distance == 0) {
                        ret = x;
                    } else {
                        // TODO: check whether it needs scale_()
                        Point inward_dir = turn90_ccw(normal(ab, 10.0) +
                                                      normal(p1 - p0, 10.0)); // inward direction irrespective of sign of [distance]
                        // MM2INT(10.0) to retain precision for the eventual normalization
                        ret                                    = x + normal(inward_dir, scale_(distance));
                        is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) * distance >= 0;
                    }
                }
            } else {
                projected_p_beyond_prev_segment = false;
                p0                              = p1;
                p1                              = p2;
                continue;
            }
        } else if (dot_prod >= ab_length2) // x is projected to beyond ab
        {
            projected_p_beyond_prev_segment = true;
            p0                              = p1;
            p1                              = p2;
            continue;
        } else { // x is projected to a point properly on the line segment (not onto a vertex). The case which looks like | .
            projected_p_beyond_prev_segment = false;
            Point x                         = a + ab * (dot_prod / ab_length2);

            double dist2 = vsize2_with_unscale(p - x);
            if (dist2 < bestDist2) {
                bestDist2 = dist2;
                if (distance == 0) {
                    ret = x;
                } else {
                    Point inward_dir = turn90_ccw(normal(ab, scale_(distance))); // inward or outward depending on the sign of [distance]
                    ret              = x + inward_dir;
                    is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) >= 0;
                }
            }
        }

        p0 = p1;
        p1 = p2;
    }

    if (is_already_on_correct_side_of_boundary) // when the best point is already inside and we're moving inside, or when the best point is
                                                // already outside and we're moving outside
    {
        // BBS. Remove this condition.
        if (bestDist2 < distance * distance) {
            from = ret;
        }
        return true;
    } else if (bestDist2 < max_move_distance * max_move_distance) {
        from = ret;
        return true;
    }
    return false;
}

/*
 * Implementation assumes moving inside, but moving outside should just as well be possible.
 */
static bool move_inside_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance)
{
    Point              from0 = from;
    Point              ret   = from;
    std::vector<Point> valid_pts;
    double             bestDist2                              = std::numeric_limits<double>::max();
    unsigned int       bestPoly                               = NO_INDEX;
    bool               is_already_on_correct_side_of_boundary = false; // whether [from] is already on the right side of the boundary
    Point              inward_dir;
    for (unsigned int poly_idx = 0; poly_idx < polygons.size(); poly_idx++) {
        const ExPolygon poly = polygons[poly_idx];
        if (poly.contour.size() < 2)
            continue;
        Point p0 = poly.contour[poly.contour.size() - 2];
        Point p1 = poly.contour.points.back();
        // because we compare with vsize2_with_unscale here (no division by zero), we also need to compare by vsize2_with_unscale inside the
        // loop to avoid integer rounding edge cases
        bool projected_p_beyond_prev_segment = dot_with_unscale(p1 - p0, from - p0) >= vsize2_with_unscale(p1 - p0);
        for (const Point p2 : poly.contour.points) {
            // X = A + Normal(B-A) * (((B-A) dot_with_unscale (P-A)) / VSize(B-A));
            //   = A +       (B-A) *  ((B-A) dot_with_unscale (P-A)) / VSize2(B-A);
            // X = P projected on AB
            Point  a          = p1;
            Point  b          = p2;
            Point  p          = from;
            Point  ab         = b - a;
            Point  ap         = p - a;
            double ab_length2 = vsize2_with_unscale(ab);
            if (ab_length2 <= 0) // A = B, i.e. the input polygon had two adjacent points on top of each other.
            {
                p1 = p2; // Skip only one of the points.
                continue;
            }
            double dot_prod = dot_with_unscale(ab, ap);
            if (dot_prod <= 0) // x is projected to before ab
            {
                if (projected_p_beyond_prev_segment) { //  case which looks like:   > .
                    projected_p_beyond_prev_segment = false;
                    Point& x                        = p1;

                    double dist2 = vsize2_with_unscale(x - p);
                    if (dist2 < bestDist2) {
                        bestDist2 = dist2;
                        bestPoly  = poly_idx;
                        if (distance == 0) {
                            ret = x;
                        } else {
                            inward_dir = turn90_ccw(normal(ab, 10.0) +
                                                    normal(p1 - p0, 10.0)); // inward direction irrespective of sign of [distance]
                            // MM2INT(10.0) to retain precision for the eventual normalization
                            ret                                    = x + normal(inward_dir, scale_(distance));
                            is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) * distance >= 0;
                            if (is_already_on_correct_side_of_boundary && dist2 < distance * distance)
                                valid_pts.push_back(ret - from0);
                        }
                    }
                } else {
                    projected_p_beyond_prev_segment = false;
                    p0                              = p1;
                    p1                              = p2;
                    continue;
                }
            } else if (dot_prod >= ab_length2) // x is projected to beyond ab
            {
                projected_p_beyond_prev_segment = true;
                p0                              = p1;
                p1                              = p2;
                continue;
            } else { // x is projected to a point properly on the line segment (not onto a vertex). The case which looks like | .
                projected_p_beyond_prev_segment = false;
                Point x                         = a + ab * (dot_prod / ab_length2);

                double dist2 = vsize2_with_unscale(p - x);
                if (dist2 < bestDist2) {
                    bestDist2 = dist2;
                    bestPoly  = poly_idx;
                    if (distance == 0) {
                        ret = x;
                    } else {
                        inward_dir = turn90_ccw(normal(ab, scale_(distance))); // inward or outward depending on the sign of [distance]
                        ret        = x + inward_dir;
                        is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) >= 0;
                        if (is_already_on_correct_side_of_boundary && dist2 < distance * distance)
                            valid_pts.push_back(ret - from0);
                    }
                }
            }
            p0 = p1;
            p1 = p2;
        }
    }

    // if (valid_pts.size() > 1) {
    //     std::sort(valid_pts.begin(), valid_pts.end());
    //     Point v_combine = valid_pts[0] + valid_pts[1];
    //     if(vsize2_with_unscale(v_combine)<distance*distance)
    //         v_combine = normal(v_combine, scale_(distance));
    //     ret = v_combine + from0;
    // }

    if (is_already_on_correct_side_of_boundary) // when the best point is already inside and we're moving inside, or when the best point is
                                                // already outside and we're moving outside
    {
        if (bestDist2 < distance * distance) {
            from = ret;
        }
        return true;
    } else if (bestDist2 < max_move_distance * max_move_distance) {
        from = ret;
        return true;
    }
    return false;
}

static Point find_closest_ex(Point from, const ExPolygons& polygons)
{
    Point  closest_pt;
    double min_dist2 = std::numeric_limits<double>::max();

    for (const ExPolygon& poly : polygons) {
        for (int i = 0; i < poly.num_contours(); i++) {
            const Point* candidate = poly.contour_or_hole(i).closest_point(from);
            double       dist2     = vsize2_with_unscale(*candidate - from);
            if (dist2 < min_dist2) {
                closest_pt = *candidate;
                min_dist2  = dist2;
            }
        }
    }

    return closest_pt;
}

static bool move_outside_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance)
{
    return move_inside_expolys(polygons, from, -distance, -max_move_distance);
}

static bool is_inside_ex(const ExPolygon& polygon, const Point& pt)
{
    if (!get_extents(polygon).contains(pt))
        return false;

    return polygon.contains(pt);
}

static bool is_inside_ex(const ExPolygons& polygons, const Point& pt)
{
    for (const ExPolygon& poly : polygons) {
        if (is_inside_ex(poly, pt))
            return true;
    }

    return false;
}

// A layer owns these stable slots; workers publish immutable geometry once.
struct MoveOutDilatedGeometry
{
    std::once_flag ready;
    ExPolygons     polygons;

    const ExPolygons& get(const ExPolygons& collision, double distance)
    {
        std::call_once(ready, [&] {
            // Keep the original two solves and their input order.
            polygons = union_ex(offset_ex(collision, scale_(distance)));
        });
        return polygons;
    }
};

// Only reject whole contours whose bounds cannot overlap the query line.
static bool support_line_intersects_contours(const Line& line, const Polygons& contours,
                                             const std::vector<BoundingBox>& bounds)
{
    const Point minimum(std::min(line.a.x(), line.b.x()), std::min(line.a.y(), line.b.y()));
    const Point maximum(std::max(line.a.x(), line.b.x()), std::max(line.a.y(), line.b.y()));
    const BoundingBox query = BoundingBox(minimum, maximum).inflated(SCALED_EPSILON);
    size_t candidate_count = 0;
    for (const BoundingBox& box : bounds)
        if (query.overlap(box))
            ++candidate_count;
    if (candidate_count == contours.size())
        return !intersection_ln(line, contours).empty();
    if (candidate_count == 0)
        return false;

    Polygons candidates;
    candidates.reserve(candidate_count);
    for (size_t i = 0; i < contours.size(); ++i)
        if (query.overlap(bounds[i]))
            candidates.push_back(contours[i]);
    return !intersection_ln(line, candidates).empty();
}

// use project_onto which is more accurate but more expensive
static bool move_out_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance, const ExPolygons* prepared = nullptr)
{
    Point      from0         = from;
    const ExPolygons local_dilation = prepared == nullptr ? union_ex(offset_ex(polygons, scale_(distance))) : ExPolygons{};
    const ExPolygons& polys_dilated = prepared == nullptr ? local_dilation : *prepared;
    Point      pt            = projection_onto(polys_dilated, from); // find_closest_ex(from, polys_dilated);
    Point      outward_dir   = pt - from;
    Point      pt_max        = from + normal(outward_dir, scale_(max_move_distance));
    double     dist2         = vsize2_with_unscale(outward_dir);
    if (dist2 > SQ(max_move_distance))
        pt = pt_max;
    // case 5: already outside and far enough, no need to move
    if (!is_inside_ex(polys_dilated, from))
        return true;
    else if (!is_inside_ex(polygons, from)) {
        // case 4: already outside but not far enough
        from = pt;
        return true;
    } else {
        bool pt_max_in_poly = is_inside_ex(polygons, pt_max);
        if (!pt_max_in_poly) {
            from = pt_max;
            return true;
        } else {
            return false;
        }
    }
}

static Point bounding_box_middle(const BoundingBox& bbox) { return (bbox.max + bbox.min) / 2; }

TreeSupport::TreeSupport(PrintObject& object, const SlicingParameters& slicing_params, bool resolved_support_flow)
    : m_object(&object), m_slicing_params(slicing_params), m_support_params(object), m_object_config(&object.config())
{
    m_resolved_support_flow = resolved_support_flow;
    if (m_resolved_support_flow)
        m_support_params.support_extrusion_width = m_support_params.support_material_flow.width();
    m_print_config = &m_object->print()->config();
    m_raft_layers  = slicing_params.base_raft_layers + slicing_params.interface_raft_layers;
    support_type   = m_object_config->support_type;

    minimum_roof_area = scaled<double>(scaled<double>(m_object_config->support_interface_min_area.value));

    SupportMaterialPattern support_pattern = m_object_config->support_base_pattern;
    if (m_support_params.support_style == smsTreeHybrid && support_pattern == smpDefault)
        support_pattern = smpRectilinear; // smpLightning;

    if (support_pattern == smpLightning)
        m_support_params.base_fill_pattern = ipLightning;
    diameter_angle_scale_factor = std::clamp<double>(m_object_config->tree_support_branch_diameter_angle * M_PI / 180., 0.,
                                                     0.5 * M_PI - EPSILON);
    is_slim                     = is_tree_slim(support_type, m_support_params.support_style);
    is_strong                   = is_tree(support_type) && m_support_params.support_style == smsTreeStrong;
    base_radius                 = std::max(MIN_BRANCH_RADIUS, m_object_config->tree_support_branch_diameter.value / 2);
    // by default tree support needs no infill, unless it's tree hybrid which contains normal nodes.
    with_infill              = support_pattern != smpNone && support_pattern != smpDefault;
    m_machine_border.contour = get_bed_shape_with_excluded_area(*m_print_config);
    Vec3d plate_offset       = m_object->print()->get_plate_origin();
    // align with the centered object in current plate (may not be the 1st plate, so need to add the plate offset)
    m_machine_border.translate(Point(scale_(plate_offset(0)), scale_(plate_offset(1))) - m_object->instances().front().shift);

    m_ts_data      = m_object->alloc_tree_support_preview_cache();
    top_z_distance = multi_nozzle_diameter_mode_enabled(m_object->print()->full_print_config()) ?
        float(m_slicing_params.gap_support_object) : m_object_config->support_top_z_distance.value;
    if (top_z_distance > EPSILON)
        top_z_distance = std::max(top_z_distance, float(m_slicing_params.min_layer_height));
#if USE_TREESUPPRT3D
    m_support_params.independent_layer_height = false; // do not use independent layer height for 3D tree support
#endif
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    SVG svg(debug_out_path("machine_boarder.svg"), m_object->bounding_box());
    if (svg.is_opened())
        svg.draw(m_machine_border, "yellow");
#endif
    BOOST_LOG_TRIVIAL(debug) << "tree support construct finish";
}

BoundingBox TreeSupport::obstacle_bounds() const
{
    // Use the same maximum lateral travel as drop_nodes(), plus the branch
    // radius and expansion at the bed. A vertical projection alone misses
    // neighbors just outside the source model.
    const auto& cfg = *m_object_config;
    const double angle = cfg.tree_support_branch_angle.value * M_PI / 180.;
    const BoundingBox plate = get_extents(m_machine_border);
    if (angle >= M_PI / 2) return plate;
    const double travel = unscale<double>(m_object->height()) * std::tan(angle) * std::max(1, cfg.tree_support_wall_count_tree.value);
    const double reach = travel + MAX_BRANCH_RADIUS_FIRST_LAYER + std::max(0., cfg.raft_first_layer_expansion.value) +
                         std::max(0., cfg.support_expansion.value) + std::max(cfg.support_object_first_layer_gap.value, m_ts_data->m_xy_distance);
    if (scale_(reach) >= plate.size().cast<double>().norm()) return plate;
    return m_object->bounding_box().inflated(scale_(reach));
}

void TreeSupport::add_placed_obstacles(std::vector<ExPolygons> obstacles, const std::function<void()>& cancel)
{
    if (obstacles.empty()) return;
    assert(m_resolved_support_flow && obstacles.size() == m_ts_data->m_layer_outlines.size());
    // Branch routing and final area clipping must see the same obstacles.
    // Keep them out of the source lslices so they cannot demand extra support.
    ExPolygons below;
    for (size_t i = 0; i < obstacles.size(); ++i) {
        if (cancel) cancel();
        if (!obstacles[i].empty()) {
            ExPolygons& occupied = obstacles[i];
            occupied = union_ex(occupied);
            append(m_ts_data->m_layer_outlines[i], occupied);
            below = union_ex(below, occupied);
        }
        append(m_ts_data->m_layer_outlines_below[i], below);
    }
    if (!below.empty()) m_placed_obstacles = std::move(obstacles);
}

void add_overhang(Layer* layer, const ExPolygon& overhang, int type)
{
    layer->loverhangs_with_type.emplace_back(overhang, type);
    layer->loverhangs.emplace_back(overhang);
}

bool is_stable(float height, const ExPolygon& overhang, float strength_z)
{
    float  stability = 1. * height;
    double Ixx = 0, Iyy = 0;
    auto   props = compSecondMoment({overhang}, Ixx, Iyy);
    // stability += 0.5 * props.centroid.norm() * SCALING_FACTOR;
    double moment = std::min(Ixx * pow(SCALING_FACTOR, 4), Iyy * pow(SCALING_FACTOR, 4));
    return moment / stability > 3.;
}

static bool is_long_bridge_roof_candidate(const ExPolygon& expoly, coordf_t extrusion_width_scaled)
{
    BoundingBox bbox       = get_extents(expoly);
    Point       bbox_size  = bbox.size();
    coord_t     short_side = std::min(bbox_size.x(), bbox_size.y());
    coord_t     long_side  = std::max(bbox_size.x(), bbox_size.y());
    if (short_side <= 0)
        return false;

    const coord_t max_width  = std::max<coord_t>(scale_(3.0), coord_t(3.0 * extrusion_width_scaled));
    const coord_t min_length = std::max<coord_t>(scale_(6.0), coord_t(5.0 * extrusion_width_scaled));
    return short_side <= max_width && long_side >= min_length && double(long_side) / double(short_side) >= 4.0;
}

static bool is_long_internal_solid_roof_candidate(const ExPolygon& expoly)
{
    BoundingBox bbox       = get_extents(expoly);
    Point       bbox_size  = bbox.size();
    coord_t     short_side = std::min(bbox_size.x(), bbox_size.y());
    coord_t     long_side  = std::max(bbox_size.x(), bbox_size.y());
    if (short_side <= 0)
        return false;

    const double area_mm2 = std::abs(area(expoly)) * sqr(SCALING_FACTOR);
    return short_side <= scale_(1.2) && long_side >= scale_(34.0) && long_side <= scale_(37.5) &&
           double(long_side) / double(short_side) >= 20.0 && area_mm2 >= 18.0 && area_mm2 <= 38.0;
}

#define SUPPORT_SURFACES_OFFSET_PARAMETERS ClipperLib::jtSquare, 0.
void TreeSupport::detect_overhangs(bool check_support_necessity /* = false*/)
{

    bool tree_support_enable = m_object_config->enable_support.value && is_tree(m_object_config->support_type.value);
    if (!tree_support_enable && !check_support_necessity) {
        BOOST_LOG_TRIVIAL(info) << "Tree support is disabled.";
        return;
    }

    const int progress_percentage = check_support_necessity ? 50 : 55;
    const size_t progress_phase_count = check_support_necessity ? 2 : 6;
    const std::string detecting_overhangs_text = _u8L("Detecting support overhangs");
    constexpr int64_t progress_report_interval_ms = 5000;
    const auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::atomic<int64_t> next_progress_report_ms{now_ms()};
    const auto report_progress = [this, progress_percentage, progress_report_interval_ms, &next_progress_report_ms, &now_ms](
                                     const std::string& phase, size_t completed, size_t total, bool force) {
        const int64_t current_ms = now_ms();
        if (force) {
            next_progress_report_ms.store(current_ms + progress_report_interval_ms, std::memory_order_relaxed);
        } else {
            int64_t next_ms = next_progress_report_ms.load(std::memory_order_relaxed);
            if (current_ms < next_ms ||
                !next_progress_report_ms.compare_exchange_strong(
                    next_ms, current_ms + progress_report_interval_ms, std::memory_order_relaxed))
                return;
        }
        const size_t percent_hundredths =
            total == 0 || completed >= total ? 10000 : completed * 10000 / total;
        const size_t decimal = percent_hundredths % 100;
        const std::string percent = std::to_string(percent_hundredths / 100) + "." +
                                    (decimal < 10 ? "0" : "") + std::to_string(decimal) + "%";
        const std::string message = !phase.empty() && phase.back() == ')' ?
                                        phase.substr(0, phase.size() - 1) + ", " + percent + ")" :
                                        phase + ": " + percent;
        m_object->print()->set_status(progress_percentage, message);
        BOOST_LOG_TRIVIAL(info) << message;
    };
    const auto progress_phase = [&detecting_overhangs_text, progress_phase_count](size_t step) {
        return detecting_overhangs_text + " (" + std::to_string(step) + "/" + std::to_string(progress_phase_count) + ")";
    };
    const size_t total_layers = m_object->layer_count();

    // Clear and create Tree Support Layers
    m_object->clear_support_layers();
    m_object->clear_tree_support_preview_cache();

    const PrintObjectConfig& config                   = m_object->config();
    SupportType              stype                    = support_type;
    const coordf_t           radius_sample_resolution = g_config_tree_support_collision_resolution;
    // const coordf_t extrusion_width = config.line_width.value;
    const coordf_t extrusion_width = support_material_flow(m_object).width();

    const coordf_t      extrusion_width_scaled        = scale_(extrusion_width);
    const coordf_t      max_bridge_length             = scale_(config.max_bridge_length.value);
    const bool          bridge_no_support             = max_bridge_length > 0;
    const bool          support_critical_regions_only = config.support_critical_regions_only.value;
    bool                config_remove_small_overhangs = config.support_remove_small_overhang.value;
    bool                config_detect_sharp_tails     = g_config_support_sharp_tails;
    const int           enforce_support_layers        = config.enforce_support_layers.value;
    const double        area_thresh_well_supported    = SQ(scale_(6));
    const double        length_thresh_well_supported  = scale_(6);
    const double        length_thresh_small_overhang  = scale_(2);
    const double        length_thresh_max_overhang    = scale_(30);
    const double        radius_thresh_small_overhang  = 2.5 * extrusion_width_scaled;
    static const double sharp_tail_max_support_height = 16.f;
    // a region is considered well supported if the number of layers below it exceeds this threshold
    const int thresh_layers_below = 10 / (m_resolved_support_flow ? m_slicing_params.layer_height : config.layer_height.value);
    // +1 makes the threshold inclusive
    double thresh_angle        = config.support_threshold_angle.value > EPSILON ? config.support_threshold_angle.value + 1 : 30;
    thresh_angle               = std::min(thresh_angle, 89.); // should be smaller than 90
    const double threshold_rad = Geometry::deg2rad(thresh_angle);
    auto   enforcer_overhang_offset  = scaled<double>(config.tree_support_tip_diameter.value);

    // A region is tested against clusters in their original order. Its expansion
    // is independent of the candidate cluster and is computed only on first use.
    struct ClusterRegionExpansion
    {
        ExPolygons polygons;
        BoundingBox bbox;
        bool ready = false;
    };

    // Clusters are visited in creation-layer order. Keep a bounded window of
    // lower-layer offsets for this serial pass with a fixed extrusion width.
    struct LowerSupportEntry {
        const Layer* layer = nullptr;
        ExPolygons   polygons;
    };
    using LowerSupportCache = std::array<LowerSupportEntry, 16>;

    // for small overhang removal
    struct OverhangCluster
    {
        std::map<int, ExPolygons> layer_overhangs;
        ExPolygons                merged_poly;
        BoundingBox               merged_bbox;
        int                       min_layer = 1e7;
        int                       max_layer = 0;
        coordf_t                  offset    = 0;
        bool                      collect_merged_geometry;

        OverhangType type = Normal;
        bool         is_cantilever() { return type & Cantilever; }
        bool         is_sharp_tail() { return type & SharpTail; }
        bool         is_type(OverhangType type_mask) { return type & type_mask; }
        void         set_type(OverhangType type_mask, bool is)
        {
            if (is)
                type = OverhangType(type | type_mask);
            else
                type = OverhangType(type & (~type_mask));
        }
        OverhangCluster(const ExPolygon* expoly, int layer_nr, bool collect_geometry)
            : collect_merged_geometry(collect_geometry) { push_back(expoly, layer_nr); }
        void push_back(const ExPolygon* expoly, int layer_nr)
        {
            auto it = layer_overhangs.find(layer_nr);
            if (it == layer_overhangs.end())
                layer_overhangs.emplace(layer_nr, ExPolygons{*expoly});
            else
                layer_overhangs[layer_nr].emplace_back(*expoly);
            auto dilate1 = offset_ex(*expoly, offset);
            if (collect_merged_geometry && !dilate1.empty())
                merged_poly = union_ex(merged_poly, dilate1);
            min_layer = std::min(min_layer, layer_nr);
            max_layer = std::max(max_layer, layer_nr);
            merged_bbox.merge(get_extents(dilate1));
        }
        int  height() { return max_layer - min_layer + 1; }
        bool intersects(const ExPolygon& region, int layer_nr, coordf_t offset)
        {
            if (layer_nr < 1)
                return false;
            auto it = layer_overhangs.find(layer_nr - 1);
            if (it == layer_overhangs.end())
                return false;
            const ExPolygons overhangs = it->second;

            this->offset        = offset;
            auto        dilate1 = offset_ex(region, offset);
            BoundingBox bbox    = get_extents(dilate1);
            if (!merged_bbox.overlap(bbox))
                return false;
            return overlaps(overhangs, dilate1);
        }
        // it's basically the combination of push_back and intersects, but saves an offset_ex
        bool push_back_if_intersects(const ExPolygon& region, int layer_nr, coordf_t offset, ClusterRegionExpansion& expansion)
        {
            bool is_intersect = false;
            this->offset      = offset;
            do {
                if (layer_nr < 1)
                    break;
                auto it = layer_overhangs.find(layer_nr - 1);
                if (it == layer_overhangs.end())
                    break;
                const ExPolygons overhangs = it->second;

                if (!expansion.ready) {
                    expansion.polygons = offset_ex(region, offset);
                    if (!expansion.polygons.empty())
                        expansion.bbox = get_extents(expansion.polygons);
                    expansion.ready = true;
                }
                if (expansion.polygons.empty())
                    break;
                if (!merged_bbox.overlap(expansion.bbox))
                    break;
                is_intersect = overlaps(overhangs, expansion.polygons);
            } while (0);
            if (is_intersect) {
                auto it = layer_overhangs.find(layer_nr);
                if (it == layer_overhangs.end())
                    layer_overhangs.emplace(layer_nr, ExPolygons{region});
                else
                    layer_overhangs[layer_nr].emplace_back(region);
                if (collect_merged_geometry)
                    merged_poly = union_ex(merged_poly, expansion.polygons);
                min_layer   = std::min(min_layer, layer_nr);
                max_layer   = std::max(max_layer, layer_nr);
                merged_bbox.merge(expansion.bbox);
            }
            return is_intersect;
        }

        void check_small_overhang(const PrintObject* object,
                                  LowerSupportCache& cache,
                                  coordf_t           extrusion_width_scaled,
                                  double             length_thresh_small_overhang,
                                  double             radius_thresh_small_overhang,
                                  double             length_thresh_max_overhang)
        {
            set_type(Small, false);
            if ((type & SharpTail) || (type & Cantilever))
                return;

            bool  all_layers_are_small = true;
            float avg_width            = 0;
            float avg_area             = 0;
            int   num_layers           = 0;
            for (auto it = layer_overhangs.begin(); it != layer_overhangs.end(); it++) {
                const ExPolygons& overhangs   = it->second;
                ExPolygons       erodel       = offset_ex(overhangs, -extrusion_width_scaled / 2);
                coord_t          narrow_width = 0;
                for (auto& poly : erodel) {
                    Point bbox_sz = get_extents(poly).size();
                    narrow_width  = std::max(narrow_width, std::min(bbox_sz.x(), bbox_sz.y()));
                }
                if (narrow_width > extrusion_width_scaled)
                    all_layers_are_small = false;
                avg_width += narrow_width;
                avg_area += area(overhangs);
                num_layers++;
            }
            avg_width /= num_layers;
            avg_area /= num_layers;
            bool is_small_overhang = all_layers_are_small && avg_width < extrusion_width_scaled / 2 &&
                                     avg_area < SQ(length_thresh_small_overhang) && this->height() < 3;

            if (!is_small_overhang) {
                ExPolygons erodel  = offset_ex(merged_poly, -radius_thresh_small_overhang);
                Point      bbox_sz = get_extents(erodel).size();

                if (erodel.empty()) {
                    Point _bbox_sz = get_extents(merged_poly).size();
                    if (_bbox_sz.x() <= length_thresh_max_overhang && _bbox_sz.y() <= length_thresh_max_overhang) {
                        is_small_overhang = true;
                    }
                } else if (bbox_sz.x() < length_thresh_small_overhang && bbox_sz.y() < length_thresh_small_overhang &&
                           this->height() < length_thresh_small_overhang / 2) {
                    is_small_overhang = true;
                }
            }

            set_type(Small, is_small_overhang);
        }

        void check_polygon_node(float thresh_big_overhang, const ExPolygons& m_layer_outlines_below)
        {
            if (area(merged_poly) > SQ(thresh_big_overhang))
                set_type(BigFlat, true);
            else if (merged_bbox.size().any_comp(thresh_big_overhang, ">") && min_layer < 20) {
                // Only thin-plate candidates need the model outline. On painted supports,
                // eroding it for every cluster can dominate overhang classification.
                ExPolygons outlines_below_eroded = offset_ex(m_layer_outlines_below, -this->offset);
                if (!overlaps(merged_poly, outlines_below_eroded))
                    set_type(ThinPlate, true);
            }
        }
    };
    std::vector<OverhangCluster> overhangClusters;

    auto find_and_insert_cluster = [](auto& regionClusters, const ExPolygon& region, int layer_nr, coordf_t offset,
                                      bool collect_merged_geometry, const std::vector<size_t>* active_candidates) {
        OverhangCluster* cluster = nullptr;
        ClusterRegionExpansion expansion;
        if (active_candidates != nullptr) {
            size_t visited_prefix = regionClusters.size();
            for (size_t i : *active_candidates) {
                auto* cluster_i = &regionClusters[i];
                if (cluster_i->push_back_if_intersects(region, layer_nr, offset, expansion)) {
                    cluster = cluster_i;
                    visited_prefix = i + 1;
                    break;
                }
            }
            // Failed candidates also receive offset in the original scan. Restore the
            // same visited prefix before publishing a match or constructing a new cluster.
            for (size_t i = 0; i < visited_prefix; ++i)
                regionClusters[i].offset = offset;
        } else {
            for (size_t i = 0; i < regionClusters.size(); ++i) {
                auto* cluster_i = &regionClusters[i];
                if (cluster_i->push_back_if_intersects(region, layer_nr, offset, expansion)) {
                    cluster = cluster_i;
                    break;
                }
            }
        }
        if (!cluster) {
            cluster = &regionClusters.emplace_back(&region, layer_nr, collect_merged_geometry);
        }
        return cluster;
    };

    if (!is_tree(stype))
        return;

    max_cantilever_dist      = 0;
    m_highest_overhang_layer = 0;
    long_bridge_roofs_by_layer.clear();
    long_bridge_roofs_by_layer.resize(m_object->layer_count());
    long_internal_solid_roofs_by_layer.clear();
    long_internal_solid_roofs_by_layer.resize(m_object->layer_count());

    // calc the extrudable expolygons of each layer
    std::atomic<size_t> prepared_layers{0};
    report_progress(progress_phase(1), 0, total_layers, true);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object->layer_count()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
            if (m_object->print()->canceled())
                break;
            Layer* layer = m_object->get_layer(layer_nr);
            // Filter out areas whose diameter that is smaller than extrusion_width, but we don't want to lose any details.
            layer->lslices_extrudable = intersection_ex(layer->lslices,
                                                        offset2_ex(layer->lslices, -extrusion_width_scaled / 2, extrusion_width_scaled));
            layer->loverhangs.clear();
            layer->loverhangs_with_type.clear();
            layer->sharp_tails.clear();
            layer->sharp_tails_height.clear();
            layer->cantilevers.clear();
            const size_t completed = prepared_layers.fetch_add(1, std::memory_order_relaxed) + 1;
            report_progress(progress_phase(1), completed, total_layers, false);
        }
    });
    report_progress(progress_phase(1), prepared_layers.load(std::memory_order_relaxed), total_layers, true);

    // Keep expensive per-layer calculations independent from Layer state. Workers publish into
    // stable result slots; Layer state is updated only after all workers have completed.
    struct LayerDetectionResult
    {
        ExPolygons         overhangs;
        ExPolygons         sharp_tails;
        std::vector<float> sharp_tail_heights;
        ExPolygons         cantilevers;
        double             max_cantilever_distance = 0.0;
        bool               has_sharp_tails          = false;
        bool               has_cantilever           = false;
        bool               is_complex               = false;
    };
    std::vector<LayerDetectionResult> layer_detection_results(m_object->layer_count());
    constexpr size_t complex_overhang_threshold = 100;

    // main part of overhang detection can be parallel
    report_progress(progress_phase(2), 0, total_layers, true);

    const bool support_enabled = m_object_config->enable_support.value;
    auto enforcers = support_enabled ? m_object->slice_support_enforcers() : std::vector<Polygons>{};
    auto blockers  = support_enabled ? m_object->slice_support_blockers() : std::vector<Polygons>{};
    m_vertical_enforcer_points.clear();
    if (support_enabled && m_object->model_object()->is_fdm_support_painted()) {
        // BLOCKER and ENFORCER projections are independent (disjoint triangle subsets, separate output
        // vectors), so run them concurrently to halve the painted-support projection wall time.
        tbb::parallel_invoke(
            [&] { m_object->project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, blockers); },
            [&] { m_object->project_and_append_custom_facets(false, EnforcerBlockerType::ENFORCER, enforcers, &m_vertical_enforcer_points); }
        );
        // slice_mesh_slabs emits one polygon per painted triangle per layer, so each layer can hold
        // hundreds of overlapping pieces. Every downstream clipper op (intersection_ex / diff_ex /
        // offset_ex / safe_offset_inc) scales with that polygon count and runs both in detect_overhangs
        // here and per-layer inside generate_initial_areas for organic. Collapse the painted polygons
        // into a clean shape once per layer in parallel so the rest of the pipeline pays the cheaper
        // bill.
        constexpr size_t painted_union_threshold = 8;
        const size_t     max_painted_layers      = std::max(enforcers.size(), blockers.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, max_painted_layers), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t i = range.begin(); i < range.end(); ++i) {
                if (i < enforcers.size() && enforcers[i].size() > painted_union_threshold)
                    enforcers[i] = union_(enforcers[i]);
                if (i < blockers.size() && blockers[i].size() > painted_union_threshold)
                    blockers[i] = union_(blockers[i]);
            }
        });
    }
    auto trim_tail_empty = [](auto& vec) {
        auto rit = std::find_if(vec.rbegin(), vec.rend(), [](const auto& e) { return !e.empty(); });
        if (rit != vec.rend()) {
            vec.erase(rit.base(), vec.end());
        } else {
            vec.clear();
        }
    };
    trim_tail_empty(enforcers);
    trim_tail_empty(blockers);

    // These are already computed while detecting ordinary overhangs. Keep only the
    // inputs needed by a possible second pass, without repeating any geometry work.
    struct SharpTailInput
    {
        ExPolygons blocker;
        ExPolygons enforced_overhangs;
        bool       eligible = false;
    };
    std::vector<SharpTailInput> sharp_tail_inputs;
    if (is_auto(stype) && config_detect_sharp_tails)
        sharp_tail_inputs.resize(total_layers);

    std::atomic<size_t> detected_layers{0};
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object->layer_count()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
            if (m_object->print()->canceled())
                break;
            const size_t completed = detected_layers.fetch_add(1, std::memory_order_relaxed) + 1;
            report_progress(progress_phase(2), completed, total_layers, false);
            // FIXME the param enforce_support_layers is not set yet
            if (!(is_auto(stype) || (enforce_support_layers > 0 && layer_nr >= enforce_support_layers) ||
                  (layer_nr < enforcers.size() && !enforcers[layer_nr].empty())))
                continue;

            Layer* layer = m_object->get_layer(layer_nr);
            LayerDetectionResult& layer_result = layer_detection_results[layer_nr];

            if (layer->lower_layer == nullptr) {
                ExPolygons curr_polys = layer->lslices_extrudable;
                if (layer_nr < blockers.size() && !blockers[layer_nr].empty())
                    curr_polys = diff_ex(curr_polys, offset_ex(union_(blockers[layer_nr]), scale_(radius_sample_resolution)));
                for (auto& slice : curr_polys) {
                    auto bbox_size = get_extents(slice).size();
                    if (!((bbox_size.x() > length_thresh_well_supported || bbox_size.y() > length_thresh_well_supported)) &&
                        g_config_support_sharp_tails) {
                        layer_result.sharp_tails.push_back(slice);
                        layer_result.sharp_tail_heights.push_back(layer->height);
                    }
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                    SVG::export_expolygons(debug_out_path("sharp_tail_orig_%.02f.svg", layer->print_z), {slice});
#endif
                }
                continue;
            }

            Layer*   lower_layer              = layer->lower_layer;
            coordf_t lower_layer_offset       = layer_nr < enforce_support_layers ? -0.15 * extrusion_width :
                                                                                    (float) lower_layer->height / tan(threshold_rad);
            lower_layer_offset                = std::min(lower_layer_offset, extrusion_width);
            coordf_t    support_offset_scaled = scale_(lower_layer_offset);
            ExPolygons& curr_polys            = layer->lslices_extrudable;
            ExPolygons& lower_polys           = lower_layer->lslices_extrudable;
            ExPolygons  lower_layer_offseted  = offset_ex(lower_polys, support_offset_scaled, SUPPORT_SURFACES_OFFSET_PARAMETERS);

            // add enforcer
            ExPolygons enforced_overhangs;
            ExPolygons blocker;
            const bool has_enforcer_layer = layer_nr < enforcers.size() && !enforcers[layer_nr].empty();
            if (has_enforcer_layer)
                enforced_overhangs = intersection_ex(diff_ex(layer->lslices_extrudable, lower_layer->lslices_extrudable),
                                                     enforcers[layer_nr]);
            if (is_auto(stype)) {
                // normal overhang
                layer_result.overhangs = std::move(diff_ex(curr_polys, lower_layer_offseted));
                // if is auto, add blocker first
                if (layer_nr < blockers.size() && !blockers[layer_nr].empty()) {
                    // Arthur: union_ is a must because after mirroring, the blocker polygons are in left-hand coordinates, ie clockwise,
                    // which are not valid polygons, and will be removed by offset_ex. union_ can make these polygons right.
                    blocker = offset_ex(union_(blockers[layer_nr]), scale_(radius_sample_resolution));
                    if (!blocker.empty())
                        layer_result.overhangs = diff_ex(layer_result.overhangs, blocker);
                }
                if (!enforced_overhangs.empty()) {
                    enforced_overhangs = diff_ex(offset_ex(enforced_overhangs, enforcer_overhang_offset), lower_layer->lslices_extrudable);
                    layer_result.overhangs = union_ex(layer_result.overhangs, enforced_overhangs);
                }
            } else if (has_enforcer_layer && lower_layer) {
                if (!enforced_overhangs.empty()) {
                    // FIXME this is a hack to make enforcers work on steep overhangs. See STUDIO-7538.
                    enforced_overhangs = diff_ex(offset_ex(enforced_overhangs, enforcer_overhang_offset), lower_layer->lslices_extrudable);
                    layer_result.overhangs = std::move(enforced_overhangs);
                }
            }

            // The fallback is based on geometry, never on elapsed wall time or
            // which worker happens to reach this point first.
            layer_result.is_complex = layer_result.overhangs.size() > complex_overhang_threshold;
            if (layer_result.is_complex)
                continue;

            if (!sharp_tail_inputs.empty()) {
                SharpTailInput& input = sharp_tail_inputs[layer_nr];
                input.blocker = std::move(blocker);
                input.enforced_overhangs = std::move(enforced_overhangs);
                input.eligible = true;
            }

            // check cantilever
            auto lower_layer_support_thresh = offset_ex(lower_polys, extrusion_width_scaled, SUPPORT_SURFACES_OFFSET_PARAMETERS);
            // lower_layer_offset may be very small, so we need to do max and then add 0.1
            lower_layer_offseted = offset_ex(lower_layer_offseted, scale_(std::max(extrusion_width - lower_layer_offset, 0.) + 0.1));
            for (ExPolygon& poly : layer_result.overhangs) {
                // check if there is some contour that is totally floating
                bool   is_cantilever = false;
                double dist_max      = 0;
                for (size_t i = 0; i < poly.num_contours(); i++) {
                    Polygon contour      = poly.contour_or_hole(i);
                    bool    is_floating  = true;
                    double  tmp_dist_max = 0;
                    for (const auto& pt : contour.points) {
                        if (is_inside_ex(lower_layer_support_thresh, pt)) {
                            is_floating = false;
                            break;
                        } else
                            tmp_dist_max = std::max(tmp_dist_max,
                                                    (projection_onto(lower_layer_support_thresh, pt) - pt).cast<double>().norm());
                    }
                    if (is_floating) {
                        is_cantilever = true;
                        dist_max      = tmp_dist_max;
                        break;
                    }
                }
                if (!is_cantilever) {
                    dist_max                     = 0;
                    auto     cluster_boundary_ex = intersection_ex(poly, lower_layer_offseted);
                    Polygons cluster_boundary    = to_polygons(cluster_boundary_ex);
                    if (cluster_boundary.empty())
                        continue;

                    for (auto& pt : poly.contour.points) {
                        double dist_pt = std::numeric_limits<double>::max();
                        for (auto& ply : cluster_boundary) {
                            double d = ply.distance_to(pt);
                            dist_pt  = std::min(dist_pt, d);
                        }
                        dist_max = std::max(dist_max, dist_pt);
                    }
                    is_cantilever = dist_max > scale_(3);
                }
                // is cantilever if the farmost point is larger than 3mm away from base or some contour is totally floating
                if (is_cantilever) {
                    layer_result.max_cantilever_distance = std::max(layer_result.max_cantilever_distance, dist_max);
                    layer_result.cantilevers.emplace_back(poly);
                    BOOST_LOG_TRIVIAL(debug) << "found a cantilever cluster. layer_nr=" << layer_nr << dist_max;
                    layer_result.has_cantilever = true;
                }
            }
        }
    }); // end tbb::parallel_for
    report_progress(progress_phase(2), detected_layers.load(std::memory_order_relaxed), total_layers, true);

    // Object-wide fallback is decided only after every layer has published its
    // ordinary overhangs. Workers never change one another's detection policy.
    const size_t complex_layers = std::count_if(
        layer_detection_results.begin(), layer_detection_results.end(),
        [](const LayerDetectionResult& result) { return result.is_complex; });
    if (complex_layers != 0) {
        config_detect_sharp_tails = false;
        config_remove_small_overhangs = false;
        BOOST_LOG_TRIVIAL(info) << "Tree support overhang complexity fallback: "
                               << complex_layers << " layers exceed " << complex_overhang_threshold
                               << " regions; disable object-wide sharp-tail detection and small-overhang removal.";
    } else if (!sharp_tail_inputs.empty()) {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, total_layers), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); ++layer_nr) {
                if (m_object->print()->canceled())
                    break;
                const SharpTailInput& input = sharp_tail_inputs[layer_nr];
                if (!input.eligible)
                    continue;
                Layer* layer = m_object->get_layer(layer_nr);
                Layer* lower_layer = layer->lower_layer;
                const ExPolygons& curr_polys = layer->lslices_extrudable;
                const ExPolygons& lower_polys = lower_layer->lslices_extrudable;
                const ExPolygons& blocker = input.blocker;
                const ExPolygons& enforced_overhangs = input.enforced_overhangs;
                LayerDetectionResult& layer_result = layer_detection_results[layer_nr];
                ExPolygons curr = curr_polys;
                if (!blocker.empty())
                    curr = diff_ex(curr, blocker);
                if (!enforced_overhangs.empty())
                    curr = union_ex(curr, enforced_overhangs);
                // BBS detect sharp tail
                for (const ExPolygon& expoly : curr) {
                    bool is_sharp_tail = false;
                    // 1. nothing below
                    // this is a sharp tail region if it's floating and non-ignorable
                    if (!overlaps(offset_ex(expoly, 0.1 * extrusion_width_scaled), lower_polys) &&
                        area(expoly) < SQ(m_support_params.thresh_big_overhang)) {
                        is_sharp_tail = !offset_ex(expoly, -0.1 * extrusion_width_scaled).empty();
                    }
                    if (is_sharp_tail && lower_layer->lower_layer) {
                        if (overlaps(offset_ex(expoly, 0.1 * extrusion_width_scaled), lower_layer->lower_layer->lslices_extrudable))
                            is_sharp_tail = false;
                    }
                    if (is_sharp_tail) {
                        layer_result.sharp_tails.push_back(expoly);
                        layer_result.sharp_tail_heights.push_back(0);

                        layer_result.has_sharp_tails = true;
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                        SVG::export_expolygons(debug_out_path("sharp_tail_orig_%.02f.svg", layer->print_z), {expoly});
#endif
                    }
                }
            }
        });
    }
    // Release the cached geometry before publishing results and grouping clusters.
    sharp_tail_inputs.clear();
    for (size_t layer_nr = 0; layer_nr < layer_detection_results.size(); ++layer_nr) {
        LayerDetectionResult& result = layer_detection_results[layer_nr];
        Layer*                layer  = m_object->get_layer(layer_nr);
        layer->sharp_tails            = std::move(result.sharp_tails);
        layer->sharp_tails_height     = std::move(result.sharp_tail_heights);
        layer->cantilevers            = std::move(result.cantilevers);
        max_cantilever_dist           = std::max(max_cantilever_dist, result.max_cantilever_distance);
        has_sharp_tails               = has_sharp_tails || result.has_sharp_tails;
        has_cantilever                = has_cantilever || result.has_cantilever;
    }

    BOOST_LOG_TRIVIAL(info) << "max_cantilever_dist=" << max_cantilever_dist;
    if (check_support_necessity)
        return;

    // minimum_support_area
    const coordf_t minimum_support_area = scale_(scale_(config.minimum_support_area.value));

    // check if the sharp tails should be extended higher
    report_progress(progress_phase(3), 0, total_layers, true);
    if (is_auto(stype) && config_detect_sharp_tails) {
        for (size_t layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
            if (m_object->print()->canceled())
                break;
            report_progress(progress_phase(3), layer_nr + 1, total_layers, false);

            Layer* layer       = m_object->get_layer(layer_nr);
            Layer* lower_layer = layer->lower_layer;
            if (!lower_layer)
                continue;

            // BBS detect sharp tail
            const ExPolygons& lower_layer_sharptails        = lower_layer->sharp_tails;
            const auto&       lower_layer_sharptails_height = lower_layer->sharp_tails_height;

            ExPolygons curr_polys = layer->lslices_extrudable;
            if (!blockers.empty() && layer_nr < blockers.size() && !blockers[layer_nr].empty())
                curr_polys = diff_ex(curr_polys, offset_ex(union_(blockers[layer_nr]), scale_(radius_sample_resolution)));
            if (!enforcers.empty() && layer_nr < enforcers.size() && !enforcers[layer_nr].empty())
                curr_polys = union_ex(curr_polys, intersection_ex(diff_ex(layer->lslices_extrudable, lower_layer->lslices_extrudable),
                                                                  enforcers[layer_nr]));
            for (ExPolygon& expoly : curr_polys) {
                bool  is_sharp_tail = false;
                float accum_height  = layer->height;
                do {
                    // 2. something below
                    // check whether this is above a sharp tail region.

                    // 2.1 If no sharp tail below, this is considered as common region.
                    ExPolygons supported_by_lower = intersection_ex({expoly}, lower_layer_sharptails);
                    if (supported_by_lower.empty()) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.2 If sharp tail below, check whether it support this region enough.
#if 0
                    // judge by area isn't reliable, failure cases include 45 degree rotated cube
                    float       supported_area = area(supported_by_lower);
                    if (supported_area > area_thresh_well_supported) {
                        is_sharp_tail = false;
                        break;
                    }
#endif
                    BoundingBox bbox = get_extents(supported_by_lower);
                    if (bbox.size().x() > length_thresh_well_supported && bbox.size().y() > length_thresh_well_supported) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.3 check whether sharp tail exceed the max height
                    for (size_t i = 0; i < lower_layer_sharptails.size(); i++) {
                        if (lower_layer_sharptails[i].overlaps(expoly)) {
                            accum_height += lower_layer_sharptails_height[i];
                            break;
                        }
                    }
                    if (accum_height > sharp_tail_max_support_height) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.4 if the area grows fast than threshold, it get connected to other part or
                    // it has a sharp slop and will be auto supported.
                    ExPolygons new_overhang_expolys = diff_ex({expoly}, lower_layer_sharptails);
                    if ((get_extents(new_overhang_expolys).size() - get_extents(lower_layer_sharptails).size())
                            .both_comp(Point(scale_(5), scale_(5)), ">") ||
                        !offset_ex(new_overhang_expolys, -5.0 * extrusion_width_scaled).empty()) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.5 mark the expoly as sharptail
                    is_sharp_tail = true;
                } while (0);

                if (is_sharp_tail) {
                    layer->sharp_tails.push_back(expoly);
                    layer->sharp_tails_height.push_back(accum_height);
                }
            }
        }
    }
    report_progress(progress_phase(3), total_layers, total_layers, true);

    // Matching uses raw per-layer overhangs and merged_bbox, not merged_poly.
    // The post-snapshot polygon classification below is not published to the output.
    // Only small-overhang filtering (or debug geometry) consumes the accumulated union.
    bool collect_merged_geometry = is_auto(stype) && config_remove_small_overhangs;
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    collect_merged_geometry = true;
#endif

    // group overhang clusters
    report_progress(progress_phase(4), 0, total_layers, true);
    for (size_t layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
        if (m_object->print()->canceled())
            break;
        report_progress(progress_phase(4), layer_nr + 1, total_layers, false);
        Layer* layer = m_object->get_layer(layer_nr);
        std::vector<size_t> active_cluster_indices;
        // Small inputs retain the direct scan; indexing must amortize its setup cost.
        const bool use_candidate_index = overhangClusters.size() >= 128 && !layer_detection_results[layer_nr].overhangs.empty();
        if (use_candidate_index && layer_nr > 0) {
            for (size_t i = 0; i < overhangClusters.size(); ++i) {
                const auto& per_layer = overhangClusters[i].layer_overhangs;
                if (per_layer.find(int(layer_nr) - 1) != per_layer.end())
                    active_cluster_indices.push_back(i);
            }
        }
        // Freeze the previous-layer candidates in original cluster order. A cluster
        // created on this layer has no previous-layer data and cannot match here.
        for (auto& overhang : layer_detection_results[layer_nr].overhangs) {
            const bool is_cantilever = overlaps({overhang}, layer->cantilevers);
            OverhangCluster* cluster = find_and_insert_cluster(overhangClusters, overhang, layer_nr, extrusion_width_scaled,
                                                                  collect_merged_geometry,
                                                                  use_candidate_index ? &active_cluster_indices : nullptr);
            if (is_cantilever)
                cluster->set_type(Cantilever, true);
        }
    }
    report_progress(progress_phase(4), total_layers, total_layers, true);

    LowerSupportCache lower_support_cache{};
    size_t processed_clusters = 0;
    report_progress(progress_phase(5), 0, overhangClusters.size(), true);
    for (auto& cluster : overhangClusters) {
        bool enforce_add = false;
        // remove small overhangs
        if (is_auto(stype) && config_remove_small_overhangs) {
            // 3. check whether the small overhang is sharp tail
            cluster.set_type(SharpTail, false);
            for (size_t layer_id = cluster.min_layer; layer_id <= cluster.max_layer; layer_id++) {
                Layer* layer = m_object->get_layer(layer_id);
                if (overlaps(layer->sharp_tails, cluster.layer_overhangs[layer_id])) {
                    cluster.set_type(SharpTail, true);
                    break;
                }
            }
            if (!enforcers.empty() && cluster.min_layer < enforcers.size()) {
                for (size_t layer_id = cluster.min_layer; layer_id <= cluster.max_layer; layer_id++) {
                    if (layer_id >= enforcers.size())
                        break;
                    if (enforcers[layer_id].empty())
                        continue;
                    if (overlaps(to_expolygons(enforcers[layer_id]), cluster.layer_overhangs[layer_id])) {
                        enforce_add = true;
                        break;
                    }
                }
            }

            cluster.check_small_overhang(m_object, lower_support_cache, extrusion_width_scaled, length_thresh_small_overhang, radius_thresh_small_overhang,
                                         length_thresh_max_overhang);

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
            const Layer* layer1 = m_object->get_layer(cluster.min_layer);
            std::string  fname  = debug_out_path("overhangCluster_%d-%d_%.2f-%.2f_tail=%d_cantilever=%d_small=%d.svg", cluster.min_layer,
                                                 cluster.max_layer, layer1->print_z, m_object->get_layer(cluster.max_layer)->print_z,
                                                 cluster.is_sharp_tail(), cluster.is_cantilever(), cluster.is_type(Small));
            SVG::export_expolygons(fname, {{layer1->lslices, {"min_layer_lslices", "red", 0.5}},
                                           {m_object->get_layer(cluster.max_layer)->lslices, {"max_layer_lslices", "yellow", 0.5}},
                                           {cluster.merged_poly, {"overhang", "blue", 0.5}},
                                           {cluster.is_cantilever() ? layer1->cantilevers :
                                                                      offset_ex(cluster.merged_poly, -1 * extrusion_width_scaled),
                                            {cluster.is_cantilever() ? "cantilever" : "erode1", "green", 0.5}}});
#endif
        }

        if (!cluster.is_type(Small) || enforce_add) {
            const int overhang_type = (!is_auto(stype) ? (cluster.type | OverhangType::Enforced) : cluster.type);
            if (collect_merged_geometry)
                cluster.check_polygon_node(m_support_params.thresh_big_overhang, m_ts_data->m_layer_outlines_below[cluster.min_layer - 1]);
            for (auto it = cluster.layer_overhangs.begin(); it != cluster.layer_overhangs.end(); it++) {
                int        layer_nr  = it->first;
                ExPolygons overhangs = it->second;
                if (cluster.is_type(Small)) {
                    if (layer_nr >= enforcers.size() || enforcers[layer_nr].empty() ||
                        !overlaps(to_expolygons(enforcers[layer_nr]), overhangs))
                        continue;
                    overhangs = intersection_ex(overhangs, enforcers[layer_nr]);
                }
                for (const auto& overhang : overhangs)
                    add_overhang(m_object->get_layer(layer_nr), overhang, overhang_type);
            }
        }
        ++processed_clusters;
        report_progress(progress_phase(5), processed_clusters, overhangClusters.size(), false);
    }
    report_progress(progress_phase(5), processed_clusters, overhangClusters.size(), true);

    std::atomic<int>    layers_with_overhangs{0};
    const int           layers_with_enforcers = 0;
    std::atomic<bool>   finalized_sharp_tails{has_sharp_tails};
    std::atomic<bool>   finalized_cantilevers{has_cantilever};
    std::atomic<size_t> highest_overhang_layer{m_highest_overhang_layer};
    std::atomic<size_t> finalized_layers{0};
    const auto update_highest_overhang_layer = [&highest_overhang_layer](size_t layer_nr) {
        size_t current = highest_overhang_layer.load(std::memory_order_relaxed);
        while (current < layer_nr &&
               !highest_overhang_layer.compare_exchange_weak(current, layer_nr, std::memory_order_relaxed)) {
        }
    };
    report_progress(progress_phase(6), 0, total_layers, true);
    const auto finalize_layer = [&](size_t layer_nr) {
        auto layer       = m_object->get_layer(layer_nr);
        auto lower_layer = layer->lower_layer;

        if (support_critical_regions_only && is_auto(stype)) {
            if (lower_layer == nullptr || enforcers.empty() || layer_nr >= enforcers.size() || enforcers[layer_nr].empty()) {
                layer->loverhangs.clear();
                layer->loverhangs_with_type.clear();
                for (const auto& cantilever : layer->cantilevers)
                    add_overhang(layer, cantilever, OverhangType::Cantilever);
            } else {
                ExPolygons enforced_overhangs = offset_ex(to_expolygons(enforcers[layer_nr]), enforcer_overhang_offset);
                ExPolygons loverhangs_new;
                std::vector<std::pair<ExPolygon, int>> loverhangs_with_type_new;
                ExPolygons                             bigflat;
                for (auto& overhang_part : layer->loverhangs_with_type) {
                    const auto& overhang = overhang_part.first;
                    auto        type     = overhang_part.second;
                    ExPolygons  overhangs;
                    if (type & OverhangType::Cantilever || type & OverhangType::SharpTail)
                        overhangs = {overhang};
                    else if (overlaps(enforced_overhangs, overhang)) {
                        overhangs = intersection_ex(enforced_overhangs, overhang);
                    }
                    if (!overhangs.empty()) {
                        if (type & OverhangType::BigFlat)
                            append(bigflat, overhangs);
                        else
                            for (const auto& expoly : overhangs) {
                                loverhangs_new.emplace_back(expoly);
                                loverhangs_with_type_new.emplace_back(std::make_pair(expoly, type));
                            }
                    }
                }
                for (const auto& expoly : union_ex(bigflat)) {
                    loverhangs_new.emplace_back(expoly);
                    loverhangs_with_type_new.emplace_back(std::make_pair(expoly, OverhangType::BigFlat));
                }
                layer->loverhangs           = std::move(loverhangs_new);
                layer->loverhangs_with_type = std::move(loverhangs_with_type_new);
            }
        }

        // add support for every 1mm height for sharp tails
        if (lower_layer && !layer->sharp_tails_height.empty()) {
            ExPolygons lower_layer_expanded = offset_ex(lower_layer->lslices_extrudable, SCALED_RESOLUTION);
            for (size_t i = 0; i < layer->sharp_tails_height.size(); i++) {
                ExPolygons areas        = diff_clipped({layer->sharp_tails[i]}, lower_layer_expanded);
                float      accum_height = layer->sharp_tails_height[i];
                if (!areas.empty() && int(accum_height * 10) % 5 == 0) {
                    finalized_sharp_tails.store(true, std::memory_order_relaxed);
                    for (auto& area : areas) {
                        add_overhang(layer, area,
                                     accum_height < EPSILON ? (OverhangType::SharpTail | OverhangType::SharpTailLowesst) :
                                                              OverhangType::SharpTail);
                    }
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                    SVG::export_expolygons(debug_out_path("sharp_tail_%.02f.svg", layer->print_z), areas);
#endif
                }
            }
        }

        // Supplemental bridge and solid roofs are only for automatic support.
        if (is_auto(stype) && config.support_interface_top_layers.value > 0) {
            ExPolygons long_bridge_roofs;
            ExPolygons long_internal_solid_roofs;
            for (LayerRegion* region : layer->regions()) {
                for (const Surface& surface : region->fill_surfaces.surfaces) {
                    if (surface.surface_type == stInternalSolid && is_long_internal_solid_roof_candidate(surface.expolygon))
                        long_internal_solid_roofs.emplace_back(surface.expolygon);
                    if (surface.surface_type != stBottomBridge)
                        continue;
                    if (!is_long_bridge_roof_candidate(surface.expolygon, extrusion_width_scaled))
                        continue;

                    if (!layer->loverhangs.empty()) {
                        ExPolygons bridge_overhangs = intersection_ex({surface.expolygon}, layer->loverhangs);
                        if (!bridge_overhangs.empty()) {
                            append(long_bridge_roofs, bridge_overhangs);
                            continue;
                        }
                    }
                    long_bridge_roofs.emplace_back(surface.expolygon);
                }
            }
            if (!long_bridge_roofs.empty())
                long_bridge_roofs_by_layer[layer_nr] = union_ex(long_bridge_roofs);
            if (!long_internal_solid_roofs.empty())
                long_internal_solid_roofs_by_layer[layer_nr] = union_ex(long_internal_solid_roofs);
        }

        if (max_bridge_length > 0 && layer->loverhangs.size() > 0 && lower_layer) {
            // do not break bridge as the interface will be poor, see #4318
            bool break_bridge = false;
            m_object->remove_bridges_from_contacts(lower_layer, layer, extrusion_width_scaled, &layer->loverhangs, max_bridge_length,
                                                   break_bridge);
        }

        int nDetected = layer->loverhangs.size();

        //// fill overhang_types
        // for (size_t i = 0; i < layer->loverhangs.size(); i++)
        //     overhang_types.emplace(&layer->loverhangs[i], i < nDetected ? OverhangType::Detected :
        //         i < nEnforced ? OverhangType::Enforced : OverhangType::SharpTail);

        if (!layer->loverhangs_with_type.empty()) {
            layers_with_overhangs.fetch_add(1, std::memory_order_relaxed);
            update_highest_overhang_layer(layer_nr);
        }
        if (layer_nr < long_bridge_roofs_by_layer.size() && !long_bridge_roofs_by_layer[layer_nr].empty())
            update_highest_overhang_layer(layer_nr);
        // if (nEnforced > 0) layers_with_enforcers++;
        if (!layer->cantilevers.empty())
            finalized_cantilevers.store(true, std::memory_order_relaxed);
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object->layer_count()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); ++layer_nr) {
            if (m_object->print()->canceled())
                break;
            finalize_layer(layer_nr);
            const size_t completed = finalized_layers.fetch_add(1, std::memory_order_relaxed) + 1;
            report_progress(progress_phase(6), completed, total_layers, false);
        }
    });
    has_sharp_tails          = finalized_sharp_tails.load(std::memory_order_relaxed);
    has_cantilever           = finalized_cantilevers.load(std::memory_order_relaxed);
    m_highest_overhang_layer = highest_overhang_layer.load(std::memory_order_relaxed);
    report_progress(progress_phase(6), total_layers, total_layers, true);

    BOOST_LOG_TRIVIAL(info) << "Tree support overhang detection done. " << layers_with_overhangs.load(std::memory_order_relaxed)
                            << " layers with overhangs. nEnforced=" << layers_with_enforcers;

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    for (const Layer* layer : m_object->layers()) {
        if (layer->loverhangs.empty() && (blockers.size() <= layer->id() || blockers[layer->id()].empty()))
            continue;

        SVG::export_expolygons(debug_out_path("overhang_areas_%d_%.2f.svg", layer->id(), layer->print_z),
                               {{m_object->get_layer(layer->id())->lslices_extrudable, {"lslices_extrudable", "yellow", 0.5}},
                                {layer->loverhangs, {"overhang", "red", 0.5}}});

        if (enforcers.size() > layer->id()) {
            SVG svg(format("SVG/enforcer_%s.svg", layer->print_z), m_object->bounding_box());
            if (svg.is_opened()) {
                svg.draw_outline(m_object->get_layer(layer->id())->lslices_extrudable, "yellow");
                svg.draw(enforcers[layer->id()], "red");
            }
        }
        if (blockers.size() > layer->id()) {
            SVG svg(format("SVG/blocker_%s.svg", layer->print_z), m_object->bounding_box());
            if (svg.is_opened()) {
                svg.draw_outline(m_object->get_layer(layer->id())->lslices_extrudable, "yellow");
                svg.draw(blockers[layer->id()], "red");
            }
        }
    }
#endif
}

// create support layers for raft and tree support
// if support is disabled, only raft layers are created
void TreeSupport::create_tree_support_layers()
{
    int layer_id = 0;
    if (m_raft_layers > 0) { // create raft layers
        coordf_t raft_print_z = 0.f;
        coordf_t raft_slice_z = 0.f;
        if (m_slicing_params.base_raft_layers > 0) {
            // Do not add the raft contact layer, 1st layer should use first_print_layer_height
            coordf_t height = m_slicing_params.first_print_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }
        // Insert the base layers.
        for (size_t i = 1; i < m_slicing_params.base_raft_layers; i++) {
            coordf_t height = m_slicing_params.base_raft_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }
        // Insert the interface layers.
        for (size_t i = 0; i < m_slicing_params.interface_raft_layers; i++) {
            coordf_t height = m_slicing_params.interface_raft_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }

        // Layers between the raft contacts and bottom of the object.
        double dist_to_go = m_slicing_params.object_print_z_min - raft_print_z;
        auto   nsteps     = int(ceil(dist_to_go / m_slicing_params.max_suport_layer_height));
        double height     = dist_to_go / nsteps;
        for (int i = 0; i < nsteps; ++i) {
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }
        m_raft_layers = layer_id;
    }
}

static inline BoundingBox fill_expolygon_generate_paths(
    ExtrusionEntitiesPtr& dst, ExPolygon& expolygon, Fill* filler, const FillParams& fill_params, ExtrusionRole role, const Flow& flow,
    bool* generation_complete = nullptr)
{
    Surface   surface(stInternal, std::move(expolygon));
    Polylines polylines;
    try {
        polylines = filler->fill_surface(&surface, fill_params);
    } catch (InfillFailedException&) {
        if (generation_complete != nullptr) *generation_complete = false;
    }

    BoundingBox fill_bbox;
    if (!polylines.empty()) {
        fill_bbox = polylines[0].bounding_box();
        for (auto& polyline : polylines)
            fill_bbox.merge(polyline.bounding_box());
    }

    extrusion_entities_append_paths(dst, std::move(polylines), role, flow.mm3_per_mm(), flow.width(), flow.height());

    return fill_bbox;
}

static inline std::vector<BoundingBox> fill_expolygons_generate_paths(
    ExtrusionEntitiesPtr& dst, ExPolygons& expolygons, Fill* filler, const FillParams& fill_params, ExtrusionRole role, const Flow& flow,
    bool* generation_complete = nullptr)
{
    std::vector<BoundingBox> fill_boxes;
    for (ExPolygon& expoly : expolygons) {
        auto box = fill_expolygon_generate_paths(dst, expoly, filler, fill_params, role, flow, generation_complete);
        fill_boxes.emplace_back(box);
    }
    return fill_boxes;
}

static bool is_tiny_tree_support_fragment(const ExPolygon& expoly, const Flow& flow)
{
    const double line_width = double(flow.scaled_width());
    if (line_width <= 0.)
        return false;

    // Filter only pieces around a single extrusion line; larger patches are left for the existing path logic.
    const double fragment_area_limit = sqr(1.25 * line_width);
    if (std::abs(area(expoly)) < fragment_area_limit)
        return true;

    const BoundingBox bbox       = get_extents(expoly);
    const Point       bbox_size  = bbox.size();
    const double      short_side = double(std::min(bbox_size.x(), bbox_size.y()));
    const double      long_side  = double(std::max(bbox_size.x(), bbox_size.y()));
    return short_side < 0.9 * line_width && long_side < 1.5 * line_width;
}

static void filter_tiny_tree_support_fragments(ExPolygons& expolys, const Flow& flow)
{
    expolys.erase(std::remove_if(expolys.begin(), expolys.end(),
                                 [&flow](const ExPolygon& expoly) { return is_tiny_tree_support_fragment(expoly, flow); }),
                  expolys.end());
}

static void _make_loops(
    ExtrusionEntitiesPtr& loops_entities, ExPolygons& support_area, ExtrusionRole role, size_t wall_count, const Flow& flow)
{
    Polygons                  loops;
    std::map<ExPolygon*, int> depth_per_expoly;
    std::list<ExPolygon>      expoly_list;

    for (ExPolygon& expoly : support_area) {
        expoly_list.emplace_back(std::move(expoly));
        depth_per_expoly.insert({&expoly_list.back(), 0});
    }
    if (expoly_list.empty())
        return;

    while (!expoly_list.empty()) {
        polygons_append(loops, to_polygons(expoly_list.front()));

        auto first_iter = expoly_list.begin();
        auto depth_iter = depth_per_expoly.find(&expoly_list.front());
        if (depth_iter->second + 1 < wall_count) {
            // ExPolygons expolys_new = offset_ex(expoly_list.front(), -float(flow.scaled_spacing()), jtSquare);
            //  shrink and then dilate to prevent overlapping and overflow
            ExPolygons expolys_new = offset2_ex({expoly_list.front()}, -1.4 * float(flow.scaled_spacing()),
                                                .4 * float(flow.scaled_spacing()));

            for (ExPolygon& expoly : expolys_new) {
                auto new_iter = expoly_list.insert(expoly_list.begin(), expoly);
                depth_per_expoly.insert({&*new_iter, depth_iter->second + 1});
            }
        }
        depth_per_expoly.erase(depth_iter);
        expoly_list.erase(first_iter);
    }

    extrusion_entities_append_loops(loops_entities, std::move(loops), role, float(flow.mm3_per_mm()), float(flow.width()),
                                    float(flow.height()));
}

static void make_perimeter_and_inner_brim(
    ExtrusionEntitiesPtr& dst, const ExPolygon& support_area, size_t wall_count, const Flow& flow, ExtrusionRole role)
{
    if (is_tiny_tree_support_fragment(support_area, flow))
        return;

    Polygons   loops;
    ExPolygons support_area_new = offset_ex(support_area, -0.5f * float(flow.scaled_spacing()), jtSquare);
    filter_tiny_tree_support_fragments(support_area_new, flow);
    _make_loops(dst, support_area_new, role, wall_count, flow);
}

// Capture provenance where generation still knows the island and whether a
// same-layer wall was actually emitted. Entity identity survives later sorting.
struct TreeReceiverGenerationContext {
    TreeSupportReceiverMetadata* metadata = nullptr;
    std::size_t region_index = std::numeric_limits<std::size_t>::max();
    double reference_spacing = 0.;
    InfillPattern fill_pattern = ipCount;
    int node_type = -1;
    bool independent_infill_allowed = false;
    bool shell_protocol_allowed = false;
    TreeReceiverRejection generation_rejections = TreeReceiverRejection::UnknownDependency;
    bool complete_region_mapping = false;
};

static void record_tree_receiver_entities(const TreeReceiverGenerationContext& context,
                                         const ExtrusionEntitiesPtr& entities, std::size_t first,
                                         SupportFlushPathSource source,
                                         TreeReceiverDependency dependency = TreeReceiverDependency::Unknown,
                                         bool detachable = false)
{
    if (context.metadata == nullptr)
        return;
    for (std::size_t index = first; index < entities.size(); ++index) {
        const ExtrusionEntity* entity = entities[index];
        TreeReceiverGeneratedEntity record;
        record.entity = entity;
        record.source = source;
        record.region_index = context.region_index;
        record.reference_spacing = context.reference_spacing;
        record.fill_pattern = context.fill_pattern;
        record.node_type = context.node_type;
        record.dependency = dependency;
        record.detachable = detachable;
        record.generation_rejections = context.generation_rejections;
        record.complete_region_mapping = context.complete_region_mapping;
        context.metadata->generated_entities.push_back(record);
        if (context.region_index < context.metadata->regions.size() && entity != nullptr &&
            std::isfinite(entity->total_volume()) && entity->total_volume() > 0.)
            context.metadata->regions[context.region_index].has_generated_structure = true;
    }
}

// Share the first-wall centerlines between transition support planning and output.
static ExPolygons tree_support_first_wall_areas(const ExPolygon& support_area, const Flow& flow)
{
    ExPolygons wall_areas = offset_ex(support_area, -0.5f * float(flow.scaled_spacing()), jtSquare);
    filter_tiny_tree_support_fragments(wall_areas, flow);
    return wall_areas;
}

static void make_perimeter_and_infill(ExtrusionEntitiesPtr& dst,
                                      const ExPolygon&      support_area,
                                      size_t                wall_count,
                                      const Flow&           flow,
                                      ExtrusionRole         role,
                                      Fill*                 filler_support,
                                      double                support_density,
                                      bool                  infill_first = true,
                                      const TreeReceiverGenerationContext* receiver_context = nullptr)
{
    if (is_tiny_tree_support_fragment(support_area, flow))
        return;

    ExPolygons support_area_new = tree_support_first_wall_areas(support_area, flow);

    // draw infill
    FillParams fill_params;
    if (receiver_context && receiver_context->fill_pattern == ipCross)
        fill_params.flow = flow;
    fill_params.density                 = support_density;
    fill_params.dont_adjust             = true;
    ExPolygons to_infill = wall_count == 0 ?
                                ExPolygons{support_area} :
                                offset_ex(support_area, -float(wall_count) * float(flow.scaled_spacing()), jtSquare);
    filter_tiny_tree_support_fragments(to_infill, flow);
    const std::size_t first_infill = dst.size();
    const std::size_t first_record = receiver_context != nullptr && receiver_context->metadata != nullptr ?
        receiver_context->metadata->generated_entities.size() : 0;
    bool infill_generation_complete = true;
    std::vector<BoundingBox> fill_boxes = fill_expolygons_generate_paths(dst, to_infill, filler_support, fill_params, role, flow,
                                                                     &infill_generation_complete);
    if (receiver_context != nullptr && receiver_context->metadata != nullptr &&
        receiver_context->region_index < receiver_context->metadata->regions.size()) {
        auto& region = receiver_context->metadata->regions[receiver_context->region_index];
        region.native_infill_generation_complete = infill_generation_complete;
    }
    if (receiver_context != nullptr)
        record_tree_receiver_entities(*receiver_context, dst, first_infill, SupportFlushPathSource::TreeBodyInfill);

    // allow wall_count to be zero, which means only draw infill
    if (wall_count == 0) {
        for (auto fill_bbox : fill_boxes) {
            // extend bounding box on x-axis
            if (cos(filler_support->angle) >= sin(filler_support->angle)) {
                fill_bbox.min[0] -= scale_(10);
                fill_bbox.max[0] += scale_(10);
            } else {
                fill_bbox.min[1] -= scale_(10);
                fill_bbox.max[1] += scale_(10);
            }
            support_area_new = diff_ex(support_area_new, offset_ex(to_expolygons({fill_bbox.polygon()}), 0.5 * flow.scaled_width()));
        }
        // filter out small areas
        for (auto it = support_area_new.begin(); it != support_area_new.end();) {
            if (offset_ex(*it, -flow.scaled_width()).empty())
                it = support_area_new.erase(it);
            else
                it++;
        }
        filter_tiny_tree_support_fragments(support_area_new, flow);
    }

    { // draw loops
        ExtrusionEntitiesPtr loops_entities;
        _make_loops(loops_entities, support_area_new, role, wall_count, flow);

        if (receiver_context != nullptr && receiver_context->metadata != nullptr) {
            // Preserve the existing no-wall Hybrid protocol. V1-B separately
            // permits a detachable pure interior with an EXPLICIT obligation
            // to complete every normal shell generated by this exact island.
            // Native infill_first and the later nearest-neighbor reorder do
            // not establish physical independence or an execution receipt.
            const bool independent = receiver_context->independent_infill_allowed &&
                wall_count == 0 && loops_entities.empty();
            for (std::size_t index = first_record; index < receiver_context->metadata->generated_entities.size(); ++index) {
                auto& record = receiver_context->metadata->generated_entities[index];
                record.dependency = independent ? TreeReceiverDependency::None : TreeReceiverDependency::SameLayerPredecessor;
                record.detachable = independent ||
                    (receiver_context->shell_protocol_allowed && !loops_entities.empty());
                // Preserve concrete producer facts; do not diagnose every
                // non-detachable group as cooling or as a missing wall.
                // Slim has a known same-island dependency on the shells below.
                // It is not detachable by the interior-only protocol, but the
                // sealed whole-native program contains those exact shells.
                // Its eligibility must not depend on a coincidental cooling flag.
                const bool complete_slim_shells = receiver_context->metadata->resolved_style == smsTreeSlim &&
                    !loops_entities.empty();
                if (!record.detachable && !complete_slim_shells &&
                    record.generation_rejections == TreeReceiverRejection::None)
                    record.generation_rejections |= TreeReceiverRejection::UnknownDependency;
            }
            record_tree_receiver_entities(*receiver_context, loops_entities, 0, SupportFlushPathSource::TreeBranchShell);
        }

        if (infill_first)
            dst.insert(dst.end(), loops_entities.begin(), loops_entities.end());
        else { // loops first
            loops_entities.insert(loops_entities.end(), dst.begin(), dst.end());
            dst = std::move(loops_entities);
        }
    }
    // Paths and loops share this vector with collections. An unchecked downcast
    // reads unrelated fields as a vector; inspect the actual dynamic type.
    dst.erase(std::remove_if(dst.begin(), dst.end(), [](ExtrusionEntity* entity) {
        bool empty = entity == nullptr;
        if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(entity)) empty = collection->empty();
        else if (const auto* path = dynamic_cast<const ExtrusionPath*>(entity)) empty = path->empty();
        else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(entity)) empty = multi->paths.empty();
        else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity)) empty = loop->paths.empty();
        if (empty) delete entity;
        return empty;
    }),
              dst.end());
    if (infill_first) {
        // sort regions to reduce travel
        Points ordering_points;
        for (const auto& area : dst)
            ordering_points.push_back(area->first_point());
        std::vector<Points::size_type> order = chain_points(ordering_points);
        ExtrusionEntitiesPtr           new_dst;
        new_dst.reserve(ordering_points.size());
        for (size_t i : order)
            new_dst.emplace_back(dst[i]);
        dst = new_dst;
    }
}

static Polylines make_transition_infill_paths(const ExPolygon& support_area,
                                              const Flow&      flow,
                                              Fill*            filler_support,
                                              double           support_density)
{
    FillParams fill_params;
    fill_params.density     = support_density;
    fill_params.dont_adjust = true;

    Polylines  out;
    ExPolygons to_infill = offset_ex(support_area, -float(flow.scaled_spacing()), jtSquare);
    filter_tiny_tree_support_fragments(to_infill, flow);
    for (ExPolygon& expoly : to_infill) {
        Surface   surface(stInternal, std::move(expoly));
        Polylines polylines;
        try {
            polylines = filler_support->fill_surface(&surface, fill_params);
        } catch (InfillFailedException&) {}
        append(out, std::move(polylines));
    }
    return out;
}

static bool should_check_roof_transition_area(const ExPolygon& poly, coord_t line_width)
{
    if (line_width <= 0 || !poly.holes.empty())
        return false;

    const BoundingBox poly_bbox = get_extents(poly);
    const Point       poly_size = poly_bbox.size();
    const coord_t     long_span = std::max(poly_size.x(), poly_size.y());
    const coord_t     short_span = std::min(poly_size.x(), poly_size.y());
    if (short_span <= 0)
        return false;

    const coord_t max_small_transition_span = 40 * line_width;
    if (long_span > max_small_transition_span)
        return false;

    const double max_slender_span   = 12.0 * double(line_width);
    const double min_slender_aspect = 4.0;
    if (double(long_span) > max_slender_span && double(long_span) / double(short_span) >= min_slender_aspect)
        return false;

    const double poly_area = std::abs(area(poly));
    const double bbox_area = double(poly_size.x()) * double(poly_size.y());
    if (bbox_area <= 0. || poly_area / bbox_area < 0.35)
        return false;

    const double perimeter = poly.contour.length();
    if (perimeter <= 0.)
        return false;

    const double compactness = 4. * M_PI * poly_area / sqr(perimeter);
    return compactness >= 0.12;
}

static void filter_short_support_contours(Polylines& polylines, double min_length)
{
    polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                                   [min_length](const Polyline& pl) { return pl.size() < 2 || pl.length() < min_length; }),
                    polylines.end());
}

static void remove_overlapping_support_contours(Polylines& polylines, coord_t overlap_distance)
{
    if (polylines.size() < 2 || overlap_distance <= 0)
        return;

    std::sort(polylines.begin(), polylines.end(),
              [](const Polyline& a, const Polyline& b) { return a.length() > b.length(); });

    Polylines kept;
    for (Polyline& polyline : polylines) {
        if (polyline.points.size() < 2)
            continue;

        Polylines remaining{std::move(polyline)};
        if (!kept.empty())
            remaining = diff_pl(remaining, offset(kept, overlap_distance, ClipperLib::jtRound, scaled<float>(0.01)));
        append(kept, std::move(remaining));
    }
    polylines = std::move(kept);
}

static void filter_short_free_support_contours(Polylines& polylines, double max_free_length, double attach_distance)
{
    if (polylines.empty() || max_free_length <= 0. || attach_distance <= 0.)
        return;

    struct EndpointRef {
        size_t polyline_idx {0};
        bool   front {false};
        Point  point;
    };

    std::vector<EndpointRef> endpoints;
    endpoints.reserve(2 * polylines.size());
    for (size_t polyline_idx = 0; polyline_idx < polylines.size(); ++polyline_idx) {
        const Polyline& pl = polylines[polyline_idx];
        if (pl.points.empty())
            continue;
        endpoints.push_back({polyline_idx, true,  pl.points.front()});
        endpoints.push_back({polyline_idx, false, pl.points.back()});
    }

    auto endpoint_is_connected = [&endpoints, attach_distance2 = sqr(attach_distance)](
                                     size_t polyline_idx, bool front, const Point& point) {
        for (const EndpointRef& endpoint : endpoints) {
            if (endpoint.polyline_idx == polyline_idx && endpoint.front == front)
                continue;
            if ((endpoint.point - point).cast<double>().squaredNorm() <= attach_distance2)
                return true;
        }
        return false;
    };

    size_t polyline_idx = 0;
    polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                                   [&](const Polyline& pl) {
                                       const size_t current_idx = polyline_idx++;
                                       if (pl.size() < 2)
                                           return true;

                                       const double length = pl.length();
                                       if (length > max_free_length)
                                           return false;

                                       const bool front_connected = endpoint_is_connected(current_idx, true, pl.points.front());
                                       const bool back_connected  = endpoint_is_connected(current_idx, false, pl.points.back());
                                       return front_connected != back_connected;
                                   }),
                    polylines.end());
}

static void filter_bridgeable_unsupported_support_contours(Polylines& polylines, const Polylines& source_contours,
                                                           double max_bridge_length, double merge_supported_gap)
{
    if (max_bridge_length <= 0. || polylines.empty() || source_contours.empty())
        return;

    struct Projection {
        size_t contour_idx {0};
        double distance {0.};
        double dist2 {std::numeric_limits<double>::max()};
        bool   valid {false};
    };
    struct UnsupportedInterval {
        size_t patch_idx {0};
        double begin {0.};
        double end {0.};
    };
    struct MergedUnsupportedInterval {
        size_t begin_idx {0};
        size_t end_idx {0};
        double begin {0.};
        double end {0.};
    };

    auto project_point = [](const Point& point, const Polyline& contour) {
        Projection best;
        if (contour.points.size() < 2)
            return best;

        double prefix = 0.;
        for (size_t i = 1; i < contour.points.size(); ++i) {
            const Vec2d a = contour.points[i - 1].cast<double>();
            const Vec2d b = contour.points[i].cast<double>();
            const Vec2d ab = b - a;
            const double len2 = ab.squaredNorm();
            if (len2 <= 1e-12)
                continue;

            const Vec2d ap = point.cast<double>() - a;
            const double t = std::clamp(ap.dot(ab) / len2, 0., 1.);
            const Vec2d projected = a + t * ab;
            const double dist2 = (point.cast<double>() - projected).squaredNorm();
            if (dist2 < best.dist2) {
                best.distance = prefix + std::sqrt(len2) * t;
                best.dist2    = dist2;
                best.valid    = true;
            }
            prefix += std::sqrt(len2);
        }
        return best;
    };

    auto project_to_source_contours = [&source_contours, &project_point](const Point& point) {
        Projection best;
        for (size_t contour_idx = 0; contour_idx < source_contours.size(); ++contour_idx) {
            Projection projected = project_point(point, source_contours[contour_idx]);
            if (projected.valid && projected.dist2 < best.dist2) {
                projected.contour_idx = contour_idx;
                best = projected;
            }
        }
        return best;
    };

    auto point_at_distance = [](const Polyline& contour, double distance) {
        if (contour.points.empty())
            return Point(0, 0);
        if (distance <= 0.)
            return contour.points.front();

        double prefix = 0.;
        for (size_t i = 1; i < contour.points.size(); ++i) {
            const Vec2d a = contour.points[i - 1].cast<double>();
            const Vec2d b = contour.points[i].cast<double>();
            const Vec2d ab = b - a;
            const double len = ab.norm();
            if (len <= 1e-6)
                continue;

            if (distance <= prefix + len) {
                const double t = std::clamp((distance - prefix) / len, 0., 1.);
                const Vec2d p = a + t * ab;
                return Point(coord_t(std::llround(p.x())), coord_t(std::llround(p.y())));
            }
            prefix += len;
        }
        return contour.points.back();
    };

    auto copy_contour_interval = [&point_at_distance](const Polyline& contour, double begin, double end) {
        Polyline copied;
        const double contour_length = contour.length();
        if (contour.points.size() < 2 || contour_length <= 1e-6 || end <= begin)
            return copied;

        auto add_point = [&copied](const Point& point) {
            if (copied.points.empty() || copied.points.back() != point)
                copied.points.emplace_back(point);
        };

        auto append_range = [&](double range_begin, double range_end) {
            range_begin = std::clamp(range_begin, 0., contour_length);
            range_end   = std::clamp(range_end,   0., contour_length);
            if (range_end <= range_begin)
                return;

            add_point(point_at_distance(contour, range_begin));

            double prefix = 0.;
            for (size_t i = 1; i < contour.points.size(); ++i) {
                const double segment_length = (contour.points[i] - contour.points[i - 1]).cast<double>().norm();
                if (segment_length <= 1e-6)
                    continue;

                const double segment_begin = prefix;
                const double segment_end   = prefix + segment_length;
                if (segment_end <= range_begin) {
                    prefix = segment_end;
                    continue;
                }
                if (segment_begin >= range_end)
                    break;

                if (segment_begin > range_begin && segment_begin < range_end)
                    add_point(contour.points[i - 1]);
                prefix = segment_end;
            }

            add_point(point_at_distance(contour, range_end));
        };

        append_range(begin, std::min(end, contour_length));
        if (end > contour_length)
            append_range(0., end - contour_length);
        return copied;
    };

    std::vector<std::vector<UnsupportedInterval>> intervals_by_contour(source_contours.size());
    Polylines copied_unsupported_contours;

    for (size_t patch_idx = 0; patch_idx < polylines.size(); ++patch_idx) {
        const Polyline& patch = polylines[patch_idx];
        if (patch.points.size() < 2)
            continue;

        bool any_projected_segment = false;
        for (size_t point_idx = 1; point_idx < patch.points.size(); ++point_idx) {
            if (patch.points[point_idx - 1] == patch.points[point_idx])
                continue;

            const Projection first = project_to_source_contours(patch.points[point_idx - 1]);
            const Projection last  = project_to_source_contours(patch.points[point_idx]);
            if (!first.valid || !last.valid || first.contour_idx != last.contour_idx) {
                Polyline fallback;
                fallback.points.emplace_back(patch.points[point_idx - 1]);
                fallback.points.emplace_back(patch.points[point_idx]);
                copied_unsupported_contours.emplace_back(std::move(fallback));
                continue;
            }

            const double begin = std::min(first.distance, last.distance);
            const double end   = std::max(first.distance, last.distance);
            if (end - begin <= 1e-6)
                continue;

            intervals_by_contour[first.contour_idx].push_back({patch_idx, begin, end});
            any_projected_segment = true;
        }

        if (!any_projected_segment && patch.length() > max_bridge_length)
            copied_unsupported_contours.emplace_back(patch);
    }

    for (size_t contour_idx = 0; contour_idx < intervals_by_contour.size(); ++contour_idx) {
        std::vector<UnsupportedInterval>& intervals = intervals_by_contour[contour_idx];
        if (intervals.empty())
            continue;

        std::sort(intervals.begin(), intervals.end(),
                  [](const UnsupportedInterval& a, const UnsupportedInterval& b) { return a.begin < b.begin; });

        std::vector<MergedUnsupportedInterval> merged_intervals;
        size_t merged_begin_idx = 0;
        double merged_begin = intervals.front().begin;
        double merged_end   = intervals.front().end;
        auto flush_merged_interval = [&](size_t end_idx) {
            merged_intervals.push_back({merged_begin_idx, end_idx, merged_begin, merged_end});
        };

        for (size_t i = 1; i < intervals.size(); ++i) {
            if (intervals[i].begin - merged_end <= merge_supported_gap) {
                merged_end = std::max(merged_end, intervals[i].end);
                continue;
            }

            flush_merged_interval(i);
            merged_begin_idx = i;
            merged_begin     = intervals[i].begin;
            merged_end       = intervals[i].end;
        }
        flush_merged_interval(intervals.size());

        const Polyline& source_contour = source_contours[contour_idx];
        const double source_length = source_contour.length();
        const bool closed_contour = source_contour.points.size() > 2 && source_contour.points.front() == source_contour.points.back();

        if (closed_contour && merged_intervals.size() > 1) {
            const double wrap_gap = source_length - merged_intervals.back().end + merged_intervals.front().begin;
            if (wrap_gap <= merge_supported_gap) {
                MergedUnsupportedInterval wrapped = merged_intervals.back();
                wrapped.end_idx = merged_intervals.front().end_idx;
                wrapped.end     = merged_intervals.front().end + source_length;
                merged_intervals.back() = wrapped;
                merged_intervals.erase(merged_intervals.begin());
            }
        }

        for (size_t merged_idx = 0; merged_idx < merged_intervals.size(); ++merged_idx) {
            const MergedUnsupportedInterval& merged = merged_intervals[merged_idx];
            const double unsupported_length = merged.end - merged.begin;
            const bool covers_whole_contour = source_length <= 1e-6 ||
                unsupported_length >= source_length - merge_supported_gap;

            double prev_supported_gap = 0.;
            double next_supported_gap = 0.;
            if (!covers_whole_contour) {
                if (closed_contour) {
                    const MergedUnsupportedInterval& prev = merged_intervals[(merged_idx + merged_intervals.size() - 1) % merged_intervals.size()];
                    const MergedUnsupportedInterval& next = merged_intervals[(merged_idx + 1) % merged_intervals.size()];
                    prev_supported_gap = merged.begin - prev.end;
                    if (prev_supported_gap < 0.)
                        prev_supported_gap += source_length;
                    next_supported_gap = next.begin - merged.end;
                    if (next_supported_gap < 0.)
                        next_supported_gap += source_length;
                } else {
                    prev_supported_gap = merged.begin;
                    next_supported_gap = source_length - merged.end;
                }
            }

            const bool has_reliable_anchor = !covers_whole_contour &&
                (prev_supported_gap > merge_supported_gap || next_supported_gap > merge_supported_gap);
            if (!has_reliable_anchor || unsupported_length > max_bridge_length) {
                Polyline copied = copy_contour_interval(source_contour, merged.begin, merged.end);
                if (copied.points.size() >= 2)
                    copied_unsupported_contours.emplace_back(std::move(copied));
            }
        }
    }

    polylines = std::move(copied_unsupported_contours);
}

static Polylines simplify_roof_1st_support_paths(Polylines patch_paths, const Polylines& upper_contours,
                                                 double min_patch_length, double max_bridge_length,
                                                 double merge_supported_gap, coord_t overlap_merge_distance)
{
    filter_bridgeable_unsupported_support_contours(patch_paths, upper_contours, max_bridge_length, merge_supported_gap);
    remove_overlapping_support_contours(patch_paths, overlap_merge_distance);

    filter_short_support_contours(patch_paths, min_patch_length);
    if (patch_paths.empty())
        return patch_paths;

    remove_overlapping_support_contours(patch_paths, overlap_merge_distance);
    filter_short_support_contours(patch_paths, min_patch_length);
    return patch_paths;
}

static Polylines extract_roof_1st_support_demand_paths(Polylines printed_patch_paths,
                                                       double max_nonpropagating_free_length,
                                                       coord_t line_width)
{
    filter_short_free_support_contours(printed_patch_paths, max_nonpropagating_free_length, double(line_width));
    return printed_patch_paths;
}

struct Roof1stSupportPatchPaths {
    Polylines printed_paths;
    Polylines paths_to_support;
};

static Roof1stSupportPatchPaths roof_1st_support_patch_paths(const Polygons& layer_supported,
                                                             const Polygons& legal_region,
                                                             const Polylines& upper_contours,
                                                             coord_t line_width,
                                                             double max_bridge_length)
{
    if (upper_contours.empty() || line_width <= 0)
        return {};

    const double  min_patch_length = 2.0 * double(line_width);
    const double  max_nonpropagating_free_length = std::max(3.0 * double(line_width), 0.4 * max_bridge_length);
    const double  merge_supported_gap = double(line_width);
    const coord_t demand_region_radius = line_width / 2;
    const coord_t overlap_merge_distance = line_width / 4;

    const Polygons upper_demand_region = offset(upper_contours, demand_region_radius, ClipperLib::jtRound, scaled<float>(0.01));
    Polygons unsupported_region = layer_supported.empty() ? upper_demand_region : diff(upper_demand_region, layer_supported);
    if (!legal_region.empty())
        unsupported_region = intersection(unsupported_region, legal_region);
    if (unsupported_region.empty())
        return {};

    Polylines patch_paths = intersection_pl(upper_contours, unsupported_region);
    patch_paths = simplify_roof_1st_support_paths(std::move(patch_paths), upper_contours, min_patch_length,
                                                  max_bridge_length, merge_supported_gap, overlap_merge_distance);
    if (patch_paths.empty())
        return {};

    Roof1stSupportPatchPaths out;
    out.paths_to_support = extract_roof_1st_support_demand_paths(patch_paths, max_nonpropagating_free_length, line_width);
    out.printed_paths = std::move(patch_paths);
    return out;
}

static void collect_existing_support_paths_for_transition(const ExtrusionEntity& entity, Polylines& out)
{
    if (const ExtrusionEntityCollection* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const ExtrusionEntity* child : collection->entities)
            if (child != nullptr)
                collect_existing_support_paths_for_transition(*child, out);
        return;
    }

    const ExtrusionRole role = entity.role();
    if (role != erSupportMaterial && role != erSupportMaterialInterface && role != erSupportTransition)
        return;

    entity.collect_polylines(out);
}

ExPolygon& TreeSupport::area_geometry(TreeSupportLayerAreas& layer_areas, const TreeSupportArea& area)
{
    switch (area.type) {
    case TreeSupportAreaType::Base:      return layer_areas.base_areas[area.area_index];
    case TreeSupportAreaType::Roof:      return layer_areas.roof_areas[area.area_index];
    case TreeSupportAreaType::Floor:     return layer_areas.floor_areas[area.area_index];
    case TreeSupportAreaType::RoofFirst: return layer_areas.roof_1st_layer[area.area_index];
    }
    return layer_areas.base_areas[area.area_index];
}

const ExPolygon& TreeSupport::area_geometry(const TreeSupportLayerAreas& layer_areas, const TreeSupportArea& area) const
{
    switch (area.type) {
    case TreeSupportAreaType::Base:      return layer_areas.base_areas[area.area_index];
    case TreeSupportAreaType::Roof:      return layer_areas.roof_areas[area.area_index];
    case TreeSupportAreaType::Floor:     return layer_areas.floor_areas[area.area_index];
    case TreeSupportAreaType::RoofFirst: return layer_areas.roof_1st_layer[area.area_index];
    }
    return layer_areas.base_areas[area.area_index];
}
namespace {
// One original hollow body island. TreeContour repairs, infill, interfaces and tips
// retain their native entities. Pointers stay owned by the original SupportLayer.
struct NativeBranchContour {
    const ExPolygon* section;
    double double_wall_area;
    ExtrusionEntitiesPtr native_paths;
    const SupportNode* node = nullptr;
    bool reserved = false;
    Polylines lines;
    ExPolygons footprint;
    ExPolygons rim_limit;
};

static ExPolygons branch_footprint(const ExtrusionEntitiesPtr& entities)
{
    Polygons ink;
    for (const auto* entity : entities)
        entity->polygons_covered_by_width(ink, 0.f);
    return union_ex(ink);
}

static void fold_tree_branch_contours(PrintObject& object, const SlicingParameters& slicing,
    const SupportParameters& params, const std::vector<LayerHeightData>& node_grid,
    const std::vector<std::vector<SupportNode*>>& nodes, std::vector<std::vector<NativeBranchContour>>& contours,
    const std::vector<const ExPolygons*>& roof_gaps, double minimum, double maximum, double width, double nozzle,
    double xy_gap, const std::vector<ExPolygons>& placed, const std::function<void()>& cancel)
{
    const auto& layers = object.support_layers();
    std::unordered_map<const SupportNode*, NativeBranchContour*> by_node;
    // draw_circles may remove empty support layers. Match the node grid by physical Z.
    std::map<coord_t, size_t> node_at_z;
    for (size_t i = 0; i < std::min(node_grid.size(), nodes.size()); ++i)
        if (node_grid[i].height > EPSILON)
            node_at_z.emplace(scaled<coord_t>(node_grid[i].print_z), i);
    for (size_t i = 1; i < contours.size(); ++i) {
        if (cancel) cancel();
        const auto it = node_at_z.find(scaled<coord_t>(layers[i]->print_z));
        if (it == node_at_z.end()) continue;
        if (contours[i].empty()) continue;
        auto sorted_nodes = nodes[it->second];
        std::sort(sorted_nodes.begin(), sorted_nodes.end(), [](const SupportNode* a, const SupportNode* b) {
            return a->position.x() < b->position.x();
        });
        for (NativeBranchContour& site : contours[i]) {
            const BoundingBox bounds = get_extents(*site.section);
            auto near = std::lower_bound(sorted_nodes.begin(), sorted_nodes.end(), bounds.min.x(),
                [](const SupportNode* node, coord_t x) { return node->position.x() < x; });
            for (; near != sorted_nodes.end() && (*near)->position.x() <= bounds.max.x(); ++near) {
                const SupportNode* node = *near;
                if (!bounds.contains(node->position) || !site.section->contains(node->position)) continue;
                if (site.node || !node->is_foldable_base()) {
                    site.node = nullptr;
                    break;
                }
                site.node = node;
            }
            if (!site.node) continue;
            by_node.emplace(site.node, &site);
            for (const auto* e : site.native_paths) e->collect_polylines(site.lines);
            site.footprint = branch_footprint(site.native_paths);
            site.rim_limit = offset_ex(*site.section, scale_(width * .25));
        }
    }

    // Keep the nominal layer on either side of every accepted band as a real
    // bearing surface. Look up branch continuation, never a nearest XY centre.
    auto adjacent = [&](NativeBranchContour& site, bool above) -> NativeBranchContour* {
        auto it = by_node.find(above ? site.node->parent : site.node->child);
        if (it == by_node.end()) return nullptr;
        const bool continuous = above ? it->first->continues_branch_above(*site.node) :
                                        site.node->continues_branch_above(*it->first);
        return continuous ? it->second : nullptr;
    };

    struct Occupant { ExtrusionEntity* entity; BoundingBox bounds; };
    std::vector<std::vector<Occupant>> occupants(layers.size());
    // Thin-interface and repair widths may differ from the tree body. Keep an
    // accurate broad-phase box for each actual bead, with its actual width.
    if (!by_node.empty()) {
        for (size_t i = 0; i < layers.size(); ++i) {
            if (cancel) cancel();
            for (auto* entity : layers[i]->support_fills.entities)
                occupants[i].push_back({entity, get_extents(entity->polygons_covered_by_width())});
        }
    }
    const auto& model_layers = object.layers();
    size_t folded = 0, consumed = 0, isolated = 0, undersize = 0, no_top = 0, bearing = 0, envelope = 0, near_model = 0, near_paths = 0;
    // Keep all nominal entities alive while testing candidates against repairs
    // and neighbours. Commit disjoint accepted changes after planning finishes.
    std::vector<std::unordered_set<const ExtrusionEntity*>> remove(layers.size());
    std::vector<std::vector<ExtrusionEntityCollection>> replacements(layers.size());
    double old_upper_free_mm = 0., new_upper_free_mm = 0.;
    for (size_t bottom = 1; bottom + 2 < layers.size(); ++bottom) {
        if (cancel) cancel();
        for (NativeBranchContour& first : contours[bottom]) {
            if (!first.node || first.reserved) continue;
            NativeBranchContour* below = adjacent(first, false);
            if (!below || below->footprint.empty() || std::abs(layers[bottom - 1]->print_z - below->node->print_z) > EPSILON) {
                ++isolated;
                continue;
            }
            const double bottom_z = layers[bottom]->print_z - layers[bottom]->height;
            std::vector<NativeBranchContour*> run{&first};
            for (size_t i = bottom + 1; i + 1 < layers.size(); ++i) {
                const double h = layers[i]->print_z - bottom_z;
                if (h > maximum + EPSILON) break;
                NativeBranchContour* next = adjacent(*run.back(), true);
                if (!next || next->reserved || std::abs(next->node->print_z - layers[i]->print_z) > EPSILON) break;
                run.push_back(next);
            }

            if (run.size() == 1) ++undersize;
            // A long sloping band may fail a bearing or clearance check while a
            // shorter band on the same branch fits. Rebuild with its actual Flow.
            while (run.size() > 1) {
                const size_t top = bottom + run.size() - 1;
                NativeBranchContour& carrier = *run.back();
                NativeBranchContour* above = adjacent(carrier, true);
                const double h = layers[top]->print_z - bottom_z;
                if (h < minimum - EPSILON) break;
                if (!above || std::abs(above->node->print_z - layers[top + 1]->print_z) > EPSILON) {
                    ++no_top;
                    run.pop_back();
                    continue;
                }
                const Polylines upper_bearing = intersection_pl(above->lines, carrier.footprint);
                const Flow thick_flow(width, h, nozzle);
                auto try_band = [&](const ExPolygon& sample, double wall_area, double seam_spacing) {
                    SupportParameters actual_params = params;
                    actual_params.tree_branch_diameter_double_wall_area_scaled = wall_area;
                    ExtrusionEntityCollection thick;
                    tree_supports_generate_paths(thick.entities, to_polygons(sample), thick_flow, actual_params, &below->footprint, seam_spacing);
                    if (thick.empty()) return false;
                    const Polylines lines = thick.as_polylines();
                    const ExPolygons ink = branch_footprint(thick.entities);
                    // The complete new extrusion must land on printed material.
                    // At the unchanged upper layer preserve every originally
                    // supported segment (native seams may already have free ends).
                    // The endpoints produced by the two integer polygon clips
                    // may differ by one grid unit per coordinate. This only
                    // discounts a total clipped length below two grid units.
                    if (lines.empty() || ink.empty() || total_length(diff_pl(lines, below->footprint)) > 2. ||
                        upper_bearing.empty() || total_length(diff_pl(upper_bearing, ink)) > 2.) { ++bearing; return false; }
                    // A representative section must retain every shell and hole.
                    // Bound its lateral contour displacement to a quarter bead.
                    // Internal anchor strokes can choose their native seam at this
                    // height: they need bearing but are not the branch envelope.
                    const double rim_tolerance = scale_(width * .25);
                    const ExPolygons rim = offset_ex(sample, rim_tolerance);
                    for (const NativeBranchContour* site : run) {
                        if (lines.size() != site->lines.size() || sample.holes.size() != site->section->holes.size() ||
                            !diff_ex(*site->section, rim).empty() ||
                            !diff_ex(sample, site->rim_limit).empty()) {
                            ++envelope;
                            return false;
                        }
                    }

                    const ExPolygons clearance = offset_ex(ink, scale_(std::max(0., xy_gap)));
                    auto obj = std::lower_bound(model_layers.begin(), model_layers.end(), bottom_z - slicing.gap_object_support + EPSILON,
                        [](const Layer* layer, double z) { return layer->print_z < z; });
                    for (; obj != model_layers.end() && (*obj)->bottom_z() < layers[top]->print_z + slicing.gap_support_object - EPSILON; ++obj)
                        if (overlaps(clearance, (*obj)->lslices) ||
                            (!placed.empty() && overlaps(clearance, placed[obj - model_layers.begin()]))) {
                            ++near_model;
                            return false;
                        }

                    // Native strong-tree and roof repairs have been generated.
                    // A different island/repair within one bead of the band
                    // keeps both on their fine grid. This margin also covers
                    // the bounded contour shift of a subsequently folded peer.
                    const ExPolygons guard = offset_ex(ink, scale_(width));
                    const BoundingBox bounds = get_extents(guard);
                    for (size_t i = bottom; i <= top; ++i) {
                        const auto& own = run[i - bottom]->native_paths;
                        if (overlaps(guard, *roof_gaps[i])) { ++near_paths; return false; }
                        for (const Occupant& other : occupants[i]) {
                            if (!bounds.overlap(other.bounds) || std::find(own.begin(), own.end(), other.entity) != own.end()) continue;
                            if (overlaps(guard, union_ex(other.entity->polygons_covered_by_width()))) { ++near_paths; return false; }
                        }
                    }

                    old_upper_free_mm += unscale_(total_length(diff_pl(above->lines, carrier.footprint)));
                    new_upper_free_mm += unscale_(total_length(diff_pl(above->lines, ink)));
                    below->reserved = above->reserved = true;
                    for (size_t i = bottom; i <= top; ++i) {
                        auto& site = *run[i - bottom];
                        site.reserved = true;
                        remove[i].insert(site.native_paths.begin(), site.native_paths.end());
                    }
                    replacements[top].push_back(std::move(thick));
                    ++folded;
                    consumed += top - bottom;
                    return true;
                };
                // Each branch can use its own representative section. A sloping
                // stem may need the centre of the band, rather than its upper
                // rim, for both its upper and lower beads to remain supported.
                bool fitted = false;
                const Point lower_centre = first.section->contour.centroid();
                const Point centre = lower_centre + Point((carrier.section->contour.centroid() - lower_centre) / 2);
                const double mean_radius = .5 * (std::sqrt(first.section->area() / M_PI) + std::sqrt(carrier.section->area() / M_PI));
                for (auto it = run.rbegin(); it != run.rend(); ++it) {
                    const auto& sample = **it;
                    const double original_spacing = Flow(width, sample.node->height, nozzle).scaled_spacing();
                    auto fits = [&](const ExPolygon& section) {
                        return try_band(section, sample.double_wall_area, original_spacing) ||
                            (original_spacing != thick_flow.scaled_spacing() &&
                             try_band(section, sample.double_wall_area, thick_flow.scaled_spacing()));
                    };
                    if (fits(*sample.section)) { fitted = true; break; }
                    const Point shift = centre - sample.section->contour.centroid();
                    if (shift.cast<double>().norm() > SCALED_EPSILON) {
                        ExPolygon centred = *sample.section;
                        centred.translate(shift);
                        if (fits(centred)) { fitted = true; break; }
                    }
                    const double radius = std::sqrt(sample.section->area() / M_PI);
                    if (std::abs(mean_radius - radius) > SCALED_EPSILON) {
                        ExPolygons middle = offset_ex(*sample.section, mean_radius - radius);
                        if (middle.size() == 1) {
                            middle.front().translate(centre - middle.front().contour.centroid());
                            if (fits(middle.front())) { fitted = true; break; }
                        }
                    }
                }
                if (fitted) break;
                run.pop_back();
            }
        }
    }
    for (size_t i = 0; i < layers.size(); ++i) {
        if (remove[i].empty()) continue;
        auto& paths = layers[i]->support_fills.entities;
        paths.erase(std::remove_if(paths.begin(), paths.end(), [&](ExtrusionEntity* entity) {
            if (!remove[i].count(entity)) return false;
            delete entity;
            return true;
        }), paths.end());
        for (auto& replacement : replacements[i]) {
            paths.insert(paths.end(), replacement.entities.begin(), replacement.entities.end());
            replacement.entities.clear();
        }
        chain_and_reorder_extrusion_entities(paths);
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 tree support] stage=branch_folding eligible_contours=" << by_node.size()
        << " folded_spans=" << folded << " removed_contour_layers=" << consumed
        << " disconnected=" << isolated << " no_span=" << undersize << " no_upper=" << no_top
        << " bearing=" << bearing << " envelope=" << envelope << " model=" << near_model << " adjacent_paths=" << near_paths
        << " original_upper_free_mm=" << old_upper_free_mm << " final_upper_free_mm=" << new_upper_free_mm;
}

// A tall opening on the same layer must not suppress cross infill in a
// separate shallow opening. Merged regions carrying a tall roof stay normal.
class HybridCrossRegions
{
public:
    HybridCrossRegions(const SupportMaterialStyle style, double limit, double print_z)
        : m_remaining(style == smsTreeHybrid ? limit - print_z : 0.) {}

    void add(const ExPolygons& polygons, double distance_to_top)
    {
        if (m_remaining > 0.)
            append(distance_to_top <= m_remaining + EPSILON ? m_low : m_tall, polygons);
    }

    bool covers(const ExPolygon& region) const
    {
        return !m_low.empty() && overlaps(m_low, region) &&
               (m_tall.empty() || !overlaps(m_tall, region));
    }

private:
    double     m_remaining;
    ExPolygons m_low;
    ExPolygons m_tall;
};

static std::shared_ptr<FillCross> make_hybrid_cross_fill(const PrintObject& object, double z,
                                                        double spacing, const Flow& flow)
{
    auto fill = std::make_shared<FillCross>();
    BoundingBox box = object.bounding_box();
    fill->z = z;
    // FillCross expects micrometres for the line pitch and width.
    fill->set_cross_fill_provider(box, object.center_offset(), ipCross,
                                  float(1000. * std::max<double>(spacing, flow.width())),
                                  float(1000. * flow.width()));
    return fill;
}
} // namespace

// The footprint is expanded at the bed before this pass. Lift only a continuous
// base stack covered by that footprint. Contacts, gaps and the object grid stay put.
static bool bed_base_only(const TreeSupportLayerAreas& layer)
{
    return !layer.areas.empty() && !layer.base_areas.empty() && layer.roof_areas.empty() &&
           layer.roof_1st_layer.empty() && layer.floor_areas.empty() && layer.roof_gap_areas.empty() &&
           std::all_of(layer.areas.begin(), layer.areas.end(), [](const TreeSupportArea& area) {
               return area.type == TreeSupportAreaType::Base;
           });
}

void TreeSupportAreas::fold_thin_bed_base(const PrintObject& object, double diameter, double top_gap,
                                           const std::vector<ExPolygons>& placed)
{
    if (layers.size() < 2 || !bed_base_only(layers.front()))
        return;
    const auto& first = layers.front();
    const double minimum = multi_nozzle_min_layer_height(diameter, 0.);
    if (std::abs(first.print_z - first.height) > EPSILON || first.height >= minimum - EPSILON)
        return;

    const auto& config = object.print()->full_print_config();
    const double initial = object.print()->config().initial_layer_print_height.value;
    const double target = (initial > 0. ? initial : object.config().layer_height.value) *
                          diameter / primary_nozzle_diameter(config);
    const double maximum = std::min(multi_nozzle_max_layer_height(diameter, 0.),
                                    double(support_material_1st_layer_flow(&object, float(first.height)).width()));
    // Test each additional grid interval against the settled model, including
    // the air gap above the new top. A lower legal top can still be used.
    size_t carrier = 0;
    size_t model_layer = 0;
    const double bed_gap = object.config().support_object_first_layer_gap.value;
    const ExPolygons clearance = bed_gap > EPSILON ?
        offset_ex(first.base_areas, float(scale_(bed_gap - EPSILON))) : first.base_areas;
    for (size_t i = 1; i < layers.size(); ++i) {
        const auto& layer = layers[i];
        if (layer.print_z > maximum + EPSILON || !bed_base_only(layer) ||
            std::abs(layer.print_z - layer.height - layers[i - 1].print_z) > EPSILON ||
            !diff_ex(layer.base_areas, first.base_areas).empty())
            break;
        bool blocked = false;
        for (; model_layer < object.layer_count(); ++model_layer) {
            const auto* model = object.get_layer(model_layer);
            if (model->bottom_z() >= layer.print_z + top_gap - EPSILON)
                break;
            if (model->print_z > first.print_z + EPSILON &&
                (!intersection_ex(clearance, model->lslices).empty() ||
                 (!placed.empty() && overlaps(clearance, placed[model_layer])))) {
                blocked = true;
                break;
            }
        }
        if (blocked) break;
        if (layer.print_z < minimum - EPSILON) continue;
        carrier = i;
        if (layer.print_z >= target - EPSILON) break;
    }
    if (!carrier) return;

    // Keep storage layers and node indices aligned for the later branch pass.
    // Only the carrier emits the original flange, at its full physical height.
    auto& bed = layers[carrier];
    bed.base_areas = std::move(layers.front().base_areas);
    bed.areas = std::move(layers.front().areas);
    bed.support_islands = std::move(layers.front().support_islands);
    bed.has_output_slices = layers.front().has_output_slices;
    bed.carries_bed_base = true;
    BOOST_LOG_TRIVIAL(info) << "[K3 tree support] stage=bed_fold diameter=" << diameter
                            << " target=" << target << " height=" << bed.print_z << " layers=" << carrier + 1;
    for (size_t i = 0; i < carrier; ++i) {
        layers[i].areas.clear();
        layers[i].base_areas.clear();
        layers[i].support_islands.clear();
    }
}

void TreeSupport::generate_toolpaths()
{

    const PrintObjectConfig& object_config           = m_object->config();
    coordf_t                 support_extrusion_width = m_support_params.support_extrusion_width;
    coordf_t                 nozzle_diameter         = m_resolved_support_flow ?
        m_support_params.support_material_flow.nozzle_diameter() :
        m_object->print()->support_nozzle_diameter_for_runtime(
            static_cast<unsigned int>(object_config.support_filament.value),
            m_object->object_extruders());
    coordf_t                 layer_height            = m_resolved_support_flow ? m_slicing_params.layer_height : object_config.layer_height.value;
    const int                wall_count              = object_config.tree_support_wall_count.value;
    const size_t             support_layer_count     = m_object->support_layer_count();
    assert(m_areas.layers.size() == support_layer_count);
    // Keep filtered RoofFirst paths for final emission. Geometry indices remain
    // stable when tiny entries are removed from the area list.

    const auto publish_no_retract_areas = [this]() {
        for (TreeSupportLayerAreas& layer_areas : m_areas.layers) {
            assert(layer_areas.output_layer != nullptr);
            layer_areas.output_layer->m_tree_roof_area_count = layer_areas.roof_areas.size();
            layer_areas.output_layer->m_tree_floor_area_count = layer_areas.floor_areas.size();
            layer_areas.output_layer->no_retract_areas = std::move(layer_areas.base_areas);
        }
    };
    // Preserve the native fill context (including Cross flow) even when no
    // receiver evidence is needed. Only the automatic planner can spend it.
    const bool record_receivers = !m_resolved_support_flow && m_object->print()->should_collect_support_receiver_metadata();
    for (SupportLayer* layer : m_object->support_layers()) {
        layer->tree_receiver_metadata.reset();
        if (record_receivers) {
            layer->tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
            layer->tree_receiver_metadata->resolved_style = m_support_params.support_style;
            // Copy the complete layer-wide producer fact, not an intersection
            // with this candidate's nominal island. Finalization must prove
            // the WHOLE final interior path clear of every relevant cooling
            // region, including its width and the conservative safety margin.
            layer->tree_receiver_metadata->cooling_domain = layer->tree_receiver_cooling_domain;
        }
    }
    const bool               repair_strong_tree_contours =
        m_support_params.support_style == smsTreeStrong && object_config.tree_support_organic_validate_repair.value;

    // Check if set to zero, use default if so.
    if (support_extrusion_width <= 0.0)
        support_extrusion_width = Flow::auto_extrusion_width(FlowRole::frSupportMaterial, (float) nozzle_diameter);

    // coconut: use same intensity settings as SupportMaterial.cpp
    auto     m_support_material_interface_flow = support_material_interface_flow(m_object, float(m_slicing_params.layer_height));
    coordf_t interface_spacing        = object_config.support_interface_spacing.value + m_support_material_interface_flow.spacing();
    coordf_t bottom_interface_spacing = object_config.support_bottom_interface_spacing.value + m_support_material_interface_flow.spacing();
    coordf_t interface_density        = std::min(1., m_support_material_interface_flow.spacing() / interface_spacing);
    coordf_t bottom_interface_density = std::min(1., m_support_material_interface_flow.spacing() / bottom_interface_spacing);

    const coordf_t branch_radius        = object_config.tree_support_branch_diameter.value / 2;
    const coordf_t branch_radius_scaled = scale_(branch_radius);

    std::vector<double> angles_tree{object_config.support_angle};
    if (object_config.support_base_pattern_tree == smpRectilinearGrid)
        angles_tree.push_back(object_config.support_angle + 90.f);

    std::vector<double> angles{object_config.support_angle};
    if (object_config.support_base_pattern == smpRectilinearGrid)
        angles.push_back(object_config.support_angle + 90.f);

    bool have_infill = object_config.support_base_pattern_tree != smpNone;

    if (m_object->support_layers().empty())
        return;

    BoundingBox bbox_object(Point(-scale_(1.), -scale_(1.0)), Point(scale_(1.), scale_(1.)));

    auto generate_support_ironing = [this](ExPolygons                  ironing_areas,
                                           const BoundingBox&         bounding_box,
                                           const SupportLayer&        support_layer,
                                           double                     angle,
                                           ExtrusionEntityCollection& output) {
        if (!m_support_params.ironing || ironing_areas.empty())
            return;

        std::unique_ptr<Fill> filler(Fill::new_from_type(m_support_params.ironing_pattern));
        filler->set_bounding_box(bounding_box);
        filler->layer_id        = support_layer.id();
        filler->z               = support_layer.print_z;
        filler->overlap         = 0;
        filler->angle           = angle;
        filler->spacing         = m_support_params.ironing_spacing;
        filler->link_max_length = coord_t(scale_(3. * filler->spacing));

        FillParams fill_params;
        fill_params.density     = 1.f;
        fill_params.dont_adjust = true;
        fill_expolygons_generate_paths(output.entities, ironing_areas, filler.get(), fill_params,
                                        erIroning, m_support_params.ironing_flow);
    };

    const double max_branch_height = std::min({m_branch_max_height, nozzle_diameter, support_extrusion_width});
    const bool plan_branches = m_resolved_support_flow && m_raft_layers == 0 && m_branch_min_height > 0. &&
        max_branch_height >= m_branch_min_height && m_support_params.base_fill_pattern != ipLightning;
    std::vector<std::vector<NativeBranchContour>> branch_contours(plan_branches ? support_layer_count : 0);
    auto emit_tree_contours = [&](size_t layer_id, const ExPolygon* section, const Polygons& loops, const Flow& flow,
                                  const SupportParameters& support_params) {
        auto& out = m_object->get_support_layer(layer_id)->support_fills.entities;
        const size_t start = out.size();
        tree_supports_generate_paths(out, loops, flow, support_params);
        if (plan_branches && section && layer_id != 0 && out.size() > start)
            branch_contours[layer_id].push_back({section, support_params.tree_branch_diameter_double_wall_area_scaled,
                                                ExtrusionEntitiesPtr(out.begin() + start, out.end())});
    };

    struct DeferredTreeContourRegion {
        const ExPolygon*   section;
        Polygons           polygons;
        SupportParameters  support_params;
    };
    std::vector<Polygons>                         tree_contour_repair_regions(support_layer_count);
    std::vector<std::vector<DeferredTreeContourRegion>> deferred_tree_contour_regions(support_layer_count);

    // calculate fill areas for raft layers
    ExPolygons raft_areas;
    if (m_object->layer_count() > 0) {
        const Layer* layer = m_object->layers().front();
        for (const ExPolygon& expoly : layer->lslices) {
            raft_areas.push_back(expoly);
        }
    }

    if (support_layer_count > m_raft_layers) {
        const TreeSupportLayerAreas& first_tree_areas = m_areas.layers[m_raft_layers];
        for (const ExPolygon& expoly : first_tree_areas.floor_areas)
            raft_areas.push_back(expoly);
        for (const ExPolygon& expoly : first_tree_areas.roof_areas)
            raft_areas.push_back(expoly);
        for (const ExPolygon& expoly : first_tree_areas.base_areas)
            raft_areas.push_back(expoly);
    }

    raft_areas = std::move(offset_ex(raft_areas, scale_(3.)));

    size_t layer_nr = 0;
    for (; layer_nr < m_slicing_params.base_raft_layers; layer_nr++) {
        SupportLayer* ts_layer      = m_object->get_support_layer(layer_nr);
        coordf_t      expand_offset = (layer_nr == 0 ? m_object_config->raft_first_layer_expansion.value : 0.);
        auto          raft_areas1   = offset_ex(raft_areas, scale_(expand_offset));

        Flow  support_flow   = Flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill* filler_raft    = Fill::new_from_type(ipRectilinear);
        filler_raft->angle   = layer_nr == 0 ? PI / 2 : 0;
        filler_raft->spacing = support_flow.spacing();

        FillParams fill_params;
        coordf_t   raft_density = std::min(1., support_flow.spacing() /
                                                   (object_config.support_base_pattern_spacing.value + support_flow.spacing()));
        fill_params.density     = layer_nr == 0 ? object_config.raft_first_layer_density * 0.01 : raft_density;
        fill_params.dont_adjust = true;

        // wall of first layer raft
        if (layer_nr == 0) {
            Flow flow = Flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
            extrusion_entities_append_loops(ts_layer->support_fills.entities, to_polygons(raft_areas1), erSupportMaterial,
                                            float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
            raft_areas1 = offset_ex(raft_areas1, -flow.scaled_spacing() / 2.);
        }
        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_areas1, filler_raft, fill_params, erSupportMaterial,
                                       support_flow);
    }

    // subtract the non-raft support bases, otherwise we'll get support base on top of raft interfaces which is not stable
    ExPolygons    first_non_raft_base;
    SupportLayer* first_non_raft_layer = m_object->get_support_layer(m_raft_layers);
    if (first_non_raft_layer) {
        const TreeSupportLayerAreas& first_non_raft_areas = m_areas.layers[m_raft_layers];
        for (const TreeSupportArea& area : first_non_raft_areas.areas) {
            if (area.type == TreeSupportAreaType::Base)
                first_non_raft_base.emplace_back(area_geometry(first_non_raft_areas, area));
        }
    }
    first_non_raft_base             = offset_ex(first_non_raft_base, support_extrusion_width);
    ExPolygons raft_base_areas      = intersection_ex(raft_areas, first_non_raft_base);
    ExPolygons raft_interface_areas = diff_ex(raft_areas, raft_base_areas);

    // raft interfaces
    for (layer_nr = m_slicing_params.base_raft_layers;
         layer_nr < m_slicing_params.base_raft_layers + m_slicing_params.interface_raft_layers; layer_nr++) {
        SupportLayer* ts_layer = m_object->get_support_layer(layer_nr);

        Flow  support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill* filler_interface    = Fill::new_from_type(ipRectilinear);
        filler_interface->angle   = PI / 2; // interface should be perpendicular to base
        filler_interface->spacing = support_flow.spacing();

        FillParams fill_params;
        fill_params.density     = interface_density;
        fill_params.dont_adjust = true;

        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_interface_areas, filler_interface, fill_params,
                                       erSupportMaterialInterface, support_flow);

        if (m_support_params.ironing && !raft_interface_areas.empty() &&
            layer_nr + 1 == m_slicing_params.base_raft_layers + m_slicing_params.interface_raft_layers) {
            generate_support_ironing(union_ex(raft_interface_areas), bbox_object, *ts_layer, filler_interface->angle,
                                     ts_layer->support_fills);
        }

        fill_params.density = object_config.raft_first_layer_density * 0.01;
        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_base_areas, filler_interface, fill_params, erSupportMaterial,
                                       support_flow);
    }

    // layers between raft and object
    for (; layer_nr < m_raft_layers; layer_nr++) {
        SupportLayer* ts_layer = m_object->get_support_layer(layer_nr);
        Flow          support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill*         filler_raft = Fill::new_from_type(ipRectilinear);
        filler_raft->angle        = PI / 2;
        filler_raft->spacing      = support_flow.spacing();
        for (auto& poly : first_non_raft_base)
            make_perimeter_and_infill(ts_layer->support_fills.entities, poly, std::min(1, wall_count), support_flow, erSupportMaterial,
                                      filler_raft, interface_density, false);
    }

    if (support_layer_count <= m_raft_layers) {
        publish_no_retract_areas();
        return;
    }

    // Generate regular tree support tool paths in parallel. Roof1stLayer is
    // handled in a small bottom-up pass afterwards because it may need to add
    // a local support patch to the already generated layer below.
    tbb::parallel_for(
        tbb::blocked_range<size_t>(m_raft_layers, support_layer_count, 1), [&](const tbb::blocked_range<size_t>& range)

        {
            for (size_t layer_id = range.begin(); layer_id < range.end(); layer_id++) {
                if (m_object->print()->canceled())
                    break;

                // m_object->print()->set_status(70, (boost::format(_u8L("Support: generate toolpath at layer %d")) % layer_id).str());

                std::unique_ptr<Fill> filler_interface(Fill::new_from_type(m_support_params.contact_fill_pattern));
                filler_interface->set_bounding_box(bbox_object);
                filler_interface->angle = Geometry::deg2rad(object_config.support_angle.value + 90.);

                SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                Flow          support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                // Base paths below use this actual flow height. A nominal layer
                // index is not sufficient when support heights differ. Geometry
                // was completed before this parallel toolpath pass and is read-only.
                const SupportLayer* bearing_layer = record_receivers ? m_object->get_support_layer_at_printz(
                    ts_layer->print_z - double(support_flow.height()), EPSILON) : nullptr;
                ExPolygons bearing_domains;
                if (bearing_layer != nullptr && bearing_layer->print_z < ts_layer->print_z - EPSILON) {
                    // support_islands is only populated for brim/skirt layers.
                    // Read the frozen native generator domains instead, excluding
                    // fragments skipped by this pass and the special Roof1stLayer
                    // contours whose later cross-layer routing is not proved here.
                    const Flow lower_support_flow(support_extrusion_width, bearing_layer->height, nozzle_diameter);
                    const Flow lower_interface_flow = support_material_interface_flow(m_object, bearing_layer->height);
                    const auto lower_areas = std::find_if(m_areas.layers.begin(), m_areas.layers.end(),
                        [bearing_layer](const TreeSupportLayerAreas& a) { return a.output_layer == bearing_layer; });
                    if (lower_areas != m_areas.layers.end()) {
                        bearing_domains.reserve(lower_areas->areas.size());
                        for (const auto& lower_group : lower_areas->areas) {
                            if (lower_group.type != TreeSupportAreaType::Base && lower_group.type != TreeSupportAreaType::Roof &&
                                lower_group.type != TreeSupportAreaType::Floor)
                                continue;
                            const ExPolygon& lower_geometry = area_geometry(*lower_areas, lower_group);
                            if (is_tiny_tree_support_fragment(lower_geometry,
                                lower_group.type == TreeSupportAreaType::Base ? lower_support_flow : lower_interface_flow))
                                continue;
                            bearing_domains.push_back(lower_geometry);
                        }
                    }
                }
                Flow          interface_flow    = support_material_interface_flow(m_object,
                                                                                  ts_layer->height); // update flow using real support layer height
                // Density follows the actual interface thickness, including native thin contacts.
                const coordf_t layer_interface_density = m_resolved_support_flow ?
                    std::min(1., interface_flow.spacing() / (object_config.support_interface_spacing.value + interface_flow.spacing())) :
                    interface_density;
                const coordf_t layer_bottom_interface_density = m_resolved_support_flow ?
                    std::min(1., interface_flow.spacing() / (object_config.support_bottom_interface_spacing.value + interface_flow.spacing())) :
                    bottom_interface_density;
                coordf_t      support_spacing   = object_config.support_base_pattern_spacing.value + support_flow.spacing();
                coordf_t      support_density   = std::min(1., support_flow.spacing() / support_spacing);
                ts_layer->support_fills.no_sort = false;

                std::shared_ptr<FillCross> cross_fill;
                size_t _wall_count = wall_count;
                TreeSupportLayerAreas& layer_areas = m_areas.layers[layer_id];
                for (TreeSupportArea& area : layer_areas.areas) {
                    ExPolygon& poly = area_geometry(layer_areas, area);
                    ExPolygons polys;
                    FillParams fill_params;
                    const std::size_t first_protected = ts_layer->support_fills.size();
                    TreeReceiverGenerationContext receiver_context;
                    receiver_context.metadata = ts_layer->tree_receiver_metadata.get();
                    if (area.node_type != ePolygon) {
                        _wall_count = object_config.tree_support_wall_count_tree.value;
                    } else {
                        _wall_count = object_config.tree_support_wall_count.value;
                    }
                    if (area.type == TreeSupportAreaType::RoofFirst)
                        continue;

                    if (is_tiny_tree_support_fragment(poly, area.type == TreeSupportAreaType::Base ? support_flow : interface_flow))
                        continue;

                    // Capture actual source ownership BEFORE path generation.
                    // A Roof root remains whole even when internally ordered;
                    // its complete polygon and complete swept path footprint
                    // will participate in the same-layer protection closure.
                    // Roof1stLayer is generated by a later cross-layer contour
                    // planner and deliberately retains global fallback instead.
                    if (receiver_context.metadata != nullptr) {
                        receiver_context.region_index = receiver_context.metadata->regions.size();
                        TreeReceiverRegion region;
                        region.nominal_region = poly;
                        region.kind = area.type == TreeSupportAreaType::Base ? TreeReceiverRegionKind::Base :
                            area.type == TreeSupportAreaType::Roof ? TreeReceiverRegionKind::Roof :
                            area.type == TreeSupportAreaType::Floor ? TreeReceiverRegionKind::Floor : TreeReceiverRegionKind::Unknown;
                        receiver_context.metadata->regions.push_back(std::move(region));
                        receiver_context.complete_region_mapping = true;
                    }

                    if (area.type != TreeSupportAreaType::Base) {
                        // interface
                        if (layer_id == 0) {
                            // Tree attachment is part of the support, not a model Brim. Its
                            // first-layer Flow must use this role's resolved nozzle and real height.
                            Flow flow = m_resolved_support_flow ?
                                resolve_support_flow_width(*m_object, true, true).flow(float(ts_layer->height)) :
                                m_raft_layers == 0 ? m_object->print()->brim_flow(m_object) : support_flow;
                            make_perimeter_and_inner_brim(ts_layer->support_fills.entities, poly, wall_count, flow,
                                                          m_resolved_support_flow || area.type == TreeSupportAreaType::Roof ? erSupportMaterialInterface :
                                                                                                      erSupportMaterial);
                            polys = std::move(offset_ex(poly, -flow.scaled_spacing()));
                        } else if (area.type == TreeSupportAreaType::RoofFirst) {
                            polys = std::move(offset_ex(poly, 0.5 * support_flow.scaled_width()));
                        } else {
                            polys.push_back(poly);
                        }
                        fill_params.density     = layer_interface_density;
                        fill_params.dont_adjust = true;
                    }

                    if (area.type == TreeSupportAreaType::Floor) {
                        // floor_areas
                        fill_params.density       = layer_bottom_interface_density;
                        filler_interface->spacing = interface_flow.spacing();
                        fill_expolygons_generate_paths(ts_layer->support_fills.entities, polys, filler_interface.get(), fill_params,
                                                       erSupportMaterialInterface, interface_flow);
                    } else if (area.type == TreeSupportAreaType::Roof) {
                        // roof_areas
                        fill_params.density       = layer_interface_density;
                        filler_interface->spacing = interface_flow.spacing();
                        if (m_object_config->support_interface_pattern == smipGrid) {
                            filler_interface->angle = Geometry::deg2rad(object_config.support_angle.value);
                            fill_params.dont_sort   = true;
                        }
                        if (m_support_params.contact_fill_pattern == ipRectilinear) {
                            bool bridge_found = false;
                            for (size_t i = 0; i < m_support_params.num_top_interface_layers; i++) {
                                if ((layer_id + i) >= m_object->support_layer_count()) {
                                    break;
                                }

                                auto cur_ts_layer = m_object->get_support_layer(layer_id + i);
                                if (cur_ts_layer == nullptr)
                                    break;
                                const double contact_gap = multi_nozzle_diameter_mode_enabled(m_object->print()->full_print_config()) ?
                                    m_slicing_params.gap_support_object : object_config.support_top_z_distance.value;
                                Layer* obj_layer = m_object->get_layer_at_bottomz(cur_ts_layer->print_z + contact_gap,
                                                                                layer_height / 10.);

                                if (obj_layer) {
                                    for (size_t region_id = 0; region_id < obj_layer->regions().size(); ++region_id) {
                                        LayerRegion* layerm = obj_layer->regions()[region_id];
                                        for (const auto surface : layerm->fill_surfaces.surfaces) {
                                            if (surface.surface_type == stBottomBridge && overlaps(polys, surface.expolygon)) {
                                                filler_interface->angle = surface.bridge_angle + (i + 1) * M_PI_2;
                                                bridge_found            = true;
                                                break;
                                            }
                                        }
                                        if (bridge_found)
                                            break;
                                    }
                                }
                                if (bridge_found)
                                    break;
                            }
                            if (!bridge_found)
                                filler_interface->layer_id = area.interface_id;
                            else
                                filler_interface->layer_id = 0;
                        }

                        ExtrusionEntityCollection* temp_support_fills = new ExtrusionEntityCollection();
                        for (auto& single_poly : union_ex(polys))
                            make_perimeter_and_infill(temp_support_fills->entities, single_poly, 1, interface_flow,
                                                      erSupportMaterialInterface, filler_interface.get(), layer_interface_density, false);
                        temp_support_fills->no_sort = true; // make sure loops are first
                        if (!temp_support_fills->entities.empty())
                            ts_layer->support_fills.entities.push_back(temp_support_fills);
                        else
                            delete temp_support_fills;

                        if (m_support_params.ironing) {
                            ExPolygons ironing_areas = union_ex(polys);
                            if (layer_id + 1 < support_layer_count) {
                                const TreeSupportLayerAreas& upper_layer = m_areas.layers[layer_id + 1];
                                ExPolygons upper_areas;
                                upper_areas.reserve(upper_layer.areas.size());
                                for (const TreeSupportArea& upper_area : upper_layer.areas)
                                    upper_areas.emplace_back(area_geometry(upper_layer, upper_area));
                                if (!upper_areas.empty())
                                    ironing_areas = diff_ex(ironing_areas, union_ex(upper_areas));
                            }

                            auto* temp_support_ironing = new ExtrusionEntityCollection();
                            generate_support_ironing(std::move(ironing_areas), bbox_object, *ts_layer,
                                                     filler_interface->angle, *temp_support_ironing);
                            temp_support_ironing->no_sort = true;
                            if (!temp_support_ironing->entities.empty())
                                ts_layer->support_fills.entities.push_back(temp_support_ironing);
                            else
                                delete temp_support_ironing;
                        }

                    } else {
                        // base_areas
                        const bool first_base_layer = layer_id == 0 || layer_areas.carries_bed_base;
                        const auto base_height = layer_areas.carries_bed_base ? ts_layer->print_z : ts_layer->height;
                        Flow                   flow = (first_base_layer && m_raft_layers == 0) ?
                            (m_resolved_support_flow ? support_material_1st_layer_flow(m_object, float(base_height)) :
                                                       m_object->print()->brim_flow(m_object)) : support_flow;
                        bool                   need_infill     = (area.node_type != ePolygon) ? have_infill : with_infill;
                        SupportMaterialPattern support_pattern = (area.node_type != ePolygon) ?
                                                                     m_object_config->support_base_pattern_tree :
                                                                     m_object_config->support_base_pattern;
                        if (support_pattern == smpDefault)
                            need_infill &= area.need_infill;

                        if (!have_infill && area.node_type != ePolygon)
                            need_infill = false;

                        InfillPattern base_fill_pattern      = area.node_type != ePolygon ? m_support_params.base_fill_pattern_tree :
                                                                                                  m_support_params.base_fill_pattern;
                        std::shared_ptr<Fill> filler_support;
                        if (!first_base_layer && area.cross_infill && need_infill &&
                            m_support_params.base_fill_pattern != ipLightning && base_fill_pattern != ipLightning) {
                            if (!cross_fill)
                                cross_fill = make_hybrid_cross_fill(*m_object, ts_layer->print_z, support_spacing, support_flow);
                            base_fill_pattern = ipCross;
                            filler_support = cross_fill;
                        } else {
                            filler_support.reset(Fill::new_from_type(first_base_layer ? ipConcentric : base_fill_pattern));
                        }
                        filler_support->set_bounding_box(bbox_object);
                        filler_support->spacing = layer_areas.carries_bed_base ? flow.spacing() : support_flow.spacing();
                        double angle            = (area.node_type != ePolygon) ? angles_tree[layer_id % angles_tree.size()] :
                                                                                       angles[layer_id % angles.size()];
                        filler_support->angle   = Geometry::deg2rad(angle);
                        receiver_context.reference_spacing = filler_support->spacing;
                        receiver_context.fill_pattern = base_fill_pattern;
                        receiver_context.node_type = area.node_type;
                        receiver_context.generation_rejections = TreeReceiverRejection::None;
                        // Qualify the unchanged whole Base region, including its
                        // interior fallback. Nominal envelopes retain sparse-grid
                        // crossings; they are not counted as deposited plastic.
                        // Missing lower support and excessive lateral projection
                        // stay normal paths even under NativeResearch admission.
                        if (record_receivers && layer_id > 0 && (bearing_layer == nullptr ||
                            bearing_layer->print_z >= ts_layer->print_z - EPSILON ||
                            !FlushReceiver::tree_receiver_nominal_bearing_supported(
                                ExPolygons{poly}, bearing_domains, flow.width())))
                            receiver_context.generation_rejections |= TreeReceiverRejection::InsufficientBearing;
                        if (area.need_cooling)
                            receiver_context.generation_rejections |= TreeReceiverRejection::CoolingObligation;
                        if (repair_strong_tree_contours)
                            receiver_context.generation_rejections |= TreeReceiverRejection::StructuralObligation;
                        // Slim uses this same complete 2D native producer. Recording its
                        // roots is not a strict physical/thermal qualification: only the
                        // sealed NativeResearch whole-program protocol may consume it.
                        // The legacy interior capabilities below intentionally stay
                        // Strong/Hybrid-only.
                        if (m_support_params.support_style != smsTreeHybrid &&
                            m_support_params.support_style != smsTreeStrong &&
                            m_support_params.support_style != smsTreeSlim)
                            receiver_context.generation_rejections |= TreeReceiverRejection::UnsupportedStyle;
                        if ((base_fill_pattern != ipRectilinear && base_fill_pattern != ipSupportBase) || support_pattern == smpLightning)
                            receiver_context.generation_rejections |= TreeReceiverRejection::UnsupportedPattern;
                        if (area.node_type < eCircle || area.node_type > ePolygon)
                            receiver_context.generation_rejections |= TreeReceiverRejection::UnknownDependency;
                        // These two capabilities describe only the structural
                        // execution protocol available to a generated root.
                        // A coarse area-level cooling overlap must not erase
                        // that protocol before the final root can be tested
                        // against the retained spatial cooling domain. The
                        // original CoolingObligation fact above remains set;
                        // no root becomes eligible without the final complete-
                        // path cooling proof and all other receiver checks.
                        receiver_context.independent_infill_allowed = m_support_params.support_style == smsTreeHybrid &&
                            area.node_type == ePolygon && !area.need_extra_wall &&
                            (base_fill_pattern == ipRectilinear || base_fill_pattern == ipSupportBase) &&
                            support_pattern != smpLightning;
                        // The repair planner consumes other existing paths as
                        // structure and has no region-local dependency receipt
                        // contract. Keep repaired Strong trees and cooling
                        // obligations protected. need_extra_wall is consumed
                        // ONLY by the hollow/no-infill branch below: explicit
                        // fill does not emit those extra walls. Its conservative
                        // protocol instead names ALL normal shells that this
                        // fill call actually produces, including fallback loops.
                        // Do not reject that filled interior merely because a
                        // dormant hollow-branch flag remains on its area group.
                        receiver_context.shell_protocol_allowed =
                            (m_support_params.support_style == smsTreeHybrid || m_support_params.support_style == smsTreeStrong) &&
                            !repair_strong_tree_contours &&
                            (base_fill_pattern == ipRectilinear || base_fill_pattern == ipSupportBase) &&
                            support_pattern != smpLightning;


                        Polygons loops = to_polygons(poly);
                        if (first_base_layer) {
                            float density = float(m_object_config->raft_first_layer_density.value * 0.01);
                            const std::size_t first_base = ts_layer->support_fills.size();
                            fill_expolygons_with_sheath_generate_paths(ts_layer->support_fills.entities, loops, filler_support.get(),
                                                                       density, erSupportMaterial, flow, m_support_params, true, false);
                            record_tree_receiver_entities(receiver_context, ts_layer->support_fills.entities,
                                                          first_base, SupportFlushPathSource::FirstLayerFlange);
                        } else {
                            if (need_infill && m_support_params.base_fill_pattern != ipLightning) {
                                // Non-polygon tree regions always need at least one wall.
                                if (area.node_type != ePolygon)
                                    _wall_count = std::max(size_t(1), _wall_count);

                                // Allow infill-only mode if support is thick enough. This geometric test can
                                // only raise the minimum wall count from zero to one, so it is redundant when
                                // the configured or mandatory wall count is already one.
                                size_t min_wall_count = 0;
                                if (_wall_count == 0)
                                    min_wall_count = offset(poly, -scale_(support_spacing * 1.5)).empty() ? 1 : 0;

                                make_perimeter_and_infill(ts_layer->support_fills.entities, poly, std::max(min_wall_count, _wall_count),
                                                          flow, erSupportMaterial, filler_support.get(), support_density,
                                                          true, &receiver_context);
                            } else {
                                SupportParameters support_params = m_support_params;

                                if (area.node_type != ePolygon)
                                    support_params.tree_branch_diameter_double_wall_area_scaled = _wall_count > 1 ?
                                                                                                      0.1 :
                                                                                                  _wall_count == 0 ?
                                                                                                      0.25 * sqr(scaled<double>(5.0)) *
                                                                                                          M_PI :
                                                                                                      std::numeric_limits<double>::max();
                                if (area.need_extra_wall && _wall_count == 0)
                                    support_params.tree_branch_diameter_double_wall_area_scaled = 0.1;
                                const ExPolygon* section = area.type == TreeSupportAreaType::Base &&
                                    area.node_type == eCircle && !area.need_infill && !area.need_cooling ? &poly : nullptr;
                                if (repair_strong_tree_contours) {
                                    append(tree_contour_repair_regions[layer_id], loops);
                                    deferred_tree_contour_regions[layer_id].push_back({section, loops, support_params});
                                } else {
                                    const std::size_t first_shell = ts_layer->support_fills.size();
                                    emit_tree_contours(layer_id, section, loops, flow, support_params);
                                    record_tree_receiver_entities(receiver_context, ts_layer->support_fills.entities,
                                                                  first_shell, SupportFlushPathSource::TreeBranchShell);
                                }
                            }
                        }

                        if (receiver_context.metadata != nullptr &&
                            receiver_context.region_index < receiver_context.metadata->regions.size()) {
                            auto& region = receiver_context.metadata->regions[receiver_context.region_index];
                            // Closing this producer is an explicit fact, not an
                            // inference from an absent TreeBodyInfill tag. Repair
                            // and first-layer producers remain outside the Base
                            // program contract, including their later consumers.
                            region.program_generation_complete = layer_id > 0 && !repair_strong_tree_contours;
                            region.program_obligations = receiver_context.generation_rejections;
                            // Whole-region use retains raw reinforcement even
                            // when native filled routing suppresses extra hollow
                            // walls. The old interior-only facts stay unchanged.
                            if (area.receiver_structural_obligation)
                                region.program_obligations |= TreeReceiverRejection::StructuralObligation;
                            if (!need_infill) region.native_infill_generation_complete = true;
                        }

                        if (area.need_cooling) {
                            std::function<void(ExtrusionEntityCollection*)> setOverhangDegreeImpl = [&](ExtrusionEntityCollection* entity) {
                                for (auto entityPtr : entity->entities) {
                                    if (ExtrusionEntityCollection* collection = dynamic_cast<ExtrusionEntityCollection*>(entityPtr)) {
                                        setOverhangDegreeImpl(collection);
                                    } else if (ExtrusionPath* path = dynamic_cast<ExtrusionPath*>(entityPtr)) {
                                        path->set_overhang_degree(10);
                                    } else if (ExtrusionMultiPath* multipath = dynamic_cast<ExtrusionMultiPath*>(entityPtr)) {
                                        for (ExtrusionPath& path : multipath->paths) {
                                            path.set_overhang_degree(10);
                                        }
                                    } else if (ExtrusionLoop* loop = dynamic_cast<ExtrusionLoop*>(entityPtr)) {
                                        for (ExtrusionPath& path : loop->paths) {
                                            path.set_overhang_degree(10);
                                        }
                                    }
                                }
                            };
                            setOverhangDegreeImpl(&ts_layer->support_fills);
                        }
                    }
                    if (area.type != TreeSupportAreaType::Base) {
                        // Native Roof/Floor generation is self-contained in
                        // these whole roots. Its internal loops-first ordering
                        // creates no cross-root ordered ancestor obligation.
                        receiver_context.generation_rejections = TreeReceiverRejection::None;
                        record_tree_receiver_entities(receiver_context, ts_layer->support_fills.entities, first_protected,
                            area.type == TreeSupportAreaType::Floor ? SupportFlushPathSource::BottomContact :
                                                                       SupportFlushPathSource::Interface,
                            TreeReceiverDependency::None, false);
                    }
                }
                if (m_support_params.base_fill_pattern == ipLightning) {
                    double print_z = ts_layer->print_z;
                    if (printZ_to_lightninglayer.find(print_z) == printZ_to_lightninglayer.end())
                        continue;
                    // TODO:
                    // 1.the second parameter of convertToLines seems to decide how long the lightning should be trimmed from its root, so
                    // that the root wont overlap/detach the support contour.
                    //  whether current value works correctly remained to be tested
                    // 2.related to previous one, that lightning roots need to be trimed more when support has multiple walls
                    // 3.function connect_infill() and variable 'params' helps create connection pattern along contours between two
                    // lightning roots,
                    //  strengthen lightnings while it may make support harder. decide to enable it or not. if yes, proper values for params
                    //  are remained to be tested
                    auto& lightning_layer = generator->getTreesForLayer(printZ_to_lightninglayer[print_z]);

                    Flow       flow  = (layer_id == 0 && m_raft_layers == 0) ?
                        (m_resolved_support_flow ? support_material_1st_layer_flow(m_object, float(ts_layer->height)) :
                                                   m_object->print()->brim_flow(m_object)) : support_flow;
                    ExPolygons areas = offset_ex(layer_areas.base_areas, -flow.scaled_spacing());

                    for (auto& area : areas) {
                        Polylines polylines = lightning_layer.convertToLines(to_polygons(area), 0);
                        for (auto itr = polylines.begin(); itr != polylines.end();) {
                            if (itr->length() < scale_(1.0))
                                itr = polylines.erase(itr);
                            else
                                itr++;
                        }
                        Polylines opt_polylines;
#if 1
                        // this wont create connection patterns along contours
                        append(opt_polylines, chain_polylines(std::move(polylines)));
#else
                        //this will create connection patterns along contours
                        FillParams params;
                        params.anchor_length = float(Fill::infill_anchor * 0.01 * flow.spacing());
                        params.anchor_length_max = Fill::infill_anchor_max;
                        params.anchor_length = std::min(params.anchor_length, params.anchor_length_max);
                        Fill::connect_infill(std::move(polylines), area, opt_polylines, flow.spacing(), params);
#endif
                        extrusion_entities_append_paths(ts_layer->support_fills.entities, opt_polylines, erSupportMaterial,
                                                        float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                        std::string name = debug_out_path("trees_polyline_%.2f.svg", ts_layer->print_z);
                        BoundingBox bbox = get_extents(layer_areas.base_areas);
                        SVG         svg(name, bbox);
                        if (svg.is_opened()) {
                            svg.draw(layer_areas.base_areas, "blue");
                            svg.draw(generator->Overhangs()[printZ_to_lightninglayer[print_z]], "red");
                            for (auto& line : opt_polylines)
                                svg.draw(line, "yellow");
                        }
#endif
                    }
                }

                // sort extrusions to reduce travel, also make sure walls go before infills
                if (ts_layer->support_fills.no_sort == false) {
                    chain_and_reorder_extrusion_entities(ts_layer->support_fills.entities);
                }
            }
        },
        tbb::simple_partitioner());

    const coordf_t max_support_bridge_length = scale_(object_config.max_bridge_length.value);
    std::vector<ContourSupportLayerInput> roof_support_layers(support_layer_count);
    auto model_region_for_support_z = [this](coordf_t support_print_z) -> const ExPolygons* {
        if (m_object->layer_count() == 0)
            return nullptr;

        size_t object_layer_idx = 0;
        while (object_layer_idx + 1 < m_object->layer_count() &&
               m_object->get_layer(int(object_layer_idx + 1))->print_z <= support_print_z + EPSILON)
            ++object_layer_idx;

        const Layer* object_layer = m_object->get_layer(int(object_layer_idx));
        return object_layer != nullptr && object_layer->print_z <= support_print_z + EPSILON ?
                   &object_layer->lslices :
                   nullptr;
    };

    if (repair_strong_tree_contours) {
        std::vector<ContourSupportLayerInput> tree_contour_repair_layers(support_layer_count);
        tbb::parallel_for(
            tbb::blocked_range<size_t>(m_raft_layers, support_layer_count),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                    SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                    if (ts_layer == nullptr || ts_layer->height < EPSILON)
                        continue;

                    Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                    ContourSupportLayerInput& input = tree_contour_repair_layers[layer_id];
                    if (!tree_contour_repair_regions[layer_id].empty())
                        input.legal_region = union_safety_offset(tree_contour_repair_regions[layer_id]);
                    input.print_z      = ts_layer->print_z;
                    input.line_width   = support_flow.scaled_width();
                    input.model_region = model_region_for_support_z(ts_layer->print_z);
                    collect_existing_support_paths_for_transition(ts_layer->support_fills, input.printed_paths);
                    input.valid        = true;
                }
            });

        ContourSupportPlan tree_contour_repair_plan =
            plan_tree_contour_repair_paths(std::move(tree_contour_repair_layers), m_raft_layers,
                                           max_support_bridge_length, false);

        tbb::parallel_for(
            tbb::blocked_range<size_t>(m_raft_layers, support_layer_count),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                    if (m_object->print()->canceled())
                        continue;

                    SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                    if (ts_layer == nullptr || ts_layer->height < EPSILON)
                        continue;

                    Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                    const std::size_t first_repair = ts_layer->support_fills.size();
                    for (const DeferredTreeContourRegion& region : deferred_tree_contour_regions[layer_id])
                        emit_tree_contours(layer_id, region.section, region.polygons, support_flow, region.support_params);

                    if (!tree_contour_repair_plan.patch_paths_by_layer[layer_id].empty())
                        extrusion_entities_append_paths(
                            ts_layer->support_fills.entities,
                            std::move(tree_contour_repair_plan.patch_paths_by_layer[layer_id]),
                            erSupportMaterial, support_flow.mm3_per_mm(), support_flow.width(), support_flow.height());
                    TreeReceiverGenerationContext repair_context;
                    repair_context.metadata = ts_layer->tree_receiver_metadata.get();
                    record_tree_receiver_entities(repair_context, ts_layer->support_fills.entities,
                                                  first_repair, SupportFlushPathSource::TreeRepair);

                    if (ts_layer->support_fills.no_sort == false)
                        chain_and_reorder_extrusion_entities(ts_layer->support_fills.entities);
                }
            });
    }

    auto configure_roof_1st_layer_filler_angle = [&](Fill& filler, size_t layer_id, const ExPolygons& polys) {
        filler.angle = Geometry::deg2rad(object_config.support_angle.value + 90.);

        auto interface_layer_above = m_object->get_support_layer(layer_id + m_support_params.num_top_interface_layers);
        if (interface_layer_above == nullptr)
            return;

        const double contact_gap = multi_nozzle_diameter_mode_enabled(m_object->print()->full_print_config()) ?
            m_slicing_params.gap_support_object : object_config.support_top_z_distance.value;
        Layer* bridge_layer = m_object->get_layer_at_bottomz(interface_layer_above->print_z + contact_gap,
                                                           layer_height / 10.);
        if (bridge_layer == nullptr)
            return;

        for (size_t region_id = 0; region_id < bridge_layer->regions().size(); ++region_id) {
            LayerRegion* layerm       = bridge_layer->regions()[region_id];
            bool         bridge_found = false;
            for (const auto surface : layerm->fill_surfaces.surfaces) {
                if (surface.surface_type == stBottomBridge && overlaps(polys, surface.expolygon)) {
                    filler.angle = surface.bridge_angle + (m_support_params.num_top_interface_layers - 1) * M_PI_2;
                    bridge_found = true;
                    break;
                }
            }
            if (bridge_found)
                break;
        }
    };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, support_layer_count),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t support_layer_id = range.begin(); support_layer_id < range.end(); ++support_layer_id) {
                SupportLayer* support_layer = m_object->get_support_layer(support_layer_id);
                if (support_layer == nullptr || support_layer->height < EPSILON)
                    continue;

                Flow patch_flow(support_extrusion_width, support_layer->height, nozzle_diameter);
                roof_support_layers[support_layer_id].print_z = support_layer->print_z;
                roof_support_layers[support_layer_id].line_width = patch_flow.scaled_width();
                roof_support_layers[support_layer_id].model_region = model_region_for_support_z(support_layer->print_z);
                collect_existing_support_paths_for_transition(support_layer->support_fills,
                                                              roof_support_layers[support_layer_id].printed_paths);
                roof_support_layers[support_layer_id].valid = true;
            }
        });

    tbb::parallel_for(
        tbb::blocked_range<size_t>(m_raft_layers, support_layer_count), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                if (m_object->print()->canceled())
                    continue;

                SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                if (ts_layer == nullptr || ts_layer->height < EPSILON)
                    continue;

                // Transition material is the support body material (also in the native exporter).
                Flow roof_1st_layer_flow = m_resolved_support_flow ?
                    support_material_flow(m_object, float(ts_layer->height)) :
                    support_material_interface_flow(m_object, ts_layer->height);
                const coordf_t transition_density = m_resolved_support_flow ?
                    std::min(1., roof_1st_layer_flow.spacing() / (object_config.support_interface_spacing.value + roof_1st_layer_flow.spacing())) :
                    interface_density;
                const coord_t line_width = roof_1st_layer_flow.scaled_width();
                const double  min_patch_length = 2.0 * double(line_width);
                const coord_t overlap_merge_distance = line_width / 4;
                Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                std::unique_ptr<Fill> local_filler_Roof1stLayer(Fill::new_from_type(ipRectilinear));
                local_filler_Roof1stLayer->set_bounding_box(bbox_object);
                local_filler_Roof1stLayer->spacing = roof_1st_layer_flow.spacing();

                TreeSupportLayerAreas& layer_areas = m_areas.layers[layer_id];
                layer_areas.areas.erase(
                    std::remove_if(layer_areas.areas.begin(), layer_areas.areas.end(),
                                   [this, &layer_areas, &roof_1st_layer_flow, min_patch_length](const TreeSupportArea& area) {
                                       if (area.type != TreeSupportAreaType::RoofFirst)
                                           return false;

                                       if (is_tiny_tree_support_fragment(area_geometry(layer_areas, area), roof_1st_layer_flow))
                                           return true;

                                       Polylines initial_paths = to_polylines(area_geometry(layer_areas, area));
                                       filter_short_support_contours(initial_paths, min_patch_length);
                                       return initial_paths.empty();
                                   }),
                    layer_areas.areas.end());

                for (TreeSupportArea& area : layer_areas.areas) {
                    if (area.type != TreeSupportAreaType::RoofFirst)
                        continue;

                    ExPolygon& poly = area_geometry(layer_areas, area);
                    if (is_tiny_tree_support_fragment(poly, roof_1st_layer_flow))
                        continue;

                    ExPolygons polys = layer_id == 0 ? ExPolygons{poly} : offset_ex(poly, 0.5 * support_flow.scaled_width());
                    configure_roof_1st_layer_filler_angle(*local_filler_Roof1stLayer, layer_id, polys);

                    Polylines transition_paths =
                        make_transition_infill_paths(poly, roof_1st_layer_flow, local_filler_Roof1stLayer.get(), transition_density);
                    remove_overlapping_support_contours(transition_paths, overlap_merge_distance);
                    filter_short_support_contours(transition_paths, min_patch_length);
                    const bool needs_transition_check = should_check_roof_transition_area(poly, line_width);
                    Polylines initial_paths;
                    if (needs_transition_check) {
                        // A printable wall may remain even when the inset infill is empty.
                        // Check that wall independently, using the same geometry as output.
                        initial_paths = to_polylines(tree_support_first_wall_areas(poly, roof_1st_layer_flow));
                        remove_overlapping_support_contours(initial_paths, overlap_merge_distance);
                        filter_short_support_contours(initial_paths, min_patch_length);
                        append(roof_support_layers[layer_id].input_paths, std::move(initial_paths));
                    }
                    // Only infill may stop downward propagation through anchor connectivity.
                    // Adding the closed wall here would also anchor its unsupported portions.
                    append(roof_support_layers[layer_id].supported_anchor_paths, std::move(transition_paths));
                }
                remove_overlapping_support_contours(roof_support_layers[layer_id].input_paths, overlap_merge_distance);
                filter_short_support_contours(roof_support_layers[layer_id].input_paths, min_patch_length);
            }
        });

    ContourSupportPlan roof_support_plan =
        plan_contour_support_paths(std::move(roof_support_layers), m_raft_layers, max_support_bridge_length, false);

    tbb::parallel_for(
        tbb::blocked_range<size_t>(m_raft_layers, support_layer_count), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                if (m_object->print()->canceled())
                    continue;

                SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                if (ts_layer == nullptr || ts_layer->height < EPSILON)
                    continue;

                if (!roof_support_plan.patch_paths_by_layer[layer_id].empty()) {
                    const std::size_t first_patch = ts_layer->support_fills.size();
                    Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                    extrusion_entities_append_paths(ts_layer->support_fills.entities, std::move(roof_support_plan.patch_paths_by_layer[layer_id]),
                                                    erSupportMaterial, support_flow.mm3_per_mm(), support_flow.width(), support_flow.height());
                    TreeReceiverGenerationContext repair_context;
                    repair_context.metadata = ts_layer->tree_receiver_metadata.get();
                    record_tree_receiver_entities(repair_context, ts_layer->support_fills.entities,
                                                  first_patch, SupportFlushPathSource::TreeRepair);
                }

                // Transition material is the support body material (also in the native exporter).
                Flow roof_1st_layer_flow = m_resolved_support_flow ?
                    support_material_flow(m_object, float(ts_layer->height)) :
                    support_material_interface_flow(m_object, ts_layer->height);
                const coordf_t transition_density = m_resolved_support_flow ?
                    std::min(1., roof_1st_layer_flow.spacing() / (object_config.support_interface_spacing.value + roof_1st_layer_flow.spacing())) :
                    interface_density;
                std::unique_ptr<Fill> local_filler_Roof1stLayer(Fill::new_from_type(ipRectilinear));
                local_filler_Roof1stLayer->set_bounding_box(bbox_object);
                local_filler_Roof1stLayer->spacing = roof_1st_layer_flow.spacing();

                TreeSupportLayerAreas& layer_areas = m_areas.layers[layer_id];
                for (TreeSupportArea& area : layer_areas.areas) {
                    if (area.type != TreeSupportAreaType::RoofFirst)
                        continue;

                    ExPolygon& poly = area_geometry(layer_areas, area);
                    if (is_tiny_tree_support_fragment(poly, roof_1st_layer_flow))
                        continue;

                    Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                    ExPolygons polys = layer_id == 0 ? ExPolygons{poly} : offset_ex(poly, 0.5 * support_flow.scaled_width());
                    configure_roof_1st_layer_filler_angle(*local_filler_Roof1stLayer, layer_id, polys);

                    ExtrusionEntityCollection* temp_support_fills = new ExtrusionEntityCollection();
                    make_perimeter_and_infill(temp_support_fills->entities, poly, 1, roof_1st_layer_flow, erSupportTransition,
                                              local_filler_Roof1stLayer.get(), transition_density, false);
                    temp_support_fills->no_sort = true;
                    if (!temp_support_fills->entities.empty()) {
                        const std::size_t first_transition = ts_layer->support_fills.size();
                        ts_layer->support_fills.entities.push_back(temp_support_fills);
                        TreeReceiverGenerationContext transition_context;
                        transition_context.metadata = ts_layer->tree_receiver_metadata.get();
                        record_tree_receiver_entities(transition_context, ts_layer->support_fills.entities,
                                                      first_transition, SupportFlushPathSource::Transition);
                    } else
                        delete temp_support_fills;
                }

                if (ts_layer->support_fills.no_sort == false)
                    chain_and_reorder_extrusion_entities(ts_layer->support_fills.entities);
            }
        });
    if (plan_branches) {
        std::vector<const ExPolygons*> roof_gaps;
        for (size_t i = 0; i < support_layer_count; ++i) {
            const auto* layer = &m_areas.layers[i];
            roof_gaps.push_back(&layer->roof_gap_areas);
            // The neighbour cooling pass only changes perimeter and bridge roles;
            // eligible contours exclusively contain erSupportMaterial.
        }
        fold_tree_branch_contours(*m_object, m_slicing_params, m_support_params, m_ts_data->layer_heights, contact_nodes,
            branch_contours, roof_gaps, m_branch_min_height, max_branch_height, support_extrusion_width, nozzle_diameter,
            m_ts_data->m_xy_distance, m_placed_obstacles, throw_on_cancel);
    }

    // Publish only the geometry required by downstream G-code travel planning.
    // Moving avoids retaining a duplicate of the intermediate base geometry.
    publish_no_retract_areas();
}

void deleteDirectoryContents(const std::filesystem::path& dir)
{
    for (const auto& entry : std::filesystem::directory_iterator(dir))
        std::filesystem::remove_all(entry.path());
}

void TreeSupport::generate()
{
    if (!m_object_config->enable_support.value)
        return;

    if (!is_tree(m_object_config->support_type.value))
        return;

    if (m_support_params.support_style == smsTreeOrganic) {
        generate_tree_support_3D(*m_object, this, this->throw_on_cancel);
        return;
    }

    // Generate overhang areas
    m_object->print()->set_status(55, _u8L("Generating support"));
    detect_overhangs();

    create_tree_support_layers();
    // m_ts_data = m_object->alloc_tree_support_preview_cache();
    m_ts_data->is_slim = is_slim;
    // // get the ring of outside plate
    // auto tmp= diff_ex(offset_ex(m_machine_border, scale_(100)), m_machine_border);
    // if (!tmp.empty()) m_ts_data->m_machine_border = tmp[0];

    generate_contact_points();
    m_ts_data->layer_heights = plan_layer_heights();

    // Drop nodes to lower layers.
    m_object->print()->set_status(60, _u8L("Generating support"));
    drop_nodes();

    smooth_nodes();

    // Generate support areas.
    m_object->print()->set_status(65, _u8L("Generating support"));
    draw_circles();

    if (m_resolved_support_flow && m_raft_layers == 0 && m_support_params.base_fill_pattern != ipLightning &&
        m_support_params.base_fill_pattern_tree != ipLightning)
        m_areas.fold_thin_bed_base(*m_object, m_support_params.support_material_flow.nozzle_diameter(), top_z_distance, m_placed_obstacles);
    publish_areas();

    m_object->print()->set_status(70, _u8L("Generating support"));
    generate_toolpaths();

}

coordf_t TreeSupport::calc_branch_radius(coordf_t base_radius, size_t layers_to_top, size_t tip_layers, double diameter_angle_scale_factor)
{
    double radius;
    if (!is_slim) {
        if ((layers_to_top + 1) > tip_layers) {
            radius = base_radius + base_radius * (layers_to_top + 1) * diameter_angle_scale_factor;
        } else {
            radius = base_radius * (layers_to_top + 1) / tip_layers;
        }
    } else {
        if ((layers_to_top + 1) > tip_layers * 2) {
            radius = base_radius + base_radius * (layers_to_top + 1) * diameter_angle_scale_factor;
        } else {
            radius = base_radius * (layers_to_top + 1) / (tip_layers * 2);
        }
    }
    radius = std::clamp(radius, MIN_BRANCH_RADIUS, MAX_BRANCH_RADIUS);
    return radius;
}

coordf_t TreeSupport::calc_branch_radius(coordf_t base_radius, coordf_t mm_to_top, double diameter_angle_scale_factor)
{
    double   radius;
    coordf_t tip_height = base_radius; // this is a 45 degree tip
    if (mm_to_top > tip_height) {
        radius = base_radius + (mm_to_top - tip_height) * diameter_angle_scale_factor;
    } else {
        radius = mm_to_top; // this is a 45 degree tip
    }
    radius = std::clamp(radius, MIN_BRANCH_RADIUS, MAX_BRANCH_RADIUS);
    // if have interface layers, radius should be larger
    if (m_object_config->support_interface_top_layers.value > 0)
        radius = std::max(radius, base_radius);
    return radius;
}

coordf_t TreeSupport::calc_radius(coordf_t mm_to_top) { return calc_branch_radius(base_radius, mm_to_top, diameter_angle_scale_factor); }

coordf_t TreeSupport::get_radius(const SupportNode* node)
{
    if (node->radius == 0)
        node->radius = calc_radius(node->dist_mm_to_top);
    return node->radius;
}

ExPolygons TreeSupport::get_avoidance(coordf_t radius, size_t obj_layer_nr)
{
    return m_ts_data->get_avoidance(radius, obj_layer_nr);
}

ExPolygons TreeSupport::get_collision(coordf_t radius, size_t layer_nr)
{
    return m_ts_data->get_collision(radius, layer_nr);
}

ExPolygons TreeSupport::get_placeable_areas(coordf_t radius, size_t layer_nr)
{
    return shrink_ex(get_collision(0, layer_nr), scale_(radius));
}

Polygons TreeSupport::get_collision_polys(coordf_t radius, size_t layer_nr)
{
    ExPolygons expolys = m_ts_data->get_collision(radius, layer_nr);
    Polygons   polys;
    for (auto& expoly : expolys)
        for (int i = 0; i < expoly.num_contours(); i++)
            polys.emplace_back(std::move(expoly.contour_or_hole(i)));
    return polys;
}

ExPolygons avoid_object_remove_extra_small_parts(const ExPolygon& expoly, const ExPolygons& avoid_region)
{
    ExPolygons expolys_out;
    if (expoly.empty())
        return expolys_out;
    auto  clipped_avoid_region = ClipperUtils::clip_clipper_polygons_with_subject_bbox(avoid_region, get_extents(expoly));
    auto  expolys_avoid        = diff_ex(expoly, clipped_avoid_region);
    int   idx_max_area         = -1;
    float max_area             = 0;
    for (int i = 0; i < expolys_avoid.size(); ++i) {
        auto a = expolys_avoid[i].area();
        if (a > max_area) {
            max_area     = a;
            idx_max_area = i;
        }
    }
    if (idx_max_area >= 0)
        expolys_out.emplace_back(std::move(expolys_avoid[idx_max_area]));

    return expolys_out;
}

Polygons TreeSupport::get_trim_support_regions(const PrintObject& object,
                                               SupportLayer*      support_layer_ptr,
                                               const coordf_t     gap_extra_above,
                                               const coordf_t     gap_extra_below,
                                               const coordf_t     gap_xy)
{
    static const double sharp_tail_xy_gap = 0.2f;
    static const double no_overlap_xy_gap = 0.2f;
    double              gap_xy_scaled     = scale_(gap_xy);
    SupportLayer&       support_layer     = *support_layer_ptr;
    auto                m_print_config    = object.print()->config();

    size_t idx_object_layer_overlapping = size_t(-1);

    auto is_layers_overlap = [](const SupportLayer& support_layer, const Layer& object_layer, coordf_t bridging_height = 0.f) -> bool {
        if (std::abs(support_layer.print_z - object_layer.print_z) < EPSILON)
            return true;

        coordf_t object_lh = bridging_height > EPSILON ? bridging_height : object_layer.height;
        if (support_layer.print_z < object_layer.print_z && support_layer.print_z > object_layer.print_z - object_lh)
            return true;

        if (support_layer.print_z > object_layer.print_z && support_layer.bottom_z() < object_layer.print_z - EPSILON)
            return true;

        return false;
    };

    // Find the overlapping object layers including the extra above / below gap.
    coordf_t z_threshold         = support_layer.bottom_z() - gap_extra_below + EPSILON;
    idx_object_layer_overlapping = Layer::idx_higher_or_equal(object.layers().begin(), object.layers().end(), idx_object_layer_overlapping,
                                                              [z_threshold](const Layer* layer) { return layer->print_z >= z_threshold; });
    // Collect all the object layers intersecting with this layer.
    Polygons polygons_trimming;
    size_t   i = idx_object_layer_overlapping;
    for (; i < object.layers().size(); ++i) {
        const Layer& object_layer = *object.layers()[i];
        if (object_layer.bottom_z() > support_layer.print_z + gap_extra_above - EPSILON)
            break;

        bool is_overlap = is_layers_overlap(support_layer, object_layer);
        for (const ExPolygon& expoly : object_layer.lslices) {
            // BBS
            bool     is_sharptail    = !intersection_ex({expoly}, object_layer.sharp_tails).empty();
            coordf_t trimming_offset = is_sharptail ? scale_(sharp_tail_xy_gap) : is_overlap ? gap_xy_scaled : scale_(no_overlap_xy_gap);
            polygons_append(polygons_trimming, offset({expoly}, trimming_offset, SUPPORT_SURFACES_OFFSET_PARAMETERS));
        }
    }
    if (!m_slicing_params.soluble_interface && m_object_config->thick_bridges) {
        // Collect all bottom surfaces, which will be extruded with a bridging flow.
        for (; i < object.layers().size(); ++i) {
            const Layer& object_layer         = *object.layers()[i];
            bool         some_region_overlaps = false;
            for (LayerRegion* region : object_layer.regions()) {
                coordf_t bridging_height = region->region().bridging_height_avg(m_print_config);
                if (object_layer.print_z - bridging_height > support_layer.print_z + gap_extra_above - EPSILON)
                    break;
                some_region_overlaps = true;

                bool     is_overlap      = is_layers_overlap(support_layer, object_layer, bridging_height);
                coordf_t trimming_offset = is_overlap ? gap_xy_scaled : scale_(no_overlap_xy_gap);
                polygons_append(polygons_trimming, offset(region->fill_surfaces.filter_by_type(stBottomBridge), trimming_offset,
                                                          SUPPORT_SURFACES_OFFSET_PARAMETERS));
            }
            if (!some_region_overlaps)
                break;
        }
    }

    return polygons_trimming;
}

// The input and output geometry stay immutable throughout node preparation.
// Hashing only selects candidates; equality below confirms all ordered coordinates.
static uint64_t tree_node_overhang_hash(const ExPolygon& polygon, bool sharp_collision)
{
    uint64_t hash = 14695981039346656037ull;
    const auto add = [&hash](uint64_t value) { hash ^= value; hash *= 1099511628211ull; };
    const auto add_polygon = [&add](const Polygon& ring) {
        add(ring.points.size());
        for (const Point& point : ring.points) {
            add(uint64_t(int64_t(point.x())));
            add(uint64_t(int64_t(point.y())));
        }
    };
    add(sharp_collision);
    add(polygon.holes.size());
    add_polygon(polygon.contour);
    for (const Polygon& hole : polygon.holes)
        add_polygon(hole);
    return hash;
}

static bool tree_node_overhang_equal(const ExPolygon& lhs, const ExPolygon& rhs)
{
    if (lhs.contour.points != rhs.contour.points || lhs.holes.size() != rhs.holes.size())
        return false;
    for (size_t i = 0; i < lhs.holes.size(); ++i)
        if (lhs.holes[i].points != rhs.holes[i].points)
            return false;
    return true;
}

void TreeSupport::draw_circles()
{

    const PrintObjectConfig& config               = m_object->config();
    const Print*             print                = m_object->print();
    const bool record_receivers = !m_resolved_support_flow && print->should_collect_support_receiver_metadata();
    // Start a fresh set of generation facts before parallel area production.
    // Every worker owns one layer; unvisited/canceled layers stay incomplete
    // rather than inheriting a stale empty or previously valid cooling domain.
    for (SupportLayer* layer : m_object->support_layers())
        layer->tree_receiver_cooling_domain = TreeReceiverCoolingDomain{};
    bool                     has_brim             = print->has_brim();
    const size_t             bottom_gap_layers    = size_t(std::round(m_slicing_params.gap_object_support / m_slicing_params.layer_height));
    const coordf_t           branch_radius        = config.tree_support_branch_diameter.value / 2;
    const coordf_t           branch_radius_scaled = scale_(branch_radius);
    // Thicken the tree close to the build plate when automatic or multiple walls are enabled.
    const int                tree_wall_count = config.tree_support_wall_count_tree.value;
    // C3D uses 0 for the intelligent/automatic wall-count mode (BBL uses a negative value).
    const bool               bottom_expand_enabled = tree_wall_count == 0 || tree_wall_count > 1 || tree_wall_count < 0;
    bool                     on_buildplate_only   = m_object_config->support_on_build_plate_only.value;
    Polygon branch_circle; // Pre-generate a circle with correct diameter so that we don't have to recompute those (co)sines every time.

    const int CIRCLE_RESOLUTION = 25; // The number of vertices in each circle.
    for (int i = 0; i < CIRCLE_RESOLUTION; i++) 
    {
        double angle = (double) i / CIRCLE_RESOLUTION * TAU;
        branch_circle.append(Point(cos(angle) * branch_radius_scaled, sin(angle) * branch_radius_scaled));
    }

    // Performance optimization. Only generate lslices for brim and skirt.
    size_t             brim_skirt_layers = has_brim ? 1 : 0;
    const PrintConfig& print_config      = print->config();
    for (const PrintObject* object : print->objects()) 
    {
        size_t skirt_layers = print->has_infinite_skirt() ? object->layer_count() : std::min(size_t(print_config.skirt_height.value), object->layer_count());
        brim_skirt_layers   = std::max(brim_skirt_layers, skirt_layers);
    }

    // generate areas
    const size_t   top_interface_layers      = config.support_interface_top_layers.value;
    const size_t   bottom_interface_layers   = m_support_params.num_bottom_interface_layers;
    const bool     with_lightning_infill     = m_support_params.base_fill_pattern == ipLightning;
    coordf_t       support_extrusion_width   = m_support_params.support_extrusion_width;
    const coordf_t line_width_scaled         = scale_(support_extrusion_width);
    const float    tree_brim_width           = config.raft_first_layer_expansion.value;

    m_areas.layers.clear();
    m_areas.layers.reserve(m_object->support_layer_count());
    for (SupportLayer* support_layer : m_object->support_layers()) 
    {
        TreeSupportLayerAreas layer_areas;
        layer_areas.output_layer = support_layer;
        layer_areas.print_z      = support_layer->print_z;
        layer_areas.height       = support_layer->height;
        m_areas.layers.emplace_back(std::move(layer_areas));
    }

    if (m_object->support_layer_count() <= m_raft_layers)
        return;
    BOOST_LOG_TRIVIAL(info) << "draw_circles for object: " << m_object->model_object()->name;

    const std::string generating_tree_areas_text = _u8L("Generating tree support areas");
    constexpr int64_t progress_report_interval_ms = 5000;
    const auto now_ms = []() 
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::atomic<int64_t> next_progress_report_ms{now_ms()};
    const auto report_progress = [this, progress_report_interval_ms, &next_progress_report_ms, &now_ms](
                                     const std::string& phase, size_t completed, size_t total, bool force) {
        const int64_t current_ms = now_ms();
        if (force) {
            next_progress_report_ms.store(current_ms + progress_report_interval_ms, std::memory_order_relaxed);
        } else {
            int64_t next_ms = next_progress_report_ms.load(std::memory_order_relaxed);
            if (current_ms < next_ms ||
                !next_progress_report_ms.compare_exchange_strong(
                    next_ms, current_ms + progress_report_interval_ms, std::memory_order_relaxed))
                return;
        }
        const size_t percent_hundredths =
            total == 0 || completed >= total ? 10000 : completed * 10000 / total;
        const size_t decimal = percent_hundredths % 100;
        const std::string percent = std::to_string(percent_hundredths / 100) + "." +
                                    (decimal < 10 ? "0" : "") + std::to_string(decimal) + "%";
        const std::string message = !phase.empty() && phase.back() == ')' ?
                                        phase.substr(0, phase.size() - 1) + ", " + percent + ")" :
                                        phase + ": " + percent;
        m_object->print()->set_status(65, message);
        BOOST_LOG_TRIVIAL(info) << message;
    };
    const std::string generating_layers_text = generating_tree_areas_text + " (1/2)";
    const size_t total_area_layers = m_ts_data->layer_heights.size();
    std::atomic<size_t> completed_area_layers{0};
    const auto complete_area_layer = [&]() 
    {
        const size_t completed = completed_area_layers.fetch_add(1, std::memory_order_relaxed) + 1;
        report_progress(generating_layers_text, completed, total_area_layers, false);
    };
    report_progress(generating_layers_text, 0, total_area_layers, true);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_ts_data->layer_heights.size(), 1), [&](const tbb::blocked_range<size_t>& range)
    {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
                if (print->canceled())
                    break;

                const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
                const size_t                     support_layer_id = layer_nr + m_raft_layers;
                TreeSupportLayerAreas& layer_areas = m_areas.layers[support_layer_id];
                assert(layer_areas.output_layer != nullptr);
                if (layer_areas.output_layer == nullptr) {
                    complete_area_layer();
                    continue;
                }

                layer_areas.print_z                    = m_ts_data->layer_heights[layer_nr].print_z;
                layer_areas.height                     = m_ts_data->layer_heights[layer_nr].height;
                size_t       obj_layer_nr              = m_ts_data->layer_heights[layer_nr].obj_layer_nr;
                const size_t long_bridge_roof_layer_nr = obj_layer_nr + 1;
                const bool   has_long_bridge_roof      = top_interface_layers > 0 &&
                                                  long_bridge_roof_layer_nr < long_bridge_roofs_by_layer.size() &&
                                                  !long_bridge_roofs_by_layer[long_bridge_roof_layer_nr].empty();
                if (layer_areas.height < EPSILON) {
                    complete_area_layer();
                    continue;
                }

                HybridCrossRegions cross_regions(m_support_params.support_style, m_object_config->tree_hybrid_cross_height.value,
                                                 layer_areas.print_z);
                std::vector<TreeNodeType> base_areas_types;
                ExPolygons&               base_areas             = layer_areas.base_areas;
                ExPolygons&               roof_areas             = layer_areas.roof_areas;
                ExPolygons&               roof_1st_layer         = layer_areas.roof_1st_layer;
                ExPolygons&               floor_areas            = layer_areas.floor_areas;
                ExPolygons&               roof_gap_areas         = layer_areas.roof_gap_areas;
                coordf_t                  max_layers_above_base  = 0;
                coordf_t                  max_layers_above_roof  = 0;
                coordf_t                  max_layers_above_roof1 = 0;
                int                       interface_id           = 0;
                bool                      has_circle_node        = false;
                ExPolygons                model_landing_base_areas;
                ExPolygons                collision_sharp_tails;
                ExPolygons                collision_base;
                auto                      get_collision = [&](bool sharp_tail) -> ExPolygons& {
                    ExPolygons& collision = sharp_tail ? collision_sharp_tails : collision_base;
                    if (collision.empty()) {
                        const double gap = sharp_tail ? top_z_distance :
                            (obj_layer_nr == 0 ? config.support_object_first_layer_gap.value : m_ts_data->m_xy_distance);
                        collision = offset_ex(m_ts_data->m_layer_outlines[obj_layer_nr], scale_(gap));
                        // Independent support layers are indexed by their midpoint.
                        // Include neighbors from the rest of the deposited Z span.
                        if (!m_placed_obstacles.empty() && m_support_params.independent_layer_height) {
                            const double bottom = layer_areas.print_z - layer_areas.height;
                            size_t first = obj_layer_nr;
                            while (first > 0 && m_object->get_layer(first - 1)->print_z > bottom + EPSILON)
                                --first;
                            for (size_t i = first; i < m_placed_obstacles.size() &&
                                 m_object->get_layer(i)->bottom_z() < layer_areas.print_z - EPSILON; ++i)
                                if (i != obj_layer_nr && !m_placed_obstacles[i].empty())
                                    collision = union_ex(collision, offset_ex(m_placed_obstacles[i], scale_(gap)));
                        }
                        // the top layers may be too close to interface with adaptive layer heights and very small overhang angle
                        if (top_z_distance > EPSILON) {
                            float accum_height = 0;
                            for (size_t layer_id = obj_layer_nr + 1;
                                 layer_id < m_ts_data->m_layer_outlines.size() && (accum_height += m_object->get_layer(layer_id)->height) &&
                                 accum_height <= top_z_distance;
                                 layer_id++) {
                                collision = union_ex(collision, offset_ex(m_ts_data->m_layer_outlines[layer_id], scale_(top_z_distance)));
                            }
                        }
                    }
                    return collision;
                };

                if (curr_layer_nodes.empty() && !has_long_bridge_roof) {
                    // A fully inspected empty node list is a known empty cooling domain.
                    layer_areas.output_layer->tree_receiver_cooling_domain.complete = record_receivers && !print->canceled();
                    layer_areas.print_z = 0.0;
                    layer_areas.height  = 0.0;
                    continue;
                }

                BOOST_LOG_TRIVIAL(debug) << "circles at layer " << layer_nr << " contact nodes size=" << curr_layer_nodes.size();
                // Draw the support areas and add the roofs appropriately to the support roof instead of normal areas.
                layer_areas.support_islands.reserve(curr_layer_nodes.size());
                ExPolygons area_poly;       // the polygon node area which will be printed as normal support
                ExPolygons extra_wall_area; // where nodes would have extra walls
                ExPolygons cooldown_area;
                struct PreparedNodeArea
                {
                    const SupportNode *node;
                    ExPolygons        area;
                    size_t            supplement_begin;
                    size_t            supplement_count;
                };
                std::vector<PreparedNodeArea> prepared_node_areas;
                prepared_node_areas.reserve(curr_layer_nodes.size());
                struct PreparedOverhangGeometry {
                    const SupportNode* source;
                    size_t prepared_index;
                    bool sharp_collision;
                };
                // Store indices, not extra geometry copies. Keep this cache local to
                // the layer so collision geometry and all offset parameters are fixed.
                std::unordered_map<uint64_t, std::vector<PreparedOverhangGeometry>> prepared_overhangs;

                // Prepare node geometry serially. This preserves the existing
                // accumulation order and leaves only the independent first-layer
                // safe offsets for the parallel phase below.
                for (const SupportNode* p_node : curr_layer_nodes) {
                    if (print->canceled())
                        break;

                    const SupportNode& node = *p_node;
                    ExPolygons         area;
                    size_t supplement_begin = 0, supplement_count = 0;
                    // Generate directly from overhang polygon if one of the following is true:
                    // 1) node is a normal part of hybrid support
                    // 2) node is virtual
                    if (node.type == ePolygon || (node.distance_to_top < 0 && !node.is_sharp_tail)) {
                        //    if (node.overhang.contour.size() > 100 || node.overhang.holes.size()>1)
                        //        area.emplace_back(node.overhang);
                        //    else {
                        //        area = offset_ex({ node.overhang }, scale_(m_ts_data->m_xy_distance));
                        //}
                        const bool sharp_collision = node.is_sharp_tail && node.distance_to_top <= 0;
                        auto& candidates = prepared_overhangs[tree_node_overhang_hash(node.overhang, sharp_collision)];
                        const auto existing = std::find_if(candidates.begin(), candidates.end(),
                            [&](const PreparedOverhangGeometry& candidate) {
                                return candidate.sharp_collision == sharp_collision &&
                                       tree_node_overhang_equal(candidate.source->overhang, node.overhang);
                            });
                        if (existing != candidates.end()) {
                            area = prepared_node_areas[existing->prepared_index].area;
                        } else {
                            area = offset_ex({node.overhang}, scale_(m_ts_data->m_xy_distance));
                            area = diff_clipped(area, get_collision(sharp_collision));
                            candidates.push_back({p_node, prepared_node_areas.size(), sharp_collision});
                        }
                        if (node.type == ePolygon) {
                            append(area_poly, area);
                            if (node.need_extra_wall)
                                append(extra_wall_area, area);
                        }
                    } else {
                        Polygon circle(branch_circle);
                        const double node_radius = get_radius(p_node);
                        double       scale       = node_radius / branch_radius;
                        double  moveX = node.movement.x() / (scale * branch_radius_scaled);
                        double  moveY = node.movement.y() / (scale * branch_radius_scaled);
                        // BOOST_LOG_TRIVIAL(debug) << format("scale,moveX,moveY: %.3f,%.3f,%.3f", scale, moveX, moveY);

                        if (std::abs(moveX) > 0.001 &&
                            std::abs(moveY) > 0.001) { // draw ellipse along movement direction
                            const double vsize_inv     = 0.5 / (0.01 + std::sqrt(moveX * moveX + moveY * moveY));
                            double       matrix[2 * 2] = {
                                scale * (1 + moveX * moveX * vsize_inv),
                                scale * (0 + moveX * moveY * vsize_inv),
                                scale * (0 + moveX * moveY * vsize_inv),
                                scale * (1 + moveY * moveY * vsize_inv),
                            };
                            int i = 0;
                            for (auto vertex : branch_circle.points) {
                                vertex             = Point(matrix[0] * vertex.x() + matrix[1] * vertex.y(),
                                                           matrix[2] * vertex.x() + matrix[3] * vertex.y());
                                circle.points[i++] = node.position + vertex;
                            }
                        } else {
                            for (int i = 0; i < circle.points.size(); i++) {
                                circle.points[i] = circle.points[i] * scale + node.position;
                            }
                        }
                        area = avoid_object_remove_extra_small_parts(ExPolygon(circle),
                                                                     get_collision(node.is_sharp_tail && node.distance_to_top <= 0));
                        // area = diff_clipped({ ExPolygon(circle) }, get_collision(node.is_sharp_tail && node.distance_to_top <= 0));

                        if (!area.empty())
                            has_circle_node = true;
                        if (node.need_extra_wall ||
                            (bottom_expand_enabled && node.print_z < DO_NOT_MOVER_UNDER_MM &&
                             node.dist_mm_to_top > DO_NOT_MOVER_UNDER_MM))
                            append(extra_wall_area, area);
                        if (node.overhang_degree >= 2)
                            append(cooldown_area, area);

                        // Merge the original overhang into the area to ensure continuity of the transition layer
                        // and support surface. This applies to both buildplate-only and normal modes.
                        // Since nodes have already been pruned in drop_nodes(), only nodes with valid tree support
                        // paths remain in contact_nodes, so it's safe to merge their overhang areas.
                        if (top_interface_layers > 0 &&
                            (node.support_roof_layers_below > 1 || (node.support_roof_layers_below >= 0 && !node.is_sharp_tail)))
                        {
                            ExPolygons overhang_expanded;
                            if (node.overhang.contour.size() > 100 || node.overhang.holes.size() > 1)
                                overhang_expanded.emplace_back(node.overhang);
                            else {
                                overhang_expanded = offset_ex({node.overhang}, scale_(m_ts_data->m_xy_distance));
                            }
                            supplement_begin = area.size();
                            supplement_count = overhang_expanded.size();
                            append(area, overhang_expanded);
                        }
                    }
                    prepared_node_areas.push_back({p_node, std::move(area), supplement_begin, supplement_count});
                }

                if (layer_nr == 0 && m_raft_layers == 0 && !prepared_node_areas.empty()) {
                    const coord_t     brim_width     = scale_(tree_brim_width >= 0. ? tree_brim_width : 0.);
                    const ExPolygons &brim_collision = get_collision(false);
                    tbb::parallel_for(
                        tbb::blocked_range<size_t>(0, prepared_node_areas.size(), 1),
                        [&](const tbb::blocked_range<size_t> &range) {
                            for (size_t node_index = range.begin(); node_index < range.end(); ++node_index) {
                                prepared_node_areas[node_index].area =
                                    safe_offset_inc(prepared_node_areas[node_index].area, brim_width, brim_collision,
                                                    scale_(MIN_BRANCH_RADIUS * 0.5), 0, 1);
                            }
                        },
                        tbb::simple_partitioner());
                }

                using SupplementIndex = std::unordered_map<uint64_t, std::vector<size_t>>;
                SupplementIndex roof_supplements, first_roof_supplements;
                const auto append_roof_area = [&](ExPolygons& destination, const PreparedNodeArea& prepared,
                                                  SupplementIndex& seen) {
                    // First-layer safe_offset_inc may change polygon counts and ordering,
                    // so the pre-offset supplement spans must not be used there.
                    if (layer_nr == 0 && m_raft_layers == 0) {
                        append(destination, prepared.area);
                        return;
                    }
                    for (size_t i = 0; i < prepared.area.size(); ++i) {
                        const ExPolygon& polygon = prepared.area[i];
                        if (i >= prepared.supplement_begin &&
                            i - prepared.supplement_begin < prepared.supplement_count) {
                            // Only supplemental overhang geometry is eligible. Never
                            // drop a node's own circular area or canonicalize its vertices.
                            auto& candidates = seen[tree_node_overhang_hash(polygon, false)];
                            if (std::any_of(candidates.begin(), candidates.end(), [&](size_t index) {
                                    return tree_node_overhang_equal(destination[index], polygon);
                                }))
                                continue;
                            candidates.push_back(destination.size());
                        }
                        destination.emplace_back(polygon);
                    }
                };

                // Apply the prepared results in the original node order so the
                // downstream geometry and metadata keep their existing order.
                for (PreparedNodeArea &prepared_node_area : prepared_node_areas) {
                    if (print->canceled())
                        break;

                    const SupportNode &node = *prepared_node_area.node;
                    ExPolygons        &area = prepared_node_area.area;
                    if (obj_layer_nr > 0 && node.distance_to_top < 0)
                        append(roof_gap_areas, area);
                    else if (m_support_params.num_top_interface_layers > 0 && obj_layer_nr > 0 &&
                             (node.support_roof_layers_below == 0 || node.support_roof_layers_below == 1) &&
                             node.distance_to_top >= m_support_params.num_top_interface_layers) {
                        append_roof_area(roof_1st_layer, prepared_node_area, first_roof_supplements);
                        max_layers_above_roof1 = std::max(max_layers_above_roof1, node.dist_mm_to_top);
                    } else if (m_support_params.num_top_interface_layers > 0 && obj_layer_nr > 0 && node.support_roof_layers_below > 0) {
                        append_roof_area(roof_areas, prepared_node_area, roof_supplements);
                        max_layers_above_roof = std::max(max_layers_above_roof, node.dist_mm_to_top);
                        interface_id          = node.obj_layer_nr % top_interface_layers;
                    } else {
                        append(base_areas, area);
                        if (!node.to_buildplate)
                            append(model_landing_base_areas, area);
                        if (node.type == ePolygon)
                            cross_regions.add(area, node.dist_mm_to_top);
                        base_areas_types.push_back(node.type);
                        max_layers_above_base = std::max(max_layers_above_base, node.dist_mm_to_top);
                    }
                }

                // Preserve ALL original cooling-node regions before final
                // Base/Roof Boolean partitioning, merging or hole processing.
                // The existing need_cooling test below deliberately keeps its
                // original input and behavior. This separate union is proof
                // input only: it does not change any printable area or path.
                // An empty union is meaningful only after the complete node
                // pass; a canceled prefix must remain unknown to receivers.
                if (record_receivers) {
                    layer_areas.output_layer->tree_receiver_cooling_domain.regions = union_ex(cooldown_area);
                    layer_areas.output_layer->tree_receiver_cooling_domain.complete = !print->canceled();
                }

                ExPolygons _base_areas = base_areas;

                // m_object->print()->set_status(65, (boost::format( _u8L("Support: generate polygons at layer %d")) % layer_nr).str());

                // join roof segments
                ExPolygons joined_roof_areas =
                    offset2_ex(roof_areas, line_width_scaled, -line_width_scaled);

                roof_areas = diff_clipped(joined_roof_areas, get_collision(false));

                roof_areas = intersection_ex(roof_areas, m_machine_border);

                ExPolygons joined_first_roof =
                    offset2_ex(roof_1st_layer, line_width_scaled, -line_width_scaled);

                roof_1st_layer = diff_clipped(joined_first_roof, get_collision(false));

                if (has_long_bridge_roof) {
                    ExPolygons long_bridge_roofs = diff_clipped(long_bridge_roofs_by_layer[long_bridge_roof_layer_nr], get_collision(false));
                    append(roof_areas, intersection_ex(long_bridge_roofs, m_machine_border));
                    max_layers_above_roof = std::max(max_layers_above_roof, m_ts_data->layer_heights[layer_nr].height);
                    interface_id          = int(long_bridge_roof_layer_nr % std::max<size_t>(top_interface_layers, 1));
                }

                // roof_1st_layer and roof_areas may intersect, so need to subtract roof_areas from roof_1st_layer
                roof_1st_layer = diff_ex(roof_1st_layer,
                                         ClipperUtils::clip_clipper_polygons_with_subject_bbox(roof_areas, get_extents(roof_1st_layer)));
                roof_1st_layer = intersection_ex(roof_1st_layer, m_machine_border);

                ExPolygons roofs;
                append(roofs, roof_1st_layer);
                append(roofs, roof_areas);
                append(roofs, roof_gap_areas);

                // slightly slow down the slicing speed
                if (!m_placed_obstacles.empty() && m_support_params.independent_layer_height)
                    base_areas = diff_ex_2(base_areas, get_collision(false));
                else
                    base_areas = diff_ex_2(base_areas, collision_base.empty() ? m_ts_data->get_collision(0, obj_layer_nr) : collision_base);

                base_areas = diff_ex(base_areas, ClipperUtils::clip_clipper_polygons_with_subject_bbox(roofs, get_extents(base_areas)));
                base_areas = intersection_ex(base_areas, m_machine_border);

                // Keep the gap free of all extrusions, including when bottom interfaces are disabled.
                for (size_t i = 1; i <= std::min(bottom_gap_layers, obj_layer_nr) && !base_areas.empty(); ++i)
                    base_areas = diff_ex(base_areas, m_object->get_layer(obj_layer_nr - i)->lslices);

                // Count actual support layers, then map the window to object slices. A single
                // independent support layer may span more than one model layer.
                if (!on_buildplate_only && bottom_interface_layers > 0 && obj_layer_nr > bottom_gap_layers && !base_areas.empty()) {
                    const size_t first = layer_nr > bottom_interface_layers ? layer_nr - bottom_interface_layers : 0;
                    const size_t first_obj = m_ts_data->layer_heights[first].obj_layer_nr;
                    const size_t begin = first_obj > bottom_gap_layers ? first_obj - bottom_gap_layers : 0;
                    const size_t end = obj_layer_nr - bottom_gap_layers;
                    ExPolygons landing;
                    for (size_t i = begin; i < end; ++i)
                        append(landing, m_object->get_layer(i)->lslices);
                    floor_areas = intersection_ex(base_areas, landing);
                    if (!floor_areas.empty())
                        base_areas = diff_ex(base_areas, floor_areas);
                }
                std::vector<TreeNodeType> base_areas_types_new;
                if (_base_areas.size() == base_areas_types.size()) {
                    base_areas_types_new.resize(layer_areas.base_areas.size(), TreeNodeType::eCircle);
                    for (int i = 0; i < layer_areas.base_areas.size(); i++) {
                        for (int j = 0; j < _base_areas.size(); j++) {
                            // Propagate the tag, not a geometric shape classification.
                            if (base_areas_types[j] == TreeNodeType::ePolygon &&
                                layer_areas.base_areas[i].overlaps(_base_areas[j])) {
                                base_areas_types_new[i] = TreeNodeType::ePolygon;
                                break;
                            }
                        }
                    }
                }

                int   cnt         = 0;
                bool  _bdiff      = layer_areas.base_areas.size() == base_areas_types_new.size();
                auto& areas = layer_areas.areas;
                for (size_t area_index = 0; area_index < layer_areas.base_areas.size(); ++area_index) {
                    const ExPolygon& expoly = layer_areas.base_areas[area_index];
                    if (_bdiff)
                        areas.emplace_back(area_index, TreeSupportAreaType::Base, max_layers_above_base, base_areas_types_new[cnt]);
                    else
                        areas.emplace_back(area_index, TreeSupportAreaType::Base, max_layers_above_base);
                    cnt++;

                    areas.back().need_infill     = overlaps({expoly}, area_poly);
                    areas.back().cross_infill    = areas.back().need_infill && cross_regions.covers(expoly);
                    bool need_extra_wall               = overlaps({expoly}, extra_wall_area);
                    areas.back().receiver_structural_obligation = need_extra_wall;
                    areas.back().need_extra_wall = need_extra_wall && !areas.back().need_infill;
                    areas.back().need_cooling    = overlaps({expoly}, cooldown_area);
                }
                for (size_t area_index = 0; area_index < layer_areas.roof_areas.size(); ++area_index) {
                    areas.emplace_back(area_index, TreeSupportAreaType::Roof, max_layers_above_roof);
                    areas.back().interface_id = interface_id;
                }
                for (size_t area_index = 0; area_index < layer_areas.floor_areas.size(); ++area_index)
                    areas.emplace_back(area_index, TreeSupportAreaType::Floor, 10000);
                for (size_t area_index = 0; area_index < layer_areas.roof_1st_layer.size(); ++area_index)
                    areas.emplace_back(area_index, TreeSupportAreaType::RoofFirst, max_layers_above_roof1);

                for (const auto& area : areas) {
                    ExPolygon& expoly = area_geometry(layer_areas, area);
                    expoly.holes.erase(std::remove_if(expoly.holes.begin(), expoly.holes.end(),
                                                      [](auto& hole) {
                                                          auto bbox_size = get_extents(hole).size();
                                                          return bbox_size[0] < scale_(2) && bbox_size[1] < scale_(2);
                                                      }),
                                       expoly.holes.end());

                    if (layer_nr < brim_skirt_layers)
                        layer_areas.support_islands.emplace_back(expoly);
                }

                layer_areas.support_islands = std::move(union_ex(layer_areas.support_islands));
                layer_areas.has_output_slices = true;
                complete_area_layer();
            }
    },tbb::simple_partitioner());

    report_progress(generating_layers_text, total_area_layers, total_area_layers, true);

    // Remove unsupported final areas before lightning and later passes consume them.
    prune_floating_supports();

    if (with_lightning_infill) {
        const std::string optimizing_layers_text = generating_tree_areas_text + " (2/2)";
        const size_t total_optimization_layers = contact_nodes.size() > 1 ? contact_nodes.size() - 1 : 0;
        report_progress(optimizing_layers_text, 0, total_optimization_layers, true);
        std::vector<Polygons> contours;
        std::vector<Polygons> overhangs;
        for (int layer_nr = 1; layer_nr < contact_nodes.size(); layer_nr++) {
            report_progress(optimizing_layers_text, size_t(layer_nr - 1), total_optimization_layers, false);
            if (print->canceled())
                break;
            const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
            const size_t                     support_layer_id = layer_nr + m_raft_layers;
            TreeSupportLayerAreas& layer_areas = m_areas.layers[support_layer_id];
            assert(layer_areas.output_layer != nullptr);
            if (layer_areas.output_layer == nullptr)
                continue;

            // skip if current layer has no points. This fixes potential crash in get_collision (see jira BBL001-355)
            if (curr_layer_nodes.empty())
                continue;
            if (layer_areas.height < EPSILON)
                continue;
            if (layer_areas.areas.empty())
                continue;

            ExPolygons& base_areas = layer_areas.base_areas;

            int layer_nr_lower = layer_nr - 1;
            for (; layer_nr_lower >= 0; --layer_nr_lower) {
                if (!m_areas.layers[layer_nr_lower + m_raft_layers].areas.empty())
                    break;
            }
            if (layer_nr_lower <= 0)
                continue;

            TreeSupportLayerAreas& lower_layer_areas = m_areas.layers[layer_nr_lower + m_raft_layers];
            ExPolygons& base_areas_lower = lower_layer_areas.base_areas;

            ExPolygons overhang = diff_ex(offset_ex_2(base_areas_lower, -2.5 * line_width_scaled), base_areas);
            for (auto it = overhang.begin(); it != overhang.end();) {
                it->remove_colinear_points();
                if (it->empty())
                    it = overhang.erase(it);
                else
                    ++it;
            }

            overhangs.emplace_back(to_polygons(overhang));
            contours.emplace_back(to_polygons(base_areas_lower));
            printZ_to_lightninglayer[lower_layer_areas.print_z] = overhangs.size() - 1;

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
            if (!overhang.empty() && !base_areas_lower.empty()) {
                std::string fname = debug_out_path("lightning_%d_%.2f.svg", layer_nr, layer_areas.print_z);
                SVG::export_expolygons(fname, {{base_areas_lower, {"base_areas_lower", "red", 0.5}}, {overhang, {"overhang", "blue", 0.5}}});
            }
#endif
        }

        auto     m_support_material_flow = support_material_flow(m_object, m_slicing_params.layer_height);
        coordf_t support_spacing         = m_object_config->support_base_pattern_spacing.value + m_support_material_flow.spacing();
        coordf_t support_density         = std::min(1., m_support_material_flow.spacing() / support_spacing *
                                                            2); // for lightning infill the density is defined differently, so need to double it
        generator = std::make_unique<FillLightning::Generator>(m_object, contours, overhangs, []() {}, support_density);
        report_progress(optimizing_layers_text, total_optimization_layers, total_optimization_layers, true);
    }

    else if (!with_infill) {
        const std::string optimizing_layers_text = generating_tree_areas_text + " (2/2)";
        const size_t total_optimization_layers = contact_nodes.size() > 1 ? contact_nodes.size() - 1 : 0;
        report_progress(optimizing_layers_text, 0, total_optimization_layers, true);
        // move the holes to contour so they can be well supported

        // check if poly's contour intersects with expoly's contour
        auto intersects_contour = [](Polygon poly, ExPolygon expoly, Point& pt_on_poly, Point& pt_on_expoly, Point& pt_far_on_poly,
                                     float dist_thresh = 0.01) {
            Polylines pl_out = intersection_pl(to_polylines(expoly), ExPolygon(poly));
            if (pl_out.empty())
                return false;
            float min_dist = std::numeric_limits<float>::max();
            float max_dist = 0;
            for (auto from : poly.points) {
                for (int i = 0; i < expoly.num_contours(); i++) {
                    const Point* candidate = expoly.contour_or_hole(i).closest_point(from);
                    double       dist2     = vsize2_with_unscale(*candidate - from);
                    if (dist2 < min_dist) {
                        min_dist     = dist2;
                        pt_on_poly   = from;
                        pt_on_expoly = *candidate;
                    }
                    if (dist2 > max_dist) {
                        max_dist       = dist2;
                        pt_far_on_poly = from;
                    }
                    if (dist2 < dist_thresh) {
                        return true;
                    }
                }
            }
            return false;
        };

        // polygon pointer: depth, direction, farPoint
        std::map<const Polygon*, std::tuple<int, Point, Point>> holePropagationInfos;
        for (int layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) {
            report_progress(optimizing_layers_text, total_optimization_layers - size_t(layer_nr),
                            total_optimization_layers, false);
            if (print->canceled())
                break;
            // m_object->print()->set_status(66, (boost::format(_u8L("Support: fix holes at layer %d")) % layer_nr).str());

            const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
            const size_t                     support_layer_id = layer_nr + m_raft_layers;
            TreeSupportLayerAreas& layer_areas = m_areas.layers[support_layer_id];
            assert(layer_areas.output_layer != nullptr);
            if (layer_areas.output_layer == nullptr)
                continue;

            // skip if current layer has no points. This fixes potential crash in get_collision (see jira BBL001-355)
            if (curr_layer_nodes.empty())
                continue;
            if (layer_areas.height < EPSILON)
                continue;
            if (layer_areas.areas.empty())
                continue;

            int layer_nr_lower = layer_nr - 1;
            for (; layer_nr_lower >= 0; --layer_nr_lower) {
                if (!m_areas.layers[layer_nr_lower + m_raft_layers].areas.empty())
                    break;
            }
            if (layer_nr_lower < 0)
                continue;
            TreeSupportLayerAreas& lower_layer_areas = m_areas.layers[layer_nr_lower + m_raft_layers];

            for (const TreeSupportArea& area : layer_areas.areas) {
                if (area.type != TreeSupportAreaType::Base)
                    continue;
                const ExPolygon& area_geometry_ref = area_geometry(layer_areas, area);
                for (const auto& hole : area_geometry_ref.holes) {
                    // auto hole_bbox = get_extents(hole).polygon();
                    for (TreeSupportArea& lower_area : lower_layer_areas.areas) {
                        ExPolygon& base_area_lower = area_geometry(lower_layer_areas, lower_area);
                        Point pt_on_poly, pt_on_expoly, pt_far_on_poly;
                        // if a hole doesn't intersect with lower layer's contours, add a hole to lower layer and move it slightly to the contour
                        if (base_area_lower.contour.contains(hole.points.front()) &&
                            !intersects_contour(hole, base_area_lower, pt_on_poly, pt_on_expoly, pt_far_on_poly,
                                                0.01 + unscale_(line_width_scaled) * (area.need_extra_wall ? 2. : 0.5))) {
                            Polygon hole_lower = hole;
                            Point   direction  = normal(pt_on_expoly - pt_on_poly, line_width_scaled / 2);
                            hole_lower.translate(direction);
                            // note to expand a hole, we need to do negative offset
                            auto hole_expanded = offset(hole_lower, -line_width_scaled / 4, ClipperLib::JoinType::jtSquare);
                            if (!hole_expanded.empty()) {
                                base_area_lower.holes.push_back(std::move(hole_expanded[0]));
                                holePropagationInfos.insert({&base_area_lower.holes.back(), {25, direction, pt_far_on_poly}});
                            }
                            break;
                        } else if (holePropagationInfos.find(&hole) != holePropagationInfos.end() &&
                                   std::get<0>(holePropagationInfos[&hole]) > 0 &&
                                   base_area_lower.contour.contains(std::get<2>(holePropagationInfos[&hole]))) {
                            // after the hole connects to contour, shrink it gradually until it vanishes while moving it outwards. The
                            // moving direction is defined in the previous step
                            Polygon hole_lower = hole;
                            auto&&  direction  = std::get<1>(holePropagationInfos[&hole]);
                            hole_lower.translate(direction);
                            // note to shrink a hole, we need to do positive offset
                            auto  hole_expanded = offset(hole_lower, line_width_scaled / 2, ClipperLib::JoinType::jtSquare);
                            Point farPoint      = std::get<2>(holePropagationInfos[&hole]) + direction * 2;
                            if (!hole_expanded.empty()) {
                                base_area_lower.holes.push_back(std::move(hole_expanded[0]));
                                holePropagationInfos.insert(
                                    {&base_area_lower.holes.back(), {std::get<0>(holePropagationInfos[&hole]) - 1, direction, farPoint}});
                            }
                            break;
                        }
                    }
                    {
                        // if roof1 interface is inside a hole, need to expand the interface
                        for (auto& roof1 : layer_areas.roof_1st_layer) {
                            // if (hole.contains(roof1.contour.points.front()) && hole.contains(roof1.contour.bounding_box().center()))
                            bool is_inside_hole = std::all_of(roof1.contour.points.begin(), roof1.contour.points.end(),
                                                              [&hole](Point& pt) { return hole.contains(pt); });
                            if (is_inside_hole) {
                                Polygon hole_reoriented = hole;
                                if (roof1.contour.is_counter_clockwise())
                                    hole_reoriented.make_counter_clockwise();
                                else if (roof1.contour.is_clockwise())
                                    hole_reoriented.make_clockwise();
                                auto tmp = union_({roof1.contour, hole_reoriented});
                                if (!tmp.empty())
                                    roof1.contour = tmp[0];

                                // make sure 1) roof1 and object 2) roof1 and roof, won't intersect
                                // Keep the existing area slot while updating its geometry.
                                auto tmp1 = diff_ex(roof1, get_collision(0, m_ts_data->layer_heights[layer_nr].obj_layer_nr));
                                tmp1      = diff_ex(tmp1, layer_areas.roof_areas);
                                if (!tmp1.empty()) {
                                    roof1.contour = std::move(tmp1[0].contour);
                                    roof1.holes   = std::move(tmp1[0].holes);
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
        report_progress(optimizing_layers_text, total_optimization_layers, total_optimization_layers, true);
    }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    for (int layer_nr = m_object->support_layer_count() - 1; layer_nr >= 0; layer_nr--) {
        TreeSupportLayerAreas& layer_areas = m_areas.layers[layer_nr + m_raft_layers];
        ExPolygons& base_areas = layer_areas.base_areas;
        ExPolygons& roof_areas = layer_areas.roof_areas;
        ExPolygons& roof_1st_layer = layer_areas.roof_1st_layer;
        ExPolygons    roofs          = roof_areas;
        append(roofs, roof_1st_layer);
        if (base_areas.empty() && roof_areas.empty() && roof_1st_layer.empty())
            continue;
        draw_contours_and_nodes_to_svg(debug_out_path("circles_%d_%.2f.svg", layer_nr, layer_areas.print_z), base_areas, roofs,
                                       layer_areas.support_islands, {}, {}, {"base", "roof", "lslices"}, {"blue", "red", "black"});
    }
#endif // SUPPORT_TREE_DEBUG_TO_SVG
}

void TreeSupport::publish_areas()
{
    assert(m_areas.layers.size() == m_object->support_layer_count());

    for (TreeSupportLayerAreas& layer_areas : m_areas.layers) 
    {
        SupportLayer* output_layer = layer_areas.output_layer;
        assert(output_layer != nullptr);
        if (output_layer == nullptr)
            continue;

        output_layer->print_z = layer_areas.print_z;
        output_layer->height  = layer_areas.height;

        if (!layer_areas.has_output_slices)
            continue;

        output_layer->support_islands = std::move(layer_areas.support_islands);
        output_layer->lslices         = output_layer->support_islands;
        output_layer->lslices_bboxes.clear();
        output_layer->lslices_bboxes.reserve(output_layer->support_islands.size());
        for (const ExPolygon& expoly : output_layer->support_islands)
            output_layer->lslices_bboxes.emplace_back(get_extents(expoly));
        output_layer->backup_untyped_slices();
    }

    auto areas_iter = std::remove_if(m_areas.layers.begin() + m_raft_layers, m_areas.layers.end(), [](const TreeSupportLayerAreas& layer_areas) { return layer_areas.height < EPSILON; });
    m_areas.layers.erase(areas_iter, m_areas.layers.end());

    SupportLayerPtrs& support_layers = m_object->support_layers();
    auto layer_iter = std::remove_if(support_layers.begin() + m_raft_layers, support_layers.end(),[](const SupportLayer* layer) { return layer->height < EPSILON; });
    support_layers.erase(layer_iter, support_layers.end());

    assert(m_areas.layers.size() == support_layers.size());
    for (size_t layer_id = 0; layer_id < support_layers.size(); ++layer_id) 
    {
        support_layers[layer_id]->upper_layer = layer_id + 1 < support_layers.size() ? support_layers[layer_id + 1] : nullptr;
        support_layers[layer_id]->lower_layer = layer_id > 0 ? support_layers[layer_id - 1] : nullptr;
    }
}

// Fraction of a region carried by support below or by the model.
static double carried_area_ratio(const ExPolygons& carrier, const std::vector<BoundingBox>& carrier_bboxes, const ExPolygon& region)
{
    const double region_area = region.area();
    if (region_area <= 0.) return 0.;
    const BoundingBox region_bbox = get_extents(region);
    Polygons near_carrier;
    for (size_t i = 0; i < carrier.size(); ++i)
        if (carrier_bboxes[i].overlap(region_bbox))
            append(near_carrier, ClipperUtils::clip_clipper_polygons_with_subject_bbox(carrier[i], region_bbox));
    if (near_carrier.empty()) return 0.;
    double carried_area = 0.;
    for (const ExPolygon& part : intersection_ex(region, near_carrier)) carried_area += part.area();
    return carried_area / region_area;
}

void TreeSupport::prune_floating_supports()
{
    auto& ts_layers = m_areas.layers;
    if (m_object->layers().empty() || ts_layers.size() <= m_raft_layers) return;

    constexpr int num_area_types = int(TreeSupportAreaType::RoofFirst) + 1;
    static_assert(int(TreeSupportAreaType::Base) == 0 && int(TreeSupportAreaType::Roof) == 1 &&
                  int(TreeSupportAreaType::Floor) == 2 && int(TreeSupportAreaType::RoofFirst) == 3,
                  "regions_by_type must be indexed by TreeSupportAreaType");

    const PrintObjectConfig& config = m_object->config();
    const coordf_t gap_object_support = std::max<coordf_t>(0., m_slicing_params.gap_object_support);
    const coordf_t grounded_z = m_raft_layers > 0 ? ts_layers[m_raft_layers - 1].print_z : 0.;
    const double branch_angle = config.tree_support_branch_angle.value * M_PI / 180.;
    if (branch_angle >= M_PI / 2) return;
    const double tan_branch_angle = tan(branch_angle);
    const coordf_t support_extrusion_width = m_support_params.support_extrusion_width;
    const int wall_count = std::max(1, config.tree_support_wall_count_tree.value);

    std::vector<coordf_t> obj_print_z;
    obj_print_z.reserve(m_object->layers().size());
    for (const Layer* object_layer : m_object->layers()) obj_print_z.emplace_back(object_layer->print_z);

    const auto make_carrier = [&](const TreeSupportLayerAreas* ts_layer, BoundingBox layer_bbox,
                                  const ExPolygons& support_below) {
        ExPolygons carrier;
        if (!(ts_layer->print_z - ts_layer->height <= grounded_z + EPSILON)) {
            const coordf_t bottom_z = ts_layer->print_z - ts_layer->height;
            const coordf_t carry_slack = std::max({
                std::min(tan_branch_angle * ts_layer->height, support_extrusion_width),
                tan_branch_angle * ts_layer->height * wall_count,
                support_extrusion_width / 2.
            });
            layer_bbox.offset(scale_(carry_slack) + SCALED_EPSILON);
            const int top_obj_layer_nr = int(std::upper_bound(obj_print_z.begin(), obj_print_z.end(), bottom_z + EPSILON) - obj_print_z.begin()) - 1;
            const coordf_t lowest_z = top_obj_layer_nr >= 0
                ? bottom_z - gap_object_support - m_object->get_layer(top_obj_layer_nr)->height
                : 0.;
            Polygons candidates = ClipperUtils::clip_clipper_polygons_with_subject_bbox(support_below, layer_bbox);
            for (int obj_layer_nr = top_obj_layer_nr;
                 obj_layer_nr >= 0 && obj_print_z[obj_layer_nr] >= lowest_z - EPSILON;
                 --obj_layer_nr)
                append(candidates, ClipperUtils::clip_clipper_polygons_with_subject_bbox(
                    m_object->get_layer(obj_layer_nr)->lslices, layer_bbox));
            carrier = offset_ex(union_ex(candidates), scale_(carry_slack));
        }
        return carrier;
    };
    // Prepare carriers and region decisions against unpruned lower geometry.
    // Publish bottom-up, reusing decisions only after exact ordered input equality.
    // A changed lower layer still uses the original carrier and ratio calculations.
    struct PreparedPruning {
        ExPolygons input;
        ExPolygons carrier;
        std::vector<unsigned char> keep;
    };
    std::vector<PreparedPruning> prepared;
    {
        prepared.resize(ts_layers.size());
        std::vector<BoundingBox> bounds(ts_layers.size());
        std::vector<size_t> lower(ts_layers.size(), ts_layers.size());
        size_t previous = ts_layers.size();
        for (size_t i = m_raft_layers; i < ts_layers.size(); ++i) {
            const auto& layer = ts_layers[i];
            if (layer.height < EPSILON) continue;
            for (const auto& area : layer.areas)
                bounds[i].merge(get_extents(area_geometry(layer, area)));
            if (!bounds[i].defined) { previous = ts_layers.size(); continue; }
            lower[i] = previous;
            previous = i;
        }
        const auto evaluate = [&](size_t i) {
            const auto& layer = ts_layers[i];
            auto&       result = prepared[i];
            result.carrier = make_carrier(&layer, bounds[i], result.input);
            const std::array<const ExPolygons*, 4> regions_by_type = {
                &layer.base_areas, &layer.roof_areas, &layer.floor_areas, &layer.roof_1st_layer
            };
            std::array<size_t, 5> offsets{};
            for (size_t type = 0; type < regions_by_type.size(); ++type)
                offsets[type + 1] = offsets[type] + regions_by_type[type]->size();
            std::vector<unsigned char> seen(offsets.back(), 0);
            const std::vector<BoundingBox> carrier_bboxes = get_extents_vector(result.carrier);
            result.keep.resize(layer.areas.size(), 0);
            for (size_t area_nr = 0; area_nr < layer.areas.size(); ++area_nr) {
                const TreeSupportArea& area = layer.areas[area_nr];
                const int type = int(area.type);
                if (type < 0 || type >= num_area_types) continue;
                const size_t index = area.area_index;
                if (index >= regions_by_type[type]->size()) continue;
                // Repeated references may observe geometry moved by an earlier
                // accepted region. Leave that layer's decisions to the serial pass.
                if (seen[offsets[type] + index]) {
                    result.keep.clear();
                    break;
                }
                seen[offsets[type] + index] = 1;
                const bool is_interface = area.type == TreeSupportAreaType::Roof || area.type == TreeSupportAreaType::RoofFirst;
                const double ratio = carried_area_ratio(result.carrier, carrier_bboxes, (*regions_by_type[type])[index]);
                result.keep[area_nr] = !(ratio < (is_interface ? MIN_CARRIED_RATIO_INTERFACE : MIN_CARRIED_RATIO));
            }
        };
        tbb::parallel_for(tbb::blocked_range<size_t>(m_raft_layers, ts_layers.size(), 1),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i != range.end(); ++i) {
                    if (m_object->print()->canceled()) return;
                    const auto& layer = ts_layers[i];
                    if (!bounds[i].defined || layer.print_z - layer.height <= grounded_z + EPSILON) continue;
                    auto& result = prepared[i];
                    if (lower[i] != ts_layers.size()) {
                        const auto& below = ts_layers[lower[i]];
                        result.input.reserve(below.areas.size());
                        for (const auto& area : below.areas)
                            result.input.emplace_back(area_geometry(below, area));
                    }
                    evaluate(i);
                }
            });

        // Most removals affect only the immediately following layer. Snapshot
        // the predicted lower masks before recomputing those layers in parallel.
        // The ordered geometry check below still catches cascading removals.
        struct Retry {
            size_t layer;
            std::vector<unsigned char> lower_keep;
        };
        std::vector<Retry> retries;
        for (size_t i = m_raft_layers; i < ts_layers.size(); ++i) {
            if (lower[i] == ts_layers.size() || prepared[i].input.empty()) continue;
            const auto& mask = prepared[lower[i]].keep;
            if (mask.size() == prepared[i].input.size() && std::find(mask.begin(), mask.end(), 0) != mask.end())
                retries.push_back({i, mask});
        }
        tbb::parallel_for_each(retries.begin(), retries.end(), [&](const Retry& retry) {
            if (m_object->print()->canceled()) return;
            auto& input = prepared[retry.layer].input;
            size_t kept = 0;
            for (size_t j = 0; j < input.size(); ++j) {
                if (!retry.lower_keep[j]) continue;
                if (kept != j) input[kept] = std::move(input[j]);
                ++kept;
            }
            input.resize(kept);
            evaluate(retry.layer);
        });
    }

    size_t num_pruned = 0;
    ExPolygons support_below;
    for (size_t layer_nr = m_raft_layers; layer_nr < ts_layers.size(); ++layer_nr) {
        if (m_object->print()->canceled()) return;
        TreeSupportLayerAreas* ts_layer = &ts_layers[layer_nr];
        if (ts_layer->height < EPSILON) continue;

        BoundingBox layer_bbox;
        for (const TreeSupportArea& area_group : ts_layer->areas)
            layer_bbox.merge(get_extents(area_geometry(*ts_layer, area_group)));
        if (!layer_bbox.defined) {
            support_below.clear();
            continue;
        }

        const coordf_t bottom_z = ts_layer->print_z - ts_layer->height;
        const bool grounded = bottom_z <= grounded_z + EPSILON;
        ExPolygons carrier;
        bool reuse_decisions = false;
        if (!grounded) {
            // Exact ordered geometry equality also covers removals, duplicate
            // area references and any other change caused by lower-layer pruning.
            if (support_below == prepared[layer_nr].input) {
                carrier = std::move(prepared[layer_nr].carrier);
                reuse_decisions = prepared[layer_nr].keep.size() == ts_layer->areas.size();
            } else
                carrier = make_carrier(ts_layer, layer_bbox, support_below);
        }
        const std::vector<BoundingBox> carrier_bboxes = reuse_decisions
            ? std::vector<BoundingBox>{} : get_extents_vector(carrier);

        ExPolygons* regions_by_type[num_area_types] = {
            &ts_layer->base_areas, &ts_layer->roof_areas,
            &ts_layer->floor_areas, &ts_layer->roof_1st_layer
        };
        // A complete prepared flag array also certifies unique area references.
        // With changed lower geometry, recompute against the actual carrier before
        // moving any region. Duplicate references retain the original serial behavior.
        if (!reuse_decisions && !grounded && ts_layer->areas.size() >= 16 &&
            prepared[layer_nr].keep.size() == ts_layer->areas.size()) {
            auto& keep = prepared[layer_nr].keep;
            tbb::parallel_for(tbb::blocked_range<size_t>(0, ts_layer->areas.size(), 4),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i != range.end(); ++i) {
                        const TreeSupportArea& area = ts_layer->areas[i];
                        const int type = int(area.type);
                        if (type < 0 || type >= num_area_types || area.area_index >= regions_by_type[type]->size())
                            continue;
                        const bool is_interface = area.type == TreeSupportAreaType::Roof || area.type == TreeSupportAreaType::RoofFirst;
                        const double ratio = carried_area_ratio(carrier, carrier_bboxes, (*regions_by_type[type])[area.area_index]);
                        keep[i] = !(ratio < (is_interface ? MIN_CARRIED_RATIO_INTERFACE : MIN_CARRIED_RATIO));
                    }
                });
            reuse_decisions = true;
        }
        ExPolygons kept_regions[num_area_types];
        std::vector<TreeSupportArea> kept_groups;
        kept_groups.reserve(ts_layer->areas.size());

        for (size_t area_nr = 0; area_nr < ts_layer->areas.size(); ++area_nr) {
            const TreeSupportArea& area_group = ts_layer->areas[area_nr];
            const int type = int(area_group.type);
            if (type < 0 || type >= num_area_types) continue;
            const size_t index = area_group.area_index;
            if (index >= regions_by_type[type]->size()) continue;
            ExPolygon& region = (*regions_by_type[type])[index];
            const bool is_interface = area_group.type == TreeSupportAreaType::Roof || area_group.type == TreeSupportAreaType::RoofFirst;
            const bool keep = reuse_decisions ? prepared[layer_nr].keep[area_nr] != 0 :
                !((grounded ? 1. : carried_area_ratio(carrier, carrier_bboxes, region)) <
                  (is_interface ? MIN_CARRIED_RATIO_INTERFACE : MIN_CARRIED_RATIO));
            if (!keep) {
                ++num_pruned;
                continue;
            }
            kept_regions[type].emplace_back(std::move(region));
            kept_groups.emplace_back(area_group);
            kept_groups.back().area_index = kept_regions[type].size() - 1;
        }

        for (int type = 0; type < num_area_types; ++type)
            *regions_by_type[type] = std::move(kept_regions[type]);
        ts_layer->areas = std::move(kept_groups);

        if (!ts_layer->support_islands.empty()) {
            ExPolygons islands;
            islands.reserve(ts_layer->areas.size());
            for (const TreeSupportArea& area_group : ts_layer->areas)
                islands.emplace_back(area_geometry(*ts_layer, area_group));
            ts_layer->support_islands = union_ex(islands);
            // Final slices and their bounds are published once by publish_areas().
        }

        support_below.clear();
        support_below.reserve(ts_layer->areas.size());
        for (const TreeSupportArea& area_group : ts_layer->areas)
            support_below.emplace_back(area_geometry(*ts_layer, area_group));
    }
    BOOST_LOG_TRIVIAL(info) << "Tree support floating region pruning done. " << num_pruned << " regions removed.";
}
double SupportNode::diameter_angle_scale_factor;

static void smooth_filter(const Polygon& poly, int filter_size, std::unordered_map<Point, Point, PointHash>& movements, double max_move)
{
    const Points& pts    = poly.points;
    int           n      = pts.size();
    Point         center = poly.centroid();
    Polygon       newpoly(poly);
    for (int i = 0; i < n; i++) {
        Point filter_pt(0, 0);
        for (int j = (i + n - filter_size) % n; j != (i + filter_size + 1) % n; j = (j + 1) % n)
            filter_pt += pts[j];
        newpoly[i] = filter_pt / (2 * filter_size + 1);
        newpoly[i] -= center;
    }
    if (newpoly.area() < SQ(scale_(10.)))
        newpoly.scale(SQ(scale_(10.)) / newpoly.area());

    for (int i = 0; i < n; i++) {
        auto& pt   = pts[i];
        Point move = newpoly[i] - (pt - center);
        if (vsize2_with_unscale(move) > SQ(max_move))
            move = normal(move, scale_(max_move));
        movements[pt] = move;
    }
}
static void densify_polygon(Polygon& poly, double max_edge_length)
{
    Points  dense;
    Points& pts = poly.points;
    int     n   = pts.size();
    for (int i = 0; i < n; i++) {
        int i2 = (i + 1) % n;
        dense.emplace_back(pts[i]);
        Point prev = pts[i];
        Point curr;
        auto  edge   = pts[i2] - pts[i];
        int   n_frag = std::ceil(std::sqrt(vsize2_with_unscale(edge)) / max_edge_length);
        for (int j = 1; j < n_frag; j++) {
            curr = pts[i] + edge * (double(j) / double(n_frag));
            if (curr != prev) {
                prev = curr;
                dense.emplace_back(curr);
            }
        }
    }
    poly.points = std::move(dense);
}

void TreeSupport::drop_nodes()
{
    const PrintObjectConfig& config = m_object->config();
    // Use Minimum Spanning Tree to connect the points on each layer and move them while dropping them down.
    const coordf_t support_extrusion_width = m_support_params.support_extrusion_width;
    const coordf_t layer_height            = m_resolved_support_flow ? m_slicing_params.layer_height : config.layer_height.value;
    const double   angle                   = config.tree_support_branch_angle.value * M_PI / 180.;
    const int      wall_count              = std::max(1, config.tree_support_wall_count_tree.value);
    const int      tree_wall_count          = config.tree_support_wall_count_tree.value;
    const bool     bottom_expand_enabled   = tree_wall_count == 0 || tree_wall_count > 1 || tree_wall_count < 0;
    double         tan_angle               = tan(angle); // when nodes are thick, they can move further. this is the max angle
    const coordf_t nominal_max_move_distance = (angle < M_PI / 2) ? (coordf_t) (tan_angle * layer_height) * wall_count :
                                                                     std::numeric_limits<coordf_t>::max();
    const size_t   tip_layers =
        base_radius / layer_height; // The number of layers to be shrinking the circle to create a tip. This produces a 45 degree angle.
    const coordf_t radius_sample_resolution   = m_ts_data->m_radius_sample_resolution;
    const bool     support_on_buildplate_only = config.support_on_build_plate_only.value;
    const size_t   top_interface_layers       = config.support_interface_top_layers.value;
    SupportNode::diameter_angle_scale_factor  = diameter_angle_scale_factor;

    auto get_max_move_dist = [this, &config, tan_angle, wall_count, support_extrusion_width](const SupportNode* node, int power = 1) {
        if (node->max_move_dist == 0) {
            node->radius        = get_radius(node);
            node->max_move_dist = std::min(tan_angle * node->height, support_extrusion_width);
        }
        double move_dist = node->max_move_dist;
        if (power == 2)
            move_dist = SQ(move_dist);
        return move_dist;
    };

    std::vector<LayerHeightData>& layer_heights = m_ts_data->layer_heights;
    if (layer_heights.empty())
        return;

    const std::string precalculating_text = _u8L("Precalculating tree support");
    const std::string propagating_text = _u8L("Propagating tree support branches");
    constexpr int64_t progress_report_interval_ms = 5000;
    const auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::atomic<int64_t> next_progress_report_ms{now_ms()};
    const auto report_progress = [this, progress_report_interval_ms, &next_progress_report_ms, &now_ms](
                                     const std::string& phase, size_t completed, size_t total, bool force) {
        const int64_t current_ms = now_ms();
        if (force) {
            next_progress_report_ms.store(current_ms + progress_report_interval_ms, std::memory_order_relaxed);
        } else {
            int64_t next_ms = next_progress_report_ms.load(std::memory_order_relaxed);
            if (current_ms < next_ms ||
                !next_progress_report_ms.compare_exchange_strong(
                    next_ms, current_ms + progress_report_interval_ms, std::memory_order_relaxed))
                return;
        }
        const size_t percent_hundredths =
            total == 0 || completed >= total ? 10000 : completed * 10000 / total;
        const size_t decimal = percent_hundredths % 100;
        const std::string percent = std::to_string(percent_hundredths / 100) + "." +
                                    (decimal < 10 ? "0" : "") + std::to_string(decimal) + "%";
        const std::string message = !phase.empty() && phase.back() == ')' ?
                                        phase.substr(0, phase.size() - 1) + ", " + percent + ")" :
                                        phase + ": " + percent;
        m_object->print()->set_status(60, message);
        BOOST_LOG_TRIVIAL(info) << message;
    };

    // precalculate avoidance of all possible radii.
    // Different radii are independent; layers of the same radius depend on the layer below.
    if (1) {
        typedef std::chrono::high_resolution_clock           clock_;
        typedef std::chrono::duration<double, std::ratio<1>> second_;
        std::chrono::time_point<clock_>                      t0{clock_::now()};

        // get all the possible radiis
        std::vector<std::set<coordf_t>> all_layer_radius(contact_nodes.size());
        std::vector<std::set<coordf_t>> all_layer_node_dist(contact_nodes.size());
        const std::string collecting_radii_text = precalculating_text + " (1/2)";
        const size_t total_precalculation_layers = contact_nodes.size() > 1 ? contact_nodes.size() - 1 : 0;
        report_progress(collecting_radii_text, 0, total_precalculation_layers, true);
        for (size_t layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) {
            auto& layer_radius    = all_layer_radius[layer_nr];
            auto& layer_node_dist = all_layer_node_dist[layer_nr];
            for (auto* p_node : contact_nodes[layer_nr]) {
                layer_node_dist.emplace(p_node->dist_mm_to_top);
            }
            size_t layer_nr_next = layer_nr - 1;
            if (layer_nr_next <= contact_nodes.size() - 1 && layer_nr_next > 0) {
                for (auto node_dist : layer_node_dist)
                    all_layer_node_dist[layer_nr_next].emplace(node_dist + layer_heights[layer_nr].height);
            }
            for (auto node_dist : layer_node_dist) {
                layer_radius.emplace(calc_radius(node_dist));
            }
            report_progress(collecting_radii_text, contact_nodes.size() - layer_nr, total_precalculation_layers, false);
        }
        report_progress(collecting_radii_text, total_precalculation_layers, total_precalculation_layers, true);
        // parallel pre-compute avoidance

        struct RadiusTask {
            coordf_t requested_radius;
            size_t highest_object_layer;
        };
        // Use exactly the cache's rounding rule to give each radius chain one owner.
        // Keep an original request so get_avoidance() does not round the input twice here.
        std::map<coordf_t, RadiusTask> tasks_by_radius;
        std::set<size_t> zero_collision_layers;
        for (size_t layer_nr = 0; layer_nr + 1 < contact_nodes.size(); ++layer_nr) {
            if (all_layer_radius[layer_nr].empty())
                continue;
            const size_t obj_layer_nr = layer_heights[layer_nr].obj_layer_nr;
            zero_collision_layers.emplace(obj_layer_nr);
            for (coordf_t requested_radius : all_layer_radius[layer_nr]) {
                const coordf_t cache_radius = m_ts_data->ceil_radius(requested_radius);
                const auto inserted = tasks_by_radius.emplace(
                    cache_radius, RadiusTask{requested_radius, obj_layer_nr});
                if (!inserted.second)
                    inserted.first->second.highest_object_layer =
                        std::max(inserted.first->second.highest_object_layer, obj_layer_nr);
            }
        }
        std::vector<RadiusTask> radius_tasks;
        radius_tasks.reserve(tasks_by_radius.size());
        size_t total_radius_tasks = zero_collision_layers.size();
        for (const auto& entry : tasks_by_radius) {
            radius_tasks.emplace_back(entry.second);
            total_radius_tasks += entry.second.highest_object_layer + 1;
        }
        const std::vector<size_t> collision_layers(zero_collision_layers.begin(), zero_collision_layers.end());
        std::atomic<size_t> completed_radius_tasks{0};
        const std::string calculating_avoidance_text = precalculating_text + " (2/2)";
        report_progress(calculating_avoidance_text, 0, total_radius_tasks, true);
        // Preserve the original zero-radius collision requests, but calculate each layer once.
        tbb::parallel_for(tbb::blocked_range<size_t>(0, collision_layers.size()), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t index = range.begin(); index < range.end(); ++index) {
                m_ts_data->get_collision(0, collision_layers[index]);
                const size_t completed = completed_radius_tasks.fetch_add(1, std::memory_order_relaxed) + 1;
                report_progress(calculating_avoidance_text, completed, total_radius_tasks, false);
            }
        });
        // Collision geometry is independent across layers; only avoidance
        // propagation needs the preceding layer. Prepare collisions first.
        {
            // Preserve the exact existing rounding path; unsupported radii keep
            // the original interleaved execution instead of guessing a key.
            const bool stable_radius_keys = std::all_of(radius_tasks.begin(), radius_tasks.end(), [&](const RadiusTask& task) {
                const coordf_t key = m_ts_data->ceil_radius(task.requested_radius);
                return std::isfinite(key) && m_ts_data->ceil_radius(key) == key;
            });
            if (stable_radius_keys) {
                struct CollisionTask { coordf_t requested_radius; size_t layer; };
                size_t collision_count = 0;
                for (const RadiusTask& task : radius_tasks) collision_count += task.highest_object_layer + 1;
                std::vector<CollisionTask> collision_tasks;
                collision_tasks.reserve(collision_count);
                for (const RadiusTask& task : radius_tasks)
                    for (size_t layer = 0; layer <= task.highest_object_layer; ++layer)
                        collision_tasks.push_back({task.requested_radius, layer});
                tbb::parallel_for(tbb::blocked_range<size_t>(0, collision_tasks.size()), [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t i = range.begin(); i < range.end(); ++i) {
                        const CollisionTask& task = collision_tasks[i];
                        m_ts_data->get_collision(task.requested_radius, task.layer);
                    }
                });
            }
        }
        tbb::parallel_for(tbb::blocked_range<size_t>(0, radius_tasks.size(), 1), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t task_index = range.begin(); task_index < range.end(); ++task_index) {
                const RadiusTask& task = radius_tasks[task_index];
                for (size_t obj_layer_nr = 0; obj_layer_nr <= task.highest_object_layer; ++obj_layer_nr) {
                    // The preceding layer is already cached, so this chain does not recurse into unfinished work.
                    m_ts_data->get_avoidance(task.requested_radius, obj_layer_nr);
                    m_ts_data->get_collision(task.requested_radius, obj_layer_nr);
                    const size_t completed = completed_radius_tasks.fetch_add(1, std::memory_order_relaxed) + 1;
                    report_progress(calculating_avoidance_text, completed, total_radius_tasks, false);
                }
            }
        });
        report_progress(calculating_avoidance_text, completed_radius_tasks.load(std::memory_order_relaxed), total_radius_tasks, true);

        double duration{std::chrono::duration_cast<second_>(clock_::now() - t0).count()};
        BOOST_LOG_TRIVIAL(debug) << "finish pre calculate_avoidance. before m_avoidance_cache.size()="
                                 << m_ts_data->m_avoidance_cache.size() << ", takes " << duration << " secs.";
    }

    m_spanning_trees.resize(contact_nodes.size());
    // The first cleanup also handles marks present on entry. New nodes start unprocessed.
    // Both serial is_processed=true sites below must request cleanup; do not defer deletion.
    bool cleanup_needed = true;
    // m_mst_line_x_layer_contour_caches.resize(contact_nodes.size());

    const size_t total_propagation_layers = contact_nodes.size() > 1 ? contact_nodes.size() - 1 : 0;
    report_progress(propagating_text, 0, total_propagation_layers, true);
    for (size_t layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) // Skip layer 0, since we can't drop down the vertices there.
    {
        if (m_object->print()->canceled())
            break;

        const size_t propagated_layers = contact_nodes.size() - layer_nr;
        report_progress(propagating_text, propagated_layers, total_propagation_layers, false);
        auto& layer_contact_nodes = contact_nodes[layer_nr];
        if (layer_contact_nodes.empty())
            continue;

        int      layer_nr_next     = layer_nr - 1;
        coordf_t print_z           = layer_heights[layer_nr].print_z;
        coordf_t print_z_next      = layer_heights[layer_nr_next].print_z;
        coordf_t height_next       = layer_heights[layer_nr_next].height;
        size_t   obj_layer_nr      = layer_heights[layer_nr].obj_layer_nr;
        size_t   obj_layer_nr_next = layer_heights[layer_nr_next].obj_layer_nr;
        // A polygon/hybrid node descends through this actual support interval.
        // The authored process height can be twice the model's fine grid, and
        // independent native support intervals can differ from both values.
        const coordf_t max_move_distance = m_resolved_support_flow && angle < M_PI / 2 ?
            (coordf_t)(tan_angle * std::max<coordf_t>(0., print_z - print_z_next)) * wall_count :
            nominal_max_move_distance;
        const double max_move_distance2 = max_move_distance * max_move_distance;

        // Prepare immutable broad-phase bounds once per layer, outside the node callbacks.
        const ExPolygons& outlines_below_next = m_ts_data->m_layer_outlines_below[obj_layer_nr_next];
        const auto overlap_bounds = [](const ExPolygon& polygon) {
            BoundingBox bounds = get_extents(polygon);
            for (const Polygon& hole : polygon.holes)
                bounds.merge(get_extents(hole));
            return bounds;
        };
        std::vector<BoundingBox> outlines_below_bounds;
        if (std::any_of(layer_contact_nodes.begin(), layer_contact_nodes.end(),
                        [](const SupportNode* node) { return node->type == ePolygon; })) {
            outlines_below_bounds.reserve(outlines_below_next.size());
            for (const ExPolygon& outline : outlines_below_next)
                outlines_below_bounds.emplace_back(overlap_bounds(outline));
        }
        const auto overlaps_model_below = [&](const ExPolygon& overhang) {
            const BoundingBox bounds = overlap_bounds(overhang);
            for (size_t i = 0; i < outlines_below_next.size(); ++i) {
                // Touching or undefined bounds must still use the original exact test.
                if (i < outlines_below_bounds.size() && bounds.defined && outlines_below_bounds[i].defined &&
                    !bounds.overlap(outlines_below_bounds[i]))
                    continue;
                if (overhang.overlaps(outlines_below_next[i]))
                    return true;
            }
            return false;
        };

        std::deque<std::pair<size_t, SupportNode*>>
            unsupported_branch_leaves; // All nodes that are leaves on this layer that would result in unsupported ('mid-air') branches.

        Polygons layer_contours = std::move(m_ts_data->get_contours_with_holes(obj_layer_nr));
        // std::unordered_map<Line, bool, LineHash>& mst_line_x_layer_contour_cache = m_mst_line_x_layer_contour_caches[layer_nr];
        tbb::concurrent_unordered_map<Line, bool, LineHash> mst_line_x_layer_contour_cache;
        std::vector<BoundingBox> layer_contour_bounds;
        layer_contour_bounds.reserve(layer_contours.size());
        for (const Polygon& contour : layer_contours)
            layer_contour_bounds.push_back(get_extents(contour));
        auto is_line_cut_by_contour = [&mst_line_x_layer_contour_cache, &layer_contours, &layer_contour_bounds](Point a, Point b) {
            auto iter = mst_line_x_layer_contour_cache.find({a, b});
            if (iter != mst_line_x_layer_contour_cache.end()) {
                if (iter->second)
                    return true;
            } else {
                Line  ln(b, a);
                const bool intersects = support_line_intersects_contours(ln, layer_contours, layer_contour_bounds);
                mst_line_x_layer_contour_cache.insert({{a, b}, intersects});
                mst_line_x_layer_contour_cache.insert({ln, intersects});
                if (intersects)
                    return true;
            }
            return false;
        };

        auto support_model_landing_should_stop = [&](const ExPolygons& support_remainder) {
            if (support_remainder.empty() || obj_layer_nr_next >= m_object->layer_count())
                return false;

            const double candidate_area       = area(support_remainder);
            const ExPolygons next_model_placeable = get_placeable_areas(0, obj_layer_nr_next);
            if (candidate_area <= 0. || next_model_placeable.empty())
                return false;

            const ExPolygons next_model_contact = intersection_ex(support_remainder, next_model_placeable);
            const double next_model_contact_area = area(next_model_contact);
            const bool has_strong_model_landing = next_model_contact_area >= 0.45 * candidate_area;
            if (!has_strong_model_landing)
                return false;

            ExPolygons rest_after_model_landing = diff_ex(support_remainder, next_model_contact);
            if (rest_after_model_landing.empty())
                return true;

            ExPolygons propagated_rest = diff_ex(rest_after_model_landing, get_collision(0, obj_layer_nr_next));
            if (propagated_rest.empty())
                return true;

            const double propagated_rest_area = area(propagated_rest);
            const coord_t line_width = scale_(support_extrusion_width);
            if (line_width <= 0)
                return propagated_rest_area < 0.5 * candidate_area;

            const Point bbox_size          = get_extents(propagated_rest).size();
            const coord_t propagated_width = std::min(bbox_size.x(), bbox_size.y());
            const bool rest_eroded_empty   = offset_ex(propagated_rest, -line_width / 2, ClipperLib::jtMiter, 1.2).empty();
            const bool direct_narrow_stop  = propagated_width <= coord_t(3.0 * double(line_width)) || rest_eroded_empty;
            const bool small_wide_stop     = propagated_rest_area < 0.5 * candidate_area &&
                                         propagated_width <= coord_t(5.0 * double(line_width));

            return direct_narrow_stop || small_wide_stop;
        };

        auto should_stop_current_node_on_model_landing = [&](const SupportNode& node) {
            if (support_on_buildplate_only || obj_layer_nr_next >= m_object->layer_count())
                return false;

            Polygon circle = make_circle(scale_(node.radius), 0.00789 * scale_(node.radius));
            circle.translate(node.position);
            const ExPolygon circle_area(circle);
            const ExPolygons collision = get_collision(0, obj_layer_nr);
            ExPolygons support_remainder = avoid_object_remove_extra_small_parts(circle_area, collision);

            return support_model_landing_should_stop(support_remainder);
        };

        // Group together all nodes for each part.
        const ExPolygons&                                               parts = m_ts_data->m_layer_outlines_below[obj_layer_nr];
        std::vector<std::unordered_map<Point, SupportNode*, PointHash>> nodes_per_part(
            1 + parts.size()); // All nodes that aren't inside a part get grouped together in the 0th part.
        for (SupportNode* p_node : layer_contact_nodes) {
            const SupportNode& node = *p_node;

            if (!node.to_buildplate) {
                // Can't rest on model and unable to reach the build plate. Then we must drop the node and leave parts unsupported.
                if (support_on_buildplate_only && is_inside_ex(m_ts_data->m_layer_outlines[obj_layer_nr], node.position)) {
                    // A node outside the raw model may still be inside the XY clearance band.
                    // Keep routing it outward instead of pruning it before it can clear the band.
                    // Hand-painted support is an explicit user request. A node may be temporarily inside the model outline while
                    // routing outward, so don't prune it immediately unless there is no lower layer left to escape to.
                    if (node.is_manual_enforcer && layer_nr > 1) {
                        // Keep routing downward.
                    } else if (node.is_manual_enforcer && layer_nr == 1) {
                        const coordf_t branch_radius = get_radius(p_node);
                        Polygon circle = make_circle(scale_(branch_radius), 0.00789 * scale_(branch_radius));
                        circle.translate(node.position);
                        const ExPolygons collision = offset_ex(
                            m_ts_data->m_layer_outlines[obj_layer_nr],
                            scale_((obj_layer_nr == 0) ? config.support_object_first_layer_gap.value : m_ts_data->m_xy_distance));
                        const ExPolygons support_remainder =
                            avoid_object_remove_extra_small_parts(ExPolygon(circle), collision);
                        if (!support_remainder.empty() && area(support_remainder) >= SQ(scale_(0.25))) {
                            p_node->to_buildplate = true;
                        } else {
                            unsupported_branch_leaves.push_front({layer_nr, p_node});
                            continue;
                        }
                    } else {
                        unsupported_branch_leaves.push_front({layer_nr, p_node});
                        continue;
                    }
                }
                if (!support_on_buildplate_only) {
                    Polygon circle = make_circle(scale_(node.radius), 0.00789 * scale_(node.radius));
                    circle.translate(node.position);
                    const ExPolygon circle_area(circle);
                    const ExPolygons collision = get_collision(0, obj_layer_nr);
                    ExPolygons support_remainder = avoid_object_remove_extra_small_parts(circle_area, collision);

                    if (support_model_landing_should_stop(support_remainder))
                        continue;

                    if (!support_remainder.empty()) {
                        p_node->overhang = support_remainder[0];
                        if (support_remainder[0].area() < SQ(scale_(0.5)) ||
                            (!node.parent->to_buildplate && !overlaps({node.overhang}, {node.parent->overhang}))) {
                            p_node->valid        = false;
                            p_node->is_processed = true;
                            cleanup_needed = true;
                            continue;
                        }
                    }
                }
            }
            if (node.to_buildplate || parts.empty()) // It's outside, so make it go towards the build plate.
            {
                if (node.type == eCircle && nodes_per_part[0][node.position])
                    p_node->position += Point(1, 1);
                nodes_per_part[0][node.position] = p_node;
                continue;
            }

            /* Find which part this node is located in and group the nodes in
             * the same part together. Since nodes have a radius and the
             * avoidance areas are offset by that radius, the set of parts may
             * be different per node. Here we consider a node to be inside the
             * part that is closest. The node may be inside a bigger part that
             * is actually two parts merged together due to an offset. In that
             * case we may incorrectly keep two nodes separate, but at least
             * every node falls into some group.
             */
            coordf_t closest_part_distance2 = std::numeric_limits<coordf_t>::max();
            size_t   closest_part           = -1;
            for (size_t part_index = 0; part_index < parts.size(); part_index++) {
                // constexpr bool border_result = true;
                if (is_inside_ex(parts[part_index],
                                 node.position)) // If it's inside, the distance is 0 and this part is considered the best.
                {
                    closest_part           = part_index;
                    closest_part_distance2 = 0;
                    break;
                }

                Point          closest_point = *parts[part_index].contour.closest_point(node.position);
                const coordf_t distance2     = vsize2_with_unscale(node.position - closest_point);
                if (distance2 < closest_part_distance2) {
                    closest_part_distance2 = distance2;
                    closest_part           = part_index;
                }
            }
            // Put it in the best one.
            if (node.type == eCircle && nodes_per_part[closest_part + 1][node.position])
                p_node->position += Point(1, 1);
            nodes_per_part[closest_part + 1][node.position] = p_node; // Index + 1 because the 0th index is the outside part.
        }

        // Create a MST for every part.
        // std::vector<MinimumSpanningTree>& spanning_trees = m_spanning_trees[layer_nr];
        std::vector<MinimumSpanningTree> spanning_trees;
        for (const std::unordered_map<Point, SupportNode*, PointHash>& group : nodes_per_part) {
            if (group.empty()) {
                // Keep the group index aligned without running MST construction on an empty input.
                spanning_trees.emplace_back();
                continue;
            }
            std::vector<Point> points_to_buildplate;
            for (const std::pair<const Point, SupportNode*>& entry : group) {
                points_to_buildplate.emplace_back(entry.first); // Just the position of the node.
            }
            spanning_trees.emplace_back(points_to_buildplate);
        }

        // for (size_t i = 0; i < layer_contact_nodes.size(); i++) {
        //     SupportNode *p_node = layer_contact_nodes[i];
        //     if (!p_node->valid) continue;
        //     if (p_node->type == ePolygon) {
        //         if (p_node->distance_to_top < 0 && p_node->overhang.area() < SQ(scale_(1.))) {
        //             p_node->type = eCircle;
        //         } else if (p_node->overhang.area() < SQ(scale_(1.)))
        //             p_node->valid = false;
        //     }
        // }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
        coordf_t branch_radius_temp = 0;
        coordf_t max_y              = std::numeric_limits<coordf_t>::min();
        draw_layer_mst(debug_out_path("mtree_%.2f.svg", print_z), spanning_trees, m_object->get_layer(obj_layer_nr)->lslices_extrudable);
#endif
        std::vector<std::vector<SupportNode*>> propagation_nodes_by_group(nodes_per_part.size());
        std::vector<std::vector<SupportNode*>> merged_nodes_by_group(nodes_per_part.size());
        for (size_t group_index = 0; group_index < nodes_per_part.size(); group_index++) {
            auto&                      nodes_this_part = nodes_per_part[group_index];
            if (nodes_this_part.empty())
                continue;
            const MinimumSpanningTree& mst             = spanning_trees[group_index];

            std::vector<std::pair<const Point, SupportNode*>> nodes_vec(nodes_this_part.begin(), nodes_this_part.end());
            std::vector<SupportNode*>& propagation_nodes = propagation_nodes_by_group[group_index];
            propagation_nodes.reserve(nodes_vec.size());
            for (const auto& entry : nodes_vec)
                propagation_nodes.emplace_back(entry.second);
            std::vector<SupportNode*> merge_nodes = propagation_nodes;
            std::sort(merge_nodes.begin(), merge_nodes.end(), [](const SupportNode* lhs, const SupportNode* rhs) {
                return lhs->position.x() != rhs->position.x() ? lhs->position.x() < rhs->position.x() :
                                                                lhs->position.y() < rhs->position.y();
            });

            // In the first pass, calculate merge candidates in parallel, then apply them in a stable order.
            {
                enum class MergeCandidateType {
                    polygon_absorb, polygon_fade, circle_absorb, circle_pair, polygon_pair
                };
                struct MergeCandidate
                {
                    MergeCandidateType type;
                    SupportNode*       target;
                    ExPolygon          merged_overhang;
                };

                // This is the value returned by get_max_move_dist(node, 2), calculated without touching its lazy cache.
                const auto max_move_distance_squared = [&](const SupportNode* node) {
                    const double move_distance = node->max_move_dist == 0 ?
                        std::min(tan_angle * node->height, support_extrusion_width) : node->max_move_dist;
                    return SQ(move_distance);
                };

                const auto&                              nodes_by_position = nodes_this_part;
                std::vector<std::vector<MergeCandidate>> candidates_by_node(merge_nodes.size());
                tbb::parallel_for(tbb::blocked_range<size_t>(0, merge_nodes.size()), [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t node_index = range.begin(); node_index < range.end(); ++node_index)
                    {
                        SupportNode* node = merge_nodes[node_index];
                        if (!node->valid || node->fading)
                            continue;

                        const std::vector<Point>& neighbours = mst.adjacent_nodes(node->position);
                        std::vector<MergeCandidate>& candidates = candidates_by_node[node_index];
                        candidates.reserve(neighbours.size());

                        if (node->type == ePolygon)
                        {
                            // Remove circle neighbours inside this polygon, or combine overlapping polygon neighbours.
                            // The node geometry stays unchanged while calculating its candidates.
                            ExPolygons overhang_shrunk;
                            bool overhang_shrunk_ready = false;
                            for (const Point& neighbour_position : neighbours)
                            {
                                SupportNode* neighbour = nodes_by_position.at(neighbour_position);
                                if (!neighbour->valid || neighbour->fading)
                                    continue;

                                if (neighbour->type == ePolygon)
                                {
                                    const bool compatible_distance =
                                        (node->distance_to_top < 0 && neighbour->distance_to_top < 0) ||
                                        (node->distance_to_top > m_support_params.num_top_interface_layers + 1 &&
                                            neighbour->distance_to_top > m_support_params.num_top_interface_layers + 1);
                                    if (!compatible_distance)
                                        continue;

                                    if (!overhang_shrunk_ready) {
                                        overhang_shrunk = shrink_ex({ node->overhang }, scale_(support_extrusion_width));
                                        overhang_shrunk_ready = true;
                                    }
                                    if (overhang_shrunk.empty() || !overlaps(overhang_shrunk, { neighbour->overhang }))
                                        continue;

                                    ExPolygons merged = union_ex({ node->overhang }, { neighbour->overhang });
                                    if (merged.size() == 1)
                                        candidates.push_back(
                                            { MergeCandidateType::polygon_pair, neighbour, std::move(merged.front()) });
                                }
                                else
                                {
                                    const coord_t neighbour_radius = scale_(neighbour->radius);
                                    const Point pt_north = neighbour_position + Point(0, neighbour_radius);
                                    const Point pt_south = neighbour_position - Point(0, neighbour_radius);
                                    const Point pt_west = neighbour_position - Point(neighbour_radius, 0);
                                    const Point pt_east = neighbour_position + Point(neighbour_radius, 0);
                                    const bool contained =
                                        is_inside_ex(node->overhang, neighbour_position) && is_inside_ex(node->overhang, pt_north) &&
                                        is_inside_ex(node->overhang, pt_south) && is_inside_ex(node->overhang, pt_west) &&
                                        is_inside_ex(node->overhang, pt_east);
                                    if (contained)
                                        candidates.push_back({ MergeCandidateType::polygon_absorb, neighbour, {} });
                                    else if (is_inside_ex(node->overhang, neighbour_position))
                                        candidates.push_back({ MergeCandidateType::polygon_fade, neighbour, {} });
                                }
                            }
                        }
                        else if (neighbours.size() == 1)
                        {
                            // We have just two non-polygon leaf nodes, and they are close enough to combine.
                            SupportNode* neighbour = nodes_by_position.at(neighbours.front());
                            if (vsize2_with_unscale(neighbours.front() - node->position) < max_move_distance_squared(node) &&
                                mst.adjacent_nodes(neighbours.front()).size() == 1 && neighbour->type != ePolygon)
                                candidates.push_back({ MergeCandidateType::circle_pair, neighbour, {} });
                        }
                        else if (neighbours.size() > 1)
                        {
                            // Merge close non-polygon neighbours into this node, subject to the original size condition.
                            for (const Point& neighbour_position : neighbours)
                            {
                                if (vsize2_with_unscale(neighbour_position - node->position) >= max_move_distance_squared(node))
                                    continue;
                                SupportNode* neighbour = nodes_by_position.at(neighbour_position);
                                if (neighbour->type == ePolygon)
                                    continue;
                                if (node->dist_mm_to_top < neighbour->dist_mm_to_top)
                                    continue;
                                candidates.push_back({ MergeCandidateType::circle_absorb, neighbour, {} });
                            }
                        }
                    }
                });

                // Applying candidates in coordinate order replaces the undefined TBB callback order with one
                // deterministic callback order. Candidate eligibility and MST neighbour order stay unchanged.
                for (size_t node_index = 0; node_index < merge_nodes.size(); ++node_index)
                {
                    SupportNode* node = merge_nodes[node_index];
                    if (!node->valid || node->fading)
                        continue;

                    const std::vector<Point>& neighbours = mst.adjacent_nodes(node->position);
                    if (node->type != ePolygon && !neighbours.empty())
                        get_max_move_dist(node, 2);

                    for (MergeCandidate& candidate : candidates_by_node[node_index])
                    {
                        SupportNode* neighbour = candidate.target;

                        // The original parallel loop let multiple callbacks consume the same target. Accepting the
                        // first candidate in the deterministic callback order makes that ownership conflict stable.
                        if (!neighbour->valid)
                            continue;

                        if (candidate.type == MergeCandidateType::polygon_fade)
                        {
                            if (neighbour->fading)
                                continue;
                            neighbour->fading = true;
                            continue;
                        }

                        if (candidate.type == MergeCandidateType::polygon_absorb || candidate.type == MergeCandidateType::circle_absorb)
                        {
                            if (candidate.type == MergeCandidateType::polygon_absorb && neighbour->fading)
                                continue;
                            node->merged_neighbours.push_front(neighbour);
                            node->merged_neighbours.insert(node->merged_neighbours.end(), neighbour->merged_neighbours.begin(), neighbour->merged_neighbours.end());
                            neighbour->valid = false;
                            continue;
                        }

                        if (candidate.type == MergeCandidateType::polygon_pair)
                        {
                            if (neighbour->fading)
                                continue;
                            Point next_position = candidate.merged_overhang.contour.centroid();
                            SupportNode* next_node = m_ts_data->create_node(
                                next_position, std::max(node->distance_to_top, neighbour->distance_to_top) + 1,
                                obj_layer_nr_next,
                                std::max(node->support_roof_layers_below, neighbour->support_roof_layers_below) - 1, true, node,
                                print_z_next, height_next);
                            next_node->max_move_dist = 0;
                            next_node->overhang = std::move(candidate.merged_overhang);
                            next_node->origin_area = next_node->overhang.area();
                            merged_nodes_by_group[group_index].emplace_back(next_node);
                            node->valid = false;
                            neighbour->valid = false;
                            break;
                        }

                        assert(candidate.type == MergeCandidateType::circle_pair);
                        Point    next_position = (node->position + neighbour->position) / 2;
                        coordf_t next_radius = calc_radius(node->dist_mm_to_top + height_next);
                        auto     avoid_layer = get_avoidance(next_radius, obj_layer_nr_next);
                        if (group_index == 0)
                        {
                            const coordf_t max_move_between_samples = max_move_distance + radius_sample_resolution + EPSILON;
                            move_out_expolys(avoid_layer, next_position, radius_sample_resolution + EPSILON, max_move_between_samples);
                        }

                        SupportNode* node_parent;
                        if (node->parent && neighbour->parent)
                            node_parent = node->dist_mm_to_top >= neighbour->dist_mm_to_top ? node : neighbour;
                        else
                            node_parent = node->parent ? node : neighbour;
                        node_parent->merged_neighbours.push_front(node_parent == node ? neighbour : node);

                        const bool to_buildplate = !is_inside_ex(get_collision(0, obj_layer_nr_next), next_position);
                        SupportNode* next_node = m_ts_data->create_node(
                            next_position, node_parent->distance_to_top + 1, obj_layer_nr_next,
                            node_parent->support_roof_layers_below - 1, to_buildplate, node_parent, print_z_next, height_next);
                        get_max_move_dist(next_node);
                        merged_nodes_by_group[group_index].push_back(next_node);
                        node->valid = false;
                        neighbour->valid = false;
                        break;
                    }
                }
            }
        }

        struct PropagationTask
        {
            size_t       group_index;
            SupportNode* node;
            size_t       result_index;
        };
        struct PropagationResult
        {
            SupportNode*              first_node {nullptr};
            std::vector<SupportNode*> additional_nodes;

            void add(SupportNode* node)
            {
                if (first_node == nullptr) {
                    first_node = node;
                    return;
                }
                additional_nodes.push_back(node);
            }

            size_t size() const
            {
                return (first_node != nullptr ? 1 : 0) + additional_nodes.size();
            }
        };
        std::vector<PropagationTask> propagation_tasks;
        propagation_tasks.reserve(layer_contact_nodes.size());
        for (size_t group_index = 0; group_index < propagation_nodes_by_group.size(); ++group_index) {
            for (SupportNode* node : propagation_nodes_by_group[group_index])
                propagation_tasks.push_back({group_index, node, propagation_tasks.size()});
        }

        // In the second pass, move all middle nodes from this layer in one parallel region.
        // Each task collects created nodes, which are committed in stable order after the parallel region.
        std::vector<PropagationResult> propagation_results(propagation_tasks.size());
        // Per-layer slots are assigned before workers run. No shared map lookup
        // in callbacks, and only actually requested dilations are computed.
        std::map<coordf_t, MoveOutDilatedGeometry> move_out_dilations;
        std::vector<MoveOutDilatedGeometry*> move_out_dilation_by_task;
        move_out_dilation_by_task.resize(propagation_tasks.size(), nullptr);
        for (const PropagationTask& task : propagation_tasks) {
            const SupportNode& node = *task.node;
            if (!node.valid || node.fading || node.type == ePolygon)
                continue;
            // Layer and dilation distance are fixed here. Collision geometry
            // is keyed by exactly the same radius rounding as get_collision.
            const coordf_t radius = m_ts_data->ceil_radius(calc_radius(node.dist_mm_to_top + height_next));
            move_out_dilation_by_task[task.result_index] = &move_out_dilations.try_emplace(radius).first->second;
        }

        tbb::parallel_for_each(propagation_tasks.begin(), propagation_tasks.end(), [&](const PropagationTask& task) {
                const size_t              group_index     = task.group_index;
                auto&                     nodes_this_part = nodes_per_part[group_index];
                const MinimumSpanningTree& mst             = spanning_trees[group_index];
                PropagationResult& result                 = propagation_results[task.result_index];
                SupportNode*       p_node = task.node;
                const SupportNode& node   = *p_node;
                if (!p_node->valid) {
                    return;
                }
                if (node.fading) {
                    coordf_t next_radius = node.radius - max_move_distance;
                    if (next_radius < EPSILON)
                        return;
                    SupportNode* next_node = m_ts_data->create_node(
                        node.position, p_node->distance_to_top + 1, obj_layer_nr_next,
                        p_node->support_roof_layers_below - 1, node.to_buildplate, p_node,
                        print_z_next, height_next);
                    next_node->max_move_dist = 0;
                    next_node->radius        = next_radius;
                    next_node->fading        = true;
                    result.add(next_node);
                    return;
                }
                if (node.type == ePolygon) {
                    // polygon node do not merge or move
                    if (node.overhang.empty()) {
                        p_node->valid = false;
                        return;
                    }
                    const bool to_buildplate = true;
                    // keep only the part that won't be removed by the next layer
                    ExPolygons overhangs_next = diff_clipped({node.overhang}, m_ts_data->get_collision(0, obj_layer_nr_next));
                    if (node.distance_to_top == 0) {
                        overhangs_next      = offset2_ex(overhangs_next, scale_(max_move_distance), -scale_(max_move_distance));
                        p_node->origin_area = node.overhang.area();
                        densify_polygon(p_node->overhang.contour, 2.);
                    }
                    if (m_support_params.num_top_interface_layers > 0 && obj_layer_nr_next > 0 && node.support_roof_layers_below == 1 &&
                        node.distance_to_top >= m_support_params.num_top_interface_layers) {
                        overhangs_next = safe_offset_inc(overhangs_next, scale_(max_move_distance), m_ts_data->get_collision(0, obj_layer_nr_next),
                                                         scale_(MIN_BRANCH_RADIUS * 1.75), 0, 1);
                    }
                    for (auto& overhang : overhangs_next) {
                        if (overhang.empty())
                            continue;
                        if (overhang.area() > node.origin_area / 2. && overhang.area() > SQ(scale_(10.))) {
                            // Keep the original contour fixed; reuse it for every candidate point.
                            const ExPolygons contour_area = to_expolygons({overhang.contour});
                            std::unordered_map<Point, Point, PointHash> movements;
                            smooth_filter(overhang.contour, 2, movements, max_move_distance / 2.);
                            for (auto& pt : overhang.contour.points) {
                                auto tmp = pt + movements.at(pt);
                                if (!is_inside_ex(contour_area, tmp) &&
                                    !is_inside_ex(m_ts_data->m_layer_outlines_below[obj_layer_nr], tmp))
                                    pt = tmp;
                            }
                        }
                        // if the part would fall straight to th buildplate, shrink it a little
                        if (node.support_roof_layers_below < 0 && overhang.area() > node.origin_area / 2. &&
                            overhang.area() > double(SQ(scale_(10.)))) {
                            ExPolygons shrink_overhangs = union_ex(
                                shrink_ex(safe_union({overhang}), double(scale_(max_move_distance / 2.))));
                            if (shrink_overhangs.size() == 1 && shrink_overhangs[0].area() > double(SQ(scale_(10.)))) {
                                const bool overlaps_model =
                                    overlaps_model_below(overhang);
                                if (!overlaps_model) {
                                    if (diff_ex({overhang}, offset_ex(shrink_overhangs[0], scale_(max_move_distance))).empty())
                                        overhang = shrink_overhangs[0];
                                }
                            }
                            Point next_pt = overhang.contour.centroid();
                            SupportNode* next_node = m_ts_data->create_node(
                                next_pt, p_node->distance_to_top + 1, obj_layer_nr_next,
                                p_node->support_roof_layers_below - 1, to_buildplate, p_node,
                                print_z_next, height_next);
                            next_node->max_move_dist = 0;
                            next_node->overhang      = std::move(overhang);
                            next_node->origin_area   = node.origin_area;
                            result.add(next_node);

                        } else {
                            Point next_pt = overhang.contour.centroid();
                            SupportNode* next_node = m_ts_data->create_node(
                                next_pt, p_node->distance_to_top + 1, obj_layer_nr_next,
                                p_node->support_roof_layers_below - 1, to_buildplate, p_node,
                                print_z_next, height_next);
                            next_node->max_move_dist = 0;
                            next_node->overhang      = std::move(overhang);
                            next_node->origin_area   = node.origin_area;
                            result.add(next_node);
                        }
                    }
                    return;
                }

                // If the branch falls completely inside a collision area (the entire branch would be removed by the X/Y offset), delete it.
                if (group_index > 0 && node.to_buildplate && is_inside_ex(m_ts_data->get_collision(0, obj_layer_nr), node.position)) {
                    std::scoped_lock lock(m_ts_data->m_mutex);
                    const coordf_t   branch_radius_node = get_radius(p_node);
                    Point            to_outside         = projection_onto(m_ts_data->get_collision(0, obj_layer_nr), node.position);
                    double           dist2_to_outside   = vsize2_with_unscale(node.position - to_outside);
                    if (dist2_to_outside >= branch_radius_node * branch_radius_node) // Too far inside.
                    {
                        if (support_on_buildplate_only && node.is_manual_enforcer && layer_nr > 1) {
                            // Keep routing downward.
                        } else if (support_on_buildplate_only) {
                            unsupported_branch_leaves.push_front({layer_nr, p_node});
                            return;
                        } else {
                            p_node->valid = false;
                            return;
                        }
                    }
                    // if the link between parent and current is cut by contours, mark current as bottom contact node
                    if (p_node->parent && intersection_ln({p_node->position, p_node->parent->position}, layer_contours).empty() == false) {
                        p_node->valid = false;
                        return;
                    }
                }
                Point                     next_layer_vertex = node.position;
                Point                     move_to_neighbor_center;
                std::vector<Point>        moves;
                std::vector<float>        weights;
                const std::vector<Point>& neighbours = mst.adjacent_nodes(node.position);
                // 1. do not merge neighbors under 5mm
                // 2. Only merge node with single neighbor in distance between [max_move_distance, 10mm/layer_height]
                float dist2_to_first_neighbor = neighbours.empty() ? 0 : vsize2_with_unscale(neighbours[0] - node.position);
                if (node.print_z > DO_NOT_MOVER_UNDER_MM &&
                    (neighbours.size() > 1 ||
                     (neighbours.size() == 1/* && nodes_this_part[neighbours[0]]->type != ePolygon */&& dist2_to_first_neighbor >= get_max_move_dist(p_node, 2))/* ||
                     (neighbours.size() == 1 && nodes_this_part[neighbours[0]]->type == ePolygon)*/)) // Only nodes that aren't about to collapse.
                {
                    // Move towards the average position of all neighbours.
                    Point sum_direction(0, 0);
                    for (const Point& neighbour : neighbours) {
                        // do not move to the neighbor to be deleted
                        SupportNode* neighbour_node = nodes_this_part.at(neighbour);
                        if (!neighbour_node->valid)
                            continue;
                        Point direction;
                        if (neighbour_node->type == ePolygon && neighbour_node->overhang.is_valid()) {
                            Point contact_point = projection_onto({neighbour_node->overhang}, node.position);
                            direction           = contact_point - node.position;
                        } else {
                            direction = neighbour - node.position;
                        }
                        // Do not move to a neighbor that is too far away (to avoid being unable to connect before collapsing)
                        float dist2_to_neighbor = vsize2_with_unscale(direction);

                        coordf_t branch_bottom_radius    = calc_radius(node.dist_mm_to_top + node.print_z);
                        coordf_t neighbour_bottom_radius =
                            calc_radius(neighbour_node->dist_mm_to_top + neighbour_node->print_z);
                        double   max_converge_distance   = tan_angle * (p_node->print_z - DO_NOT_MOVER_UNDER_MM) +
                                                       std::max(branch_bottom_radius, neighbour_bottom_radius);
                        if (dist2_to_neighbor > max_converge_distance * max_converge_distance)
                            continue;

                        if (is_line_cut_by_contour(node.position, neighbour))
                            continue;

                        if (!is_strong)
                            sum_direction += direction * (1 / dist2_to_neighbor);
                        else
                            sum_direction += direction;
                    }

                    if (!is_strong)
                        move_to_neighbor_center = sum_direction;
                    else {
                        if (vsize2_with_unscale(sum_direction) <= get_max_move_dist(p_node, 2)) {
                            move_to_neighbor_center = sum_direction;
                        } else {
                            move_to_neighbor_center = normal(sum_direction, scale_(get_max_move_dist(p_node)));
                        }
                    }
                }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                if (node.position(1) > max_y) {
                    max_y              = node.position(1);
                    branch_radius_temp = get_radius(p_node);
                }
#endif
                coordf_t next_radius    = calc_radius(node.dist_mm_to_top + height_next);
                const ExPolygons& avoidance_next = m_ts_data->get_avoidance(next_radius, obj_layer_nr_next);

                // Outside avoidance always takes the collision fallback; its projection is discarded.
                const bool outside_avoidance = !is_inside_ex(avoidance_next, node.position);
                Point to_outside;
                if (!outside_avoidance)
                    to_outside = projection_onto(avoidance_next, node.position);
                Point direction_to_outer = outside_avoidance ? Point(0, 0) : to_outside - node.position;
                if (node.skin_direction != Point(0, 0) && node.dist_mm_to_top < 3) {
                    direction_to_outer = move_to_neighbor_center = normal(node.skin_direction, scale_(max_move_distance));
                }
                double dist2_to_outer = vsize2_with_unscale(direction_to_outer);
                // don't move if
                // 1) line of node and to_outside is cut by contour (means supports may intersect with object)
                // 2) it's impossible to move to build plate
                // Read-only rejection checks can decide the same fallback without a line query.
                if (outside_avoidance || dist2_to_outer > max_move_distance2 * SQ(obj_layer_nr) ||
                    is_line_cut_by_contour(node.position, to_outside)) {
                    // try move to outside of lower layer instead
                    Point          candidate_vertex         = node.position;
                    const coordf_t max_move_between_samples = max_move_distance + radius_sample_resolution +
                                                              EPSILON; // 100 micron extra for rounding errors.
                    // use get_collision instead of get_avoidance here (See STUDIO-4252)
                    const ExPolygons& collision = m_ts_data->get_collision(next_radius, obj_layer_nr_next);
                    MoveOutDilatedGeometry* dilation = move_out_dilation_by_task[task.result_index];
                    const ExPolygons* prepared = dilation == nullptr ? nullptr :
                        &dilation->get(collision, max_move_between_samples);
                    bool is_outside = move_out_expolys(collision, candidate_vertex,
                                                       max_move_between_samples, max_move_between_samples, prepared);
                    if (is_outside) {
                        direction_to_outer = candidate_vertex - node.position;
                        dist2_to_outer     = vsize2_with_unscale(direction_to_outer);
                    } else {
                        direction_to_outer = Point(0, 0);
                        dist2_to_outer     = 0;
                    }
                }
                // move to the averaged direction of neighbor center and contour edge if they are roughly same direction
                Point movement;
                if (support_on_buildplate_only && node.is_manual_enforcer && !node.to_buildplate && dist2_to_outer > EPSILON)
                    movement = direction_to_outer;
                else if (support_on_buildplate_only)
                    movement = move_to_neighbor_center + direction_to_outer * 2;
                else if (!is_strong)
                    movement = move_to_neighbor_center * 2 +
                               (dist2_to_outer > EPSILON ? direction_to_outer * (1 / dist2_to_outer) : Point(0, 0));
                else {
                    if (movement.dot(move_to_neighbor_center) >= 0.2 || move_to_neighbor_center == Point(0, 0))
                        movement = direction_to_outer + move_to_neighbor_center;
                    else
                        movement = move_to_neighbor_center; // otherwise move to neighbor center first
                }

                // if (node.is_sharp_tail && node.dist_mm_to_top < 3) {
                //     movement = normal(node.skin_direction, scale_(get_max_move_dist(&node)));
                // }
                // else if (dist2_to_outer > 0)
                //     movement = normal(direction_to_outer, scale_(get_max_move_dist(&node)));
                // else
                //     movement = normal(move_to_neighbor_center, scale_(get_max_move_dist(&node)));
                if (vsize2_with_unscale(movement) > get_max_move_dist(&node, 2))
                    movement = normal(movement, scale_(get_max_move_dist(&node)));

                next_layer_vertex += movement;

                if (group_index == 0 && 0) {
                    // Avoid collisions.
                    const coordf_t max_move_between_samples = get_max_move_dist(&node, 1) + radius_sample_resolution +
                                                              EPSILON; // 100 micron extra for rounding errors.
                    bool is_outside = move_out_expolys(avoidance_next, next_layer_vertex, radius_sample_resolution + EPSILON,
                                                       max_move_between_samples);
                    if (!is_outside) {
                        Point candidate_vertex = node.position;
                        is_outside             = move_out_expolys(avoidance_next, candidate_vertex, radius_sample_resolution + EPSILON,
                                                                  max_move_between_samples);
                        if (is_outside) {
                            next_layer_vertex = candidate_vertex;
                        }
                    }
                }
                const ExPolygons& next_collision = m_ts_data->get_collision(0, obj_layer_nr_next);
                // A branch may route to the build plate only after its center has left the full XY
                // collision band. Leaving the raw model outline is not enough, otherwise a branch
                // in the clearance band is treated as a build-plate branch and can print too close
                // to the model side wall.
                const bool   to_buildplate  = !is_inside_ex(next_collision, next_layer_vertex);
                if (!to_buildplate && should_stop_current_node_on_model_landing(node)) {
                    p_node->to_buildplate = false;
                    return;
                }
                SupportNode* next_node = m_ts_data->create_node(
                    next_layer_vertex, node.distance_to_top + 1, obj_layer_nr_next,
                    node.support_roof_layers_below - 1, to_buildplate, p_node,
                    print_z_next, height_next);
                // Don't increase radius if the next node will collide partially with the object (STUDIO-7883).
                to_outside           = projection_onto(next_collision, next_node->position);
                direction_to_outer   = to_outside - node.position;
                double dist_to_outer = unscale_(direction_to_outer.cast<double>().norm());
                next_node->radius    = (bottom_expand_enabled && next_node->print_z < DO_NOT_MOVER_UNDER_MM &&
                                        node.dist_mm_to_top > DO_NOT_MOVER_UNDER_MM) ?
                                            node.radius + support_extrusion_width / 2. :
                                            std::max(node.radius, std::min(next_node->radius, dist_to_outer));
                get_max_move_dist(next_node);
                result.add(next_node);
            });
        size_t next_layer_node_count = 0;
        for (const PropagationResult& result : propagation_results)
            next_layer_node_count += result.size();
        for (const std::vector<SupportNode*>& merged_nodes : merged_nodes_by_group)
            next_layer_node_count += merged_nodes.size();
        contact_nodes[layer_nr_next].reserve(
            contact_nodes[layer_nr_next].size() + next_layer_node_count);
        size_t result_index = 0;
        for (size_t group_index = 0; group_index < propagation_nodes_by_group.size(); ++group_index) {
            const std::vector<SupportNode*>& merged_nodes = merged_nodes_by_group[group_index];
            contact_nodes[layer_nr_next].insert(contact_nodes[layer_nr_next].end(), merged_nodes.begin(), merged_nodes.end());
            for (size_t node_index = 0; node_index < propagation_nodes_by_group[group_index].size(); ++node_index) {
                const PropagationResult& result = propagation_results[result_index++];
                if (result.first_node != nullptr)
                    contact_nodes[layer_nr_next].push_back(result.first_node);
                contact_nodes[layer_nr_next].insert(
                    contact_nodes[layer_nr_next].end(), result.additional_nodes.begin(), result.additional_nodes.end());
            }
        }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
        if (contact_nodes[layer_nr].empty() == false) {
            draw_contours_and_nodes_to_svg(debug_out_path("contact_points_%.2f.svg", contact_nodes[layer_nr][0]->print_z),
                                           get_collision(0, obj_layer_nr_next), get_avoidance(branch_radius_temp, obj_layer_nr),
                                           m_ts_data->m_layer_outlines[obj_layer_nr], contact_nodes[layer_nr], contact_nodes[layer_nr_next],
                                           {"overhang", "avoid", "outline"}, {"blue", "red", "yellow"});

            BOOST_LOG_TRIVIAL(debug) << "drop_nodes layer->next " << layer_nr << "->" << layer_nr_next << ", print_z=" << print_z
                                     << ", num points: " << contact_nodes[layer_nr].size() << "->" << contact_nodes[layer_nr_next].size();
            for (size_t i = 0; i < std::min(size_t(5), contact_nodes[layer_nr].size()); i++) {
                auto& node = contact_nodes[layer_nr][i];
                BOOST_LOG_TRIVIAL(debug) << "\t node " << i << ", pos=" << node->position << ", move = " << node->movement;
            }
        }
#endif

        // Prune all branches that couldn't find support on either the model or the buildplate (resulting in 'mid-air' branches).
        for (; !unsupported_branch_leaves.empty(); unsupported_branch_leaves.pop_back()) {
            const auto&  entry  = unsupported_branch_leaves.back();
            SupportNode* i_node = entry.second;
            for (; i_node != nullptr; i_node = i_node->parent) {
                size_t i_layer = i_node->obj_layer_nr;
                {
                    // update the parent-child chain
                    if (i_node->parent) {
                        i_node->parent->child = i_node->child;
                        for (SupportNode* parent : i_node->parents) {
                            if (parent->child == i_node)
                                parent->child = i_node->child;
                        }
                    }
                    if (i_node->child) {
                        i_node->child->parent = i_node->parent;
                        auto it               = std::find(i_node->child->parents.begin(), i_node->child->parents.end(), i_node);
                        if (it != i_node->child->parents.end())
                            i_node->child->parents.erase(it);
                        if (!i_node->parents.empty())
                            append(i_node->child->parents, i_node->parents);
                    }
                    i_node->is_processed = true; // mark to be deleted later
                    cleanup_needed = true;

                    for (SupportNode* neighbour : i_node->merged_neighbours) {
                        if (neighbour && !neighbour->is_processed)
                            unsupported_branch_leaves.push_front({i_layer, neighbour});
                    }
                }
            }
        }
        // Keep deletion timing and stable vector order; skip only when no node has been marked.
        if (cleanup_needed) {
            for (auto& layer_contact_nodes : contact_nodes) {
                if (!layer_contact_nodes.empty())
                    layer_contact_nodes.erase(std::remove_if(layer_contact_nodes.begin(), layer_contact_nodes.end(),
                                                             [](SupportNode* node) { return node->is_processed; }),
                                              layer_contact_nodes.end());
            }
            cleanup_needed = false;
        }
    }
    report_progress(propagating_text, total_propagation_layers, total_propagation_layers, true);

    BOOST_LOG_TRIVIAL(debug) << "after m_avoidance_cache.size()=" << m_ts_data->m_avoidance_cache.size();
}

void TreeSupport::smooth_nodes()
{
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
        if (curr_layer_nodes.empty())
            continue;
        for (SupportNode* node : curr_layer_nodes) {
            node->is_processed = false;
        }
    }

    const double support_line_width = support_material_flow(m_object).width();
    float max_move = scale_(support_line_width / 2);
    // if the branch is very tall, the tip also needs extra wall
    float thresh_tall_branch = 100;
    float thresh_dist_to_top = 30;

    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
        if (curr_layer_nodes.empty())
            continue;
        for (SupportNode* node : curr_layer_nodes) {
            if (!node->is_processed) {
                std::vector<Point>        pts;
                std::vector<double>       radii;
                std::vector<SupportNode*> branch;
                SupportNode*              p_node       = node;
                float                     total_height = 0;
                // add a fixed head if it's not a polygon node, see STUDIO-4403
                // Polygon node can't be added because the move distance might be huge, making the nodes in between jump and dangling
                if (node->child && node->child->type != ePolygon) {
                    pts.push_back(p_node->child->position);
                    radii.push_back(p_node->child->radius);
                    branch.push_back(p_node->child);
                    total_height += p_node->child->height;
                }
                do {
                    pts.push_back(p_node->position);
                    radii.push_back(p_node->radius);
                    branch.push_back(p_node);
                    total_height += p_node->height;
                    p_node = p_node->parent;
                } while (p_node && !p_node->is_processed);
                if (pts.size() < 3)
                    continue;

                std::vector<Point>  pts1   = pts;
                std::vector<double> radii1 = radii;
                // TODO here we assume layer height gap is constant. If not true, need to consider height jump
                const int iterations = 100;
                for (size_t k = 0; k < iterations; k++) {
                    for (size_t i = 1; i < pts.size() - 1; i++) {
                        Point pt  = (pts[i - 1] + pts[i] + pts[i + 1]) / 3;
                        pts1[i]   = pt;
                        radii1[i] = (radii[i - 1] + radii[i] + radii[i + 1]) / 3;
                        if (k == iterations - 1) {
                            branch[i]->position        = pt;
                            branch[i]->radius          = radii1[i];
                            branch[i]->movement        = (pts[i + 1] - pts[i - 1]) / 2;
                            branch[i]->is_processed    = true;
                            branch[i]->overhang_degree = std::min(10.0, unscale_((branch[i]->movement).cast<double>().norm()) /
                                                                            support_line_width * 10);
                            if (branch[i]->parents.size() > 1 ||
                                (branch[i]->movement.x() > max_move || branch[i]->movement.y() > max_move) ||
                                (total_height > thresh_tall_branch && branch[i]->dist_mm_to_top < thresh_dist_to_top))
                                branch[i]->need_extra_wall = true;
                            BOOST_LOG_TRIVIAL(trace) << "smooth_nodes: layer_nr=" << layer_nr << ", i=" << i << ", pt=" << pt
                                                     << ", movement=" << branch[i]->movement << ", radius=" << branch[i]->radius;
                        }
                    }
                    if (k < iterations - 1) {
                        std::swap(pts, pts1);
                        std::swap(radii, radii1);
                    }
                }
                // interpolate need_extra_wall in the end
                int idx_first_double_wall = -1;
                int idx_last_double_wall  = -1;
                for (size_t i = 0; i < pts.size(); i++) {
                    if (branch[i]->need_extra_wall) {
                        if (idx_first_double_wall < 0)
                            idx_first_double_wall = i;
                        idx_last_double_wall = i;
                    }
                }
                if (idx_last_double_wall >= 0 && idx_first_double_wall >= 0 && idx_last_double_wall > idx_first_double_wall) {
                    for (size_t i = idx_first_double_wall + 1; i < idx_last_double_wall; i++)
                        branch[i]->need_extra_wall = true;
                }
            }
        }
    }
}

std::vector<LayerHeightData> TreeSupport::plan_layer_heights()
{
    std::vector<LayerHeightData> layer_heights;
    std::map<coordf_t, coordf_t> z_heights; // print_z:height
    if (!m_support_params.independent_layer_height) {
        layer_heights.resize(m_object->layer_count());
        for (int layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
            z_heights[m_object->get_layer(layer_nr)->print_z] = m_object->get_layer(layer_nr)->height;
            layer_heights[layer_nr] = {m_object->get_layer(layer_nr)->print_z, m_object->get_layer(layer_nr)->height, size_t(layer_nr)};
        }
    } else {
        const coordf_t               max_layer_height = m_slicing_params.max_suport_layer_height;
        const coordf_t               min_layer_height = m_slicing_params.min_layer_height;
        std::map<coordf_t, coordf_t> bounds; // print_z: height
        // Keep first layer still
        bounds[m_object->get_layer(0)->print_z] = {m_object->get_layer(0)->height};
        std::vector<float> obj_layer_zs;
        obj_layer_zs.reserve(m_object->layer_count());
        for (const Layer* l : m_object->layers())
            obj_layer_zs.emplace_back((float) l->print_z);
        z_heights[m_object->get_layer(0)->print_z] = m_object->get_layer(0)->height;
        // Collect top contact layers
        for (int layer_nr = 1; layer_nr < contact_nodes.size(); layer_nr++) {
            if (!contact_nodes[layer_nr].empty()) {
                coordf_t print_z = contact_nodes[layer_nr].front()->print_z;
                coordf_t height  = contact_nodes[layer_nr].front()->height;
                // insertion will fail if there is already a key of print_z, so no need to check
                bounds.insert({print_z, height});
                bounds.insert({print_z - height, 0}); // the bottom_z of the layer
            }
        }

        auto it1 = bounds.begin();
        auto it2 = std::next(it1);
        for (; it2 != bounds.end(); it2++) {
            coordf_t z2   = it2->first;
            coordf_t h2   = it2->second;
            coordf_t z1   = it1->first;
            coordf_t h1   = it1->second;
            coordf_t dist = z2 - z1;
            if (dist < min_layer_height - EPSILON)
                continue;

            BOOST_LOG_TRIVIAL(trace) << format("plan_layer_heights0 (%.2f,%.2f)->(%.2f,%.2f): ", z1, h1, z2, h2);

            // Insert intermediate layers.
            size_t   n_layers_extra = size_t(ceil(dist / max_layer_height));
            coordf_t step           = dist / coordf_t(n_layers_extra);
            coordf_t print_z        = z1 + step;
            for (int i = 0; i < n_layers_extra; i++, print_z += step) {
                z_heights[print_z] = step;
                BOOST_LOG_TRIVIAL(debug) << "plan_layer_heights add entry print_z, height: " << print_z << " " << step;
            }
            it1 = it2;
        }

        // map z_heights to layer_heights
        int    i            = 0;
        size_t obj_layer_nr = 0;
        layer_heights.resize(z_heights.size());
        for (auto it = z_heights.begin(); it != z_heights.end(); it++, i++) {
            coordf_t print_z = it->first;
            coordf_t height  = it->second;
            while (obj_layer_nr < obj_layer_zs.size() && obj_layer_zs[obj_layer_nr] < print_z - height / 2)
                obj_layer_nr++;
            layer_heights[i] = {print_z, height, obj_layer_nr};
        }
    }

    // add support layers according to layer_heights
    int support_layer_nr = m_raft_layers;
    for (size_t i = 0; i < layer_heights.size(); i++, support_layer_nr++) {
        SupportLayer* ts_layer = m_object->add_tree_support_layer(support_layer_nr, layer_heights[i].print_z, layer_heights[i].height,
                                                                  layer_heights[i].print_z);
        if (ts_layer->id() > m_raft_layers) {
            SupportLayer* lower_layer = m_object->get_support_layer(ts_layer->id() - 1);
            if (lower_layer) {
                lower_layer->upper_layer = ts_layer;
                ts_layer->lower_layer    = lower_layer;
            }
        }
    }

    // re-distribute contact_nodes to support layers
    decltype(contact_nodes) contact_nodes2(support_layer_nr);
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        if (contact_nodes[layer_nr].empty())
            continue;
        SupportNode* node1 = contact_nodes[layer_nr].front();
        auto         it    = std::min_element(layer_heights.begin(), layer_heights.end(),
                                              [node1](const LayerHeightData& l1, const LayerHeightData& l2) {
                                       return std::abs(l1.print_z - node1->print_z) < std::abs(l2.print_z - node1->print_z);
                                   });
        if (it == layer_heights.end())
            it = std::prev(it);
        int layer_nr2 = std::distance(layer_heights.begin(), it);
        contact_nodes2[layer_nr2].insert(contact_nodes2[layer_nr2].end(), contact_nodes[layer_nr].begin(), contact_nodes[layer_nr].end());
    }
    contact_nodes = contact_nodes2;

    // adjust contact nodes' distance_to_top and support_roof_layers_below according to layer_heights
    // In case of very large top z distance, one gap layer is not enough, we need to split it into multiple layers
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        if (contact_nodes[layer_nr].empty())
            continue;
        SupportNode* node1 = contact_nodes[layer_nr].front();
        BOOST_LOG_TRIVIAL(debug) << format("plan_layer_heights node1->layer_nr,printz,height,distance_to_top: %d, %.2f,%.2f, %d", layer_nr,
                                           node1->print_z, node1->height, node1->distance_to_top)
                                 << ", object_layer_zs[" << layer_heights[layer_nr].obj_layer_nr
                                 << "]=" << m_object->get_layer(layer_heights[layer_nr].obj_layer_nr)->print_z;
        coordf_t new_height = layer_heights[layer_nr].height;
        if (std::abs(node1->height - new_height) < EPSILON)
            continue;
        if (top_z_distance < EPSILON && node1->height < EPSILON)
            continue; // top_z_distance==0, this is soluable interface
        coordf_t accum_height = 0;
        int      num_layers   = 0;
        for (int i = layer_nr; i >= 0; i--) {
            if (layer_heights[i].height > EPSILON) {
                accum_height += layer_heights[i].height;
                num_layers++;
                if (accum_height > node1->height - EPSILON)
                    break;
            }
        }
        BOOST_LOG_TRIVIAL(debug) << format("plan_layer_heights adjust node's height print_z[%d]=%.2f: (%.3f,%d)->(%.3f,%.3f,%d)", layer_nr,
                                           node1->print_z, node1->height, node1->distance_to_top, new_height, accum_height, -num_layers);
        for (SupportNode* node : contact_nodes[layer_nr]) {
            node->height          = new_height;
            node->distance_to_top = -num_layers;
            node->support_roof_layers_below += num_layers - 1;
        }
    }

    // log layer_heights
    for (size_t i = 0; i < layer_heights.size(); i++) {
        // if (layer_heights[i].height > EPSILON)
        BOOST_LOG_TRIVIAL(trace) << format("plan_layer_heights[%d] print_z, height: %.2f, %.2f", i, layer_heights[i].print_z,
                                           layer_heights[i].height);
    }
    return layer_heights;
}

void TreeSupport::generate_contact_points()
{
    const PrintObjectConfig& config             = m_object->config();
    const coordf_t           point_spread       = scale_(config.tree_support_branch_distance.value);
    const coordf_t           max_bridge_length  = scale_(config.max_bridge_length.value);
    coord_t                  radius_scaled      = scale_(base_radius);
    bool                     on_buildplate_only = m_object_config->support_on_build_plate_only.value;
    const bool               roof_enabled       = config.support_interface_top_layers.value > 0;
    const bool               force_tip_to_roof  = roof_enabled && m_support_params.soluble_interface;
    const coordf_t           extrusion_width    = support_material_flow(m_object).width();

    // First generate grid points to cover the entire area of the print.
    BoundingBox      bounding_box      = m_object->bounding_box();
    const Point      bounding_box_size = bounding_box.max - bounding_box.min;
    constexpr double rotate_angle      = 22.0 / 180.0 * M_PI;

    const auto  center       = bounding_box_middle(bounding_box);
    const auto  sin_angle    = std::sin(rotate_angle);
    const auto  cos_angle    = std::cos(rotate_angle);
    const Point rotated_dims = Point(bounding_box_size(0) * cos_angle + bounding_box_size(1) * sin_angle,
                                     bounding_box_size(0) * sin_angle + bounding_box_size(1) * cos_angle) /
                               2;

    std::vector<Point> grid_points;
    coordf_t           sample_step = std::max(point_spread, max_bridge_length / 2);
    for (auto x = -rotated_dims(0); x < rotated_dims(0); x += sample_step) {
        for (auto y = -rotated_dims(1); y < rotated_dims(1); y += sample_step) {
            Point pt(x, y);
            pt.rotate(cos_angle, sin_angle);
            pt += center;
            if (bounding_box.contains(pt)) {
                grid_points.push_back(pt);
            }
        }
    }

    const coordf_t layer_height   = m_resolved_support_flow ? m_slicing_params.layer_height : config.layer_height.value;
    coordf_t       z_distance_top = this->top_z_distance;
    //  if (!m_support_params.independent_layer_height) {
    //      z_distance_top = round(z_distance_top / layer_height) * layer_height;
    //  // BBS: add extra distance if thick bridge is enabled
    //  // Note: normal support uses print_z, but tree support uses integer layers, so we need to subtract layer_height
    //  if (!m_slicing_params.soluble_interface && m_object_config->thick_bridges) {
    //      z_distance_top += m_object->layers()[0]->regions()[0]->region().bridging_height_avg(m_object->print()->config()) - layer_height;
    //}
    //  }
    const int z_distance_top_layers = round_up_divide(scale_(z_distance_top), scale_(layer_height)) +
                                      1; // Support must always be 1 layer below overhang.
    int gap_layers = z_distance_top == 0 ? 0 : 1;

    size_t support_roof_layers = config.support_interface_top_layers.value;
    if (support_roof_layers > 0)
        support_roof_layers += 1; // BBS: add a normal support layer below interface (if we have interface)
    coordf_t thresh_angle = std::min(89.f, config.support_threshold_angle.value < EPSILON ? 30.f : config.support_threshold_angle.value);
    coordf_t half_overhang_distance = scale_(tan(thresh_angle * M_PI / 180.0) * layer_height / 2);
    coordf_t xy_expansion           = scale_(config.support_expansion.value);
    if (m_support_params.soluble_interface && xy_expansion < EPSILON)
        xy_expansion = scale_(2);

    // fix bug of generating support for very thin objects
    if (m_object->layers().size() <= z_distance_top_layers + 1)
        return;

    contact_nodes.clear();
    contact_nodes.resize(m_object->layers().size());

    tbb::spin_mutex mtx;

    // add vertical enforcer points
    std::vector<float>                                zs = zs_from_layers(m_object->layers());
    std::vector<std::vector<std::pair<Point, Point>>> vertical_enforcer_points_by_layers(m_object->layer_count());
    // This cleanup is a guard for pathological painted meshes, not part of normal painted-support geometry generation.
    constexpr double                                  vertical_enforcer_cleanup_grid_size_mm = 0.5;
    constexpr size_t                                  vertical_enforcer_cleanup_trigger_points_per_layer = 500;
    const coord_t                                     vertical_enforcer_grid_size =
        scaled<coord_t>(vertical_enforcer_cleanup_grid_size_mm);
    for (auto& pt_and_normal : m_vertical_enforcer_points) {
        auto pt     = pt_and_normal.first;
        auto normal = pt_and_normal.second; // normal seems useless
        auto iter   = std::lower_bound(zs.begin(), zs.end(), pt.z());
        if (iter != zs.end()) {
            size_t layer_nr = iter - zs.begin();
            if (layer_nr > 0 && layer_nr < contact_nodes.size()) {
                const Point point = to_2d(pt).cast<coord_t>();
                vertical_enforcer_points_by_layers[layer_nr].push_back({point, scaled(to_2d(normal))});
            }
        }
    }
    for (size_t layer_nr = 0; layer_nr < vertical_enforcer_points_by_layers.size(); ++layer_nr) {
        auto& layer_points = vertical_enforcer_points_by_layers[layer_nr];
        if (layer_points.size() <= vertical_enforcer_cleanup_trigger_points_per_layer)
            continue;

        std::unordered_set<uint64_t>         seen_cells;
        std::vector<std::pair<Point, Point>> deduplicated;
        deduplicated.reserve(layer_points.size());
        for (const auto& point_and_normal : layer_points) {
            if (seen_cells.insert(vertical_enforcer_grid_cell_key(point_and_normal.first, vertical_enforcer_grid_size)).second)
                deduplicated.emplace_back(point_and_normal);
        }
        layer_points = std::move(deduplicated);
    }

    int                                   nonempty_layers = 0;
    tbb::concurrent_vector<Slic3r::Vec3f> all_nodes;
    tbb::parallel_for(tbb::blocked_range<size_t>(1, m_object->layers().size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
            if (m_object->print()->canceled())
                break;
            Layer* layer      = m_object->get_layer(layer_nr);
            auto&  curr_nodes = contact_nodes[layer_nr - 1];

            std::unordered_set<Point, PointHash> already_inserted;
            auto                                 bottom_z      = m_object->get_layer(layer_nr)->bottom_z();
            bool                                 added         = false; // Did we add a point this way?
            bool                                 is_sharp_tail = false;

            auto insert_point = [&](Point pt, const ExPolygon& overhang, double radius, bool force_add = false, bool add_interface = true) {
                Point        hash_pos     = pt / ((radius_scaled + 1) / 1);
                SupportNode* contact_node = nullptr;
                if (force_add || !already_inserted.count(hash_pos)) {
                    already_inserted.emplace(hash_pos);
                    bool   to_buildplate = true;
                    size_t roof_layers   = add_interface ? support_roof_layers : 0;
                    // add a new node as a virtual node which acts as the invisible gap between support and object
                    // distance_to_top=-1: it's virtual
                    // print_z=object_layer->bottom_z: it directly contacts the bottom
                    // height=z_distance_top: it's height is exactly the gap distance
                    // dist_mm_to_top=0: it directly contacts the bottom
                    if (bottom_z - z_distance_top < m_object->get_layer(0)->print_z)
                        return contact_node; // dont add it if overlapping with the initial layer
                    contact_node           = m_ts_data->create_node(pt, -gap_layers, layer_nr - 1, roof_layers + (gap_layers > 0 ? 1 : 0),
                                                                    to_buildplate, SupportNode::NO_PARENT, bottom_z, z_distance_top, 0, radius);
                    contact_node->overhang    = overhang;
                    contact_node->origin_area = overhang.area();
                    contact_node->is_sharp_tail = is_sharp_tail;
                    curr_nodes.emplace_back(contact_node);
                    added = true;
                };
                return contact_node;
            };

            for (const auto& overhang_with_type : layer->loverhangs_with_type) {
                const auto& overhang_part      = overhang_with_type.first;
                const auto& overhang_type      = overhang_with_type.second;
                is_sharp_tail                  = overhang_type & OverhangType::SharpTail;
                const bool is_manual_enforcer  = overhang_type & OverhangType::Enforced;
                bool        add_interface      = (force_tip_to_roof || area(overhang_part) > minimum_roof_area);
                const auto& relevant_forbidden = get_collision(0, layer_nr - 1);
                ExPolygons  overhangs{overhang_part};
                ExPolygons  overhangs_regular;
                if (!is_sharp_tail && (config.support_expansion.value > EPSILON))
                    overhangs = safe_offset_inc({overhang_part}, scale_(config.support_expansion.value), relevant_forbidden,
                                                scale_(MIN_BRANCH_RADIUS * 1.75), 0, 1);
                const bool hybrid_normal_overhang =
                    m_support_params.support_style == smsTreeHybrid &&
                    !is_sharp_tail &&
                    ((overhang_type & (BigFlat | ThinPlate)) || area(overhang_part) > SQ(m_support_params.thresh_big_overhang));
                if (hybrid_normal_overhang) {
                    overhangs_regular           = intersection_ex(overhangs, offset_ex(m_ts_data->m_layer_outlines_below[layer_nr - 1],
                                                                                       scale_(config.support_object_xy_distance.value)));
                    ExPolygons overhangs_normal = offset2_ex(diff_ex({overhang_part}, overhangs_regular), scale_(extrusion_width),
                                                             -scale_(extrusion_width));
                    if (add_interface && xy_expansion > EPSILON && !is_sharp_tail)
                        overhangs_normal = safe_offset_inc(overhangs_normal, xy_expansion,
                                                           offset_ex(m_ts_data->m_layer_outlines_below[layer_nr - 1],
                                                                     scale_(config.support_object_xy_distance.value)),
                                                           scale_(MIN_BRANCH_RADIUS * 1.75), 0, 1);
                    // if the outside area is still big, we can need normal nodes
                    coord_t    gap_width = scale_(extrusion_width / 2.) + scale_(m_ts_data->m_xy_distance);
                    ExPolygons overhangs_normal_split;
                    for (auto& overhang : overhangs_normal) {
                        ExPolygons sub_overhangs = overhang.split_expoly_with_holes(gap_width, get_collision(0, layer_nr));
                        if (sub_overhangs.size() > 0)
                            for (auto& sub : sub_overhangs)
                                overhangs_normal_split.emplace_back(sub);
                        else
                            overhangs_normal_split.emplace_back(overhang);
                    }
                    for (auto& overhang : overhangs_normal_split) {
                        if (!is_stable(layer->bottom_z(), overhang, 0) || overhang.area() < SQ(scale_(2.))) {
                            ExPolygons unstable_overhangs = intersection_ex({overhang}, overhangs);
                            overhangs_regular.insert(overhangs_regular.end(), unstable_overhangs.begin(), unstable_overhangs.end());
                            continue;
                        }
                        BoundingBox  overhang_bounds = get_extents(overhang);
                        double       radius          = unscale_(overhang_bounds.radius());
                        Point        candidate       = overhang_bounds.center();
                        SupportNode* contact_node    = insert_point(candidate, overhang, radius, true, true);
                        if (!contact_node)
                            continue;
                        if (is_manual_enforcer) {
                            contact_node->is_manual_enforcer = true;
                        }
                        contact_node->type = ePolygon;
                        curr_nodes.emplace_back(contact_node);
                    }
                } else {
                    overhangs_regular = overhangs;
                }

                for (auto& overhang : overhangs_regular) {
                    if (is_sharp_tail && !m_support_params.soluble_interface && overhang.area() < SQ(scale_(2.)))
                        add_interface = false;
                    BoundingBox overhang_bounds = get_extents(overhang);
                    double      radius          = std::clamp(unscale_(overhang_bounds.radius()), MIN_BRANCH_RADIUS, base_radius);
                    // add supports at corners for both auto and manual overhangs, github #2008
                    auto& points = overhang.contour.points;
                    int   nSize  = points.size();
                    for (int i = 0; i < nSize; i++) {
                        auto pt = points[i];
                        auto v1 = (pt - points[(i - 1 + nSize) % nSize]).cast<double>().normalized();
                        auto v2 = (pt - points[(i + 1) % nSize]).cast<double>().normalized();
                        if (v1.dot(v2) > -0.7) { // angle smaller than 135 degrees
                            SupportNode* contact_node = insert_point(pt, overhang, radius, false, add_interface);
                            if (contact_node) {
                                if (is_manual_enforcer) {
                                    contact_node->is_manual_enforcer = true;
                                }
                                contact_node->is_corner = true;
                            }
                        }
                    }

                    // add supports along contours
                    libnest2d::placers::EdgeCache<ExPolygon> edge_cache(overhang);
                    for (size_t i = 0; i < edge_cache.holeCount() + 1; i++) {
                        double step     = point_spread / (i == 0 ? edge_cache.circumference() : edge_cache.circumference(i - 1));
                        double distance = 0;
                        while (distance < 1) {
                            auto         pt           = i == 0 ? edge_cache.coords(distance) : edge_cache.coords(i - 1, distance);
                            SupportNode* contact_node = insert_point(pt, overhang, radius, false, add_interface);
                            if (contact_node && is_manual_enforcer)
                                contact_node->is_manual_enforcer = true;
                            distance += step;
                        }
                    }

                    // don't add inner supports for sharp tails
                    if (is_sharp_tail) {
                        SupportNode* contact_node = insert_point(overhang.contour.centroid(), overhang, radius, false, add_interface);
                        if (contact_node && is_manual_enforcer)
                            contact_node->is_manual_enforcer = true;
                        continue;
                    }

                    // add inner supports
                    overhang_bounds.inflated(-radius_scaled);
                    ExPolygons overhang_inner = offset_ex(overhang, -radius_scaled);
                    for (Point candidate : grid_points) {
                        if (overhang_bounds.contains(candidate)) {
                            // BBS: move_inside_expoly shouldn't be used if candidate is already inside, as it moves point to boundary and
                            // the inside is not well supported!
                            bool is_inside = is_inside_ex(overhang_inner, candidate);
                            if (is_inside) {
                                SupportNode* contact_node = insert_point(candidate, overhang, radius, false, add_interface);
                                if (contact_node && is_manual_enforcer)
                                    contact_node->is_manual_enforcer = true;
                            }
                        }
                    }
                }
            }
            for (auto& pt_and_normal : vertical_enforcer_points_by_layers[layer_nr]) {
                is_sharp_tail                = true; // fake it as sharp tail point so the contact distance will be 0
                auto vertical_enforcer_point = pt_and_normal.first;
                auto node = insert_point(vertical_enforcer_point, ExPolygon(), calc_radius(0.), false, true);
                if (node)
                    node->skin_direction = pt_and_normal.second;
            }
            if (!curr_nodes.empty())
                nonempty_layers++;
            for (auto node : curr_nodes) {
                all_nodes.emplace_back(node->position(0), node->position(1), scale_(node->print_z));
            }
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
            if (!curr_nodes.empty())
                draw_contours_and_nodes_to_svg(debug_out_path("init_contact_points_%.2f.svg", bottom_z), layer->loverhangs,
                                               layer->lslices_extrudable, m_ts_data->m_layer_outlines_below[layer_nr],
                                               contact_nodes[layer_nr], contact_nodes[layer_nr - 1],
                                               {"overhang", "lslices", "outlines_below"});
#endif
        }
    }); // end tbb::parallel_for

    int nNodes         = all_nodes.size();
    avg_node_per_layer = nodes_angle = 0;
    if (nNodes > 0) {
        avg_node_per_layer = nNodes / nonempty_layers;
        // get orientation of nodes by line fitting
        // line: y=kx+b, where
        //       k=tan(nodes_angle)=(n\sum{xy}-\sum{x}\sum{y})/(n\sum{x^2}-\sum{x}^2)
        float mx = 0, my = 0, mxy = 0, mx2 = 0;
        for (auto& pt : all_nodes) {
            float x = unscale_(pt(0));
            float y = unscale_(pt(1));
            mx += x;
            my += y;
            mxy += x * y;
            mx2 += x * x;
        }
        nodes_angle = atan2(nNodes * mxy - mx * my, nNodes * mx2 - SQ(mx));

        BOOST_LOG_TRIVIAL(info) << "avg_node_per_layer=" << avg_node_per_layer << ", nodes_angle=" << nodes_angle;
    }
}

void TreeSupport::insert_dropped_node(std::vector<SupportNode*>& nodes_layer, SupportNode* p_node)
{
    std::vector<SupportNode*>::iterator conflicting_node_it = std::find(nodes_layer.begin(), nodes_layer.end(), p_node);
    if (conflicting_node_it == nodes_layer.end()) // No conflict.
    {
        nodes_layer.emplace_back(p_node);
        return;
    }

    SupportNode* conflicting_node               = *conflicting_node_it;
    conflicting_node->distance_to_top           = std::max(conflicting_node->distance_to_top, p_node->distance_to_top);
    conflicting_node->support_roof_layers_below = std::max(conflicting_node->support_roof_layers_below, p_node->support_roof_layers_below);
}

TreeSupportData::TreeSupportData(const PrintObject& object, coordf_t xy_distance, coordf_t radius_sample_resolution)
    : m_xy_distance(xy_distance), m_radius_sample_resolution(radius_sample_resolution)
{
    branch_scale_factor = tan(object.config().tree_support_branch_angle.value * M_PI / 180.);
    clear_nodes();
    m_max_move_distances.resize(object.layers().size(), 0);
    m_layer_outlines.resize(object.layers().size());
    m_layer_outlines_below.resize(object.layer_count());
    ExPolygons machine_border;
    ExPolygon  m_machine_border;

    // cal m_machine_border twice, this may happen before TreeSupport builds
    m_machine_border.contour = get_bed_shape_with_excluded_area(object.print()->config());
    Vec3d plate_offset       = object.print()->get_plate_origin();
    // align with the centered object in current plate (may not be the 1st plate, so need to add the plate offset)
    m_machine_border.translate(Point(scale_(plate_offset(0)), scale_(plate_offset(1))) - object.instances().front().shift);

    if (!m_machine_border.empty()) {
        Polygon hole(m_machine_border.contour);
        hole.reverse();
        ExPolygon machine_outline(offset(m_machine_border.contour, scale_(1000))[0], hole);
        machine_border = machine_outline.split_expoly_with_holes(scale_(1.), {m_machine_border});
    }

    for (std::size_t layer_nr = 0; layer_nr < object.layers().size(); ++layer_nr) {
        const Layer* layer             = object.get_layer(layer_nr);
        m_max_move_distances[layer_nr] = layer->height * branch_scale_factor;
        ExPolygons& outline            = m_layer_outlines[layer_nr];
        outline.clear();
        outline.reserve(layer->lslices.size());
        for (const ExPolygon& poly : layer->lslices) {
            append(outline, union_ex_2(poly.simplify_p(scale_(m_radius_sample_resolution))));
        }
        append(outline, machine_border);

        if (layer_nr == 0)
            m_layer_outlines_below[layer_nr] = outline;
        else {
            m_layer_outlines_below[layer_nr] = m_layer_outlines_below[layer_nr - 1];
            m_layer_outlines_below[layer_nr].insert(m_layer_outlines_below[layer_nr].end(), outline.begin(), outline.end());
            if (layer_nr % 10 == 0)
                m_layer_outlines_below[layer_nr] = union_ex_2(m_layer_outlines_below[layer_nr]);
        }
    }
}

const ExPolygons& TreeSupportData::get_collision(coordf_t radius, size_t layer_nr) const
{
    radius = ceil_radius(radius);
    RadiusLayerPair   key{radius, layer_nr};
    const auto        it        = m_collision_cache.find(key);
    const ExPolygons& collision = it != m_collision_cache.end() ? it->second : calculate_collision(key);
    return collision;
}

const ExPolygons& TreeSupportData::get_avoidance(coordf_t radius, size_t layer_nr, int recursions) const
{
    radius = ceil_radius(radius);
    RadiusLayerPair   key{radius, layer_nr, recursions};
    const auto        it        = m_avoidance_cache.find(key);
    const ExPolygons& avoidance = it != m_avoidance_cache.end() ? it->second : calculate_avoidance(key);

    return avoidance;
}

Polygons TreeSupportData::get_contours(size_t layer_nr) const
{
    Polygons contours;
    for (const ExPolygon expoly : m_layer_outlines[layer_nr]) {
        contours.push_back(expoly.contour);
    }

    return contours;
}

Polygons TreeSupportData::get_contours_with_holes(size_t layer_nr) const
{
    Polygons contours;
    for (const ExPolygon expoly : m_layer_outlines[layer_nr]) {
        for (int i = 0; i < expoly.num_contours(); i++)
            contours.push_back(expoly.contour_or_hole(i));
    }
    return contours;
}

SupportNode* TreeSupportData::create_node(const Point  position,
                                          const int    distance_to_top,
                                          const int    obj_layer_nr,
                                          const int    support_roof_layers_below,
                                          const bool   to_buildplate,
                                          SupportNode* parent,
                                          coordf_t     print_z_,
                                          coordf_t     height_,
                                          coordf_t     dist_mm_to_top_,
                                          coordf_t     radius_)
{
    // this function may be called from multiple threads, need to lock
    m_mutex.lock();
    std::unique_ptr<SupportNode> node    = std::make_unique<SupportNode>(position, distance_to_top, obj_layer_nr, support_roof_layers_below,
                                                                         to_buildplate, parent, print_z_, height_, dist_mm_to_top_, radius_);
    SupportNode*                 raw_ptr = node.get();
    contact_nodes.emplace_back(std::move(node));
    m_mutex.unlock();
    if (parent)
        raw_ptr->movement = position - parent->position;
    return raw_ptr;
}

void TreeSupportData::clear_nodes()
{
    tbb::spin_mutex::scoped_lock guard(m_mutex);
    contact_nodes.clear();
}

coordf_t TreeSupportData::ceil_radius(coordf_t radius) const
{
    size_t   factor  = (size_t) (radius / m_radius_sample_resolution);
    coordf_t remains = radius - m_radius_sample_resolution * factor;
    if (remains > EPSILON) {
        return radius + m_radius_sample_resolution - remains;
    } else {
        return radius;
    }
}

const ExPolygons& TreeSupportData::calculate_collision(const RadiusLayerPair& key) const
{
    assert(key.layer_nr < m_layer_outlines.size());

    ExPolygons collision_areas = std::move(offset_ex(m_layer_outlines[key.layer_nr], scale_(key.radius + m_xy_distance)));
    collision_areas            = expolygons_simplify(collision_areas, scale_(m_radius_sample_resolution));
    // collision_areas.emplace_back(m_machine_border);
    const auto ret = m_collision_cache.insert({key, std::move(collision_areas)});
    return ret.first->second;
}

const ExPolygons& TreeSupportData::calculate_avoidance(const RadiusLayerPair& key) const
{
    const auto& radius   = key.radius;
    const auto& layer_nr = key.layer_nr;
    ExPolygons  avoidance_areas;
    if (layer_nr > 0) {
        // Avoidance for a given layer depends on all layers beneath it so could have very deep recursion depths if
        // called at high layer heights. We can limit the reqursion depth to N by checking if the layer N
        // below the current one exists and if not, forcing the calculation of that layer. This may cause another recursion
        // if the layer at 2N below the current one but we won't exceed our limit unless there are N*N uncalculated layers
        // below our current one.
        constexpr auto max_recursion_depth = 100;
        // Check if we would exceed the recursion limit by trying to process this layer
        if (layer_nr >= max_recursion_depth && m_avoidance_cache.find({radius, layer_nr - max_recursion_depth}) == m_avoidance_cache.end()) {
            // Force the calculation of the layer `max_recursion_depth` below our current one, ignoring the result.
            get_avoidance(radius, layer_nr - max_recursion_depth);
        }

        avoidance_areas = std::move(offset_ex(get_avoidance(radius, layer_nr - 1), scale_(-m_max_move_distances[layer_nr - 1])));
    }
    const ExPolygons& collision = get_collision(radius, layer_nr);
    avoidance_areas.insert(avoidance_areas.end(), collision.begin(), collision.end());
    avoidance_areas = std::move(union_ex(avoidance_areas));
    auto ret        = m_avoidance_cache.insert({key, std::move(avoidance_areas)});
    // assert(ret.second);
    //  BOOST_LOG_TRIVIAL(debug) << format("calculate_avoidance: radius=%.2f, layer_nr=%d, recursions=%d, avoidance_areas=%d", radius,
    //  layer_nr, key.recursions,
    //                                     avoidance_areas.size());
    //  boost::log::core::get()->flush();

    return ret.first->second;
}

} // namespace Slic3r
