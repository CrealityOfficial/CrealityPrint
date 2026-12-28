#include "SurfacePaintGeometry.hpp"

#include "SurfacePaintCoverage.hpp"
#include "SurfacePaintTypes.hpp"

#include <Eigen/SVD>

#include <algorithm>
#include <cmath>
#include <limits>
#include <array>
#include <cstdint>

namespace Slic3r {

namespace {

using SurfacePaintVec3d = Eigen::Vector3d;

// Distance helpers use double precision so very thin source triangles are not
// flattened by an intermediate float conversion before relation testing.

SurfacePaintVec3d to_vec3d(const Vec3f& value)
{
    return value.cast<double>();
}

SurfacePaintVec3d to_vec3d(const std::array<float, 3>& value)
{
    return SurfacePaintVec3d(static_cast<double>(value[0]),
                 static_cast<double>(value[1]),
                 static_cast<double>(value[2]));
}

double point_segment_distance_squared(const SurfacePaintVec3d& point,
                                      const SurfacePaintVec3d& segment_a,
                                      const SurfacePaintVec3d& segment_b)
{
    const SurfacePaintVec3d edge = segment_b - segment_a;
    const double edge_length_squared = edge.squaredNorm();
    if (!(edge_length_squared > 0.0))
        return (point - segment_a).squaredNorm();
    const double t = std::clamp((point - segment_a).dot(edge) / edge_length_squared, 0.0, 1.0);
    return (point - (segment_a + t * edge)).squaredNorm();
}

double point_triangle_distance_squared(const SurfacePaintVec3d& point,
                                       const SurfacePaintVec3d& triangle_a,
                                       const SurfacePaintVec3d& triangle_b,
                                       const SurfacePaintVec3d& triangle_c)
{
    const SurfacePaintVec3d ab = triangle_b - triangle_a;
    const SurfacePaintVec3d ac = triangle_c - triangle_a;
    const SurfacePaintVec3d ap = point - triangle_a;
    const double d1 = ab.dot(ap);
    const double d2 = ac.dot(ap);
    if (d1 <= 0.0 && d2 <= 0.0)
        return ap.squaredNorm();

    const SurfacePaintVec3d bp = point - triangle_b;
    const double d3 = ab.dot(bp);
    const double d4 = ac.dot(bp);
    if (d3 >= 0.0 && d4 <= d3)
        return bp.squaredNorm();

    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        const double v = d1 / (d1 - d3);
        return (point - (triangle_a + v * ab)).squaredNorm();
    }

    const SurfacePaintVec3d cp = point - triangle_c;
    const double d5 = ab.dot(cp);
    const double d6 = ac.dot(cp);
    if (d6 >= 0.0 && d5 <= d6)
        return cp.squaredNorm();

    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        const double w = d2 / (d2 - d6);
        return (point - (triangle_a + w * ac)).squaredNorm();
    }

    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return (point - (triangle_b + w * (triangle_c - triangle_b))).squaredNorm();
    }

    const SurfacePaintVec3d normal = ab.cross(ac);
    const double normal_squared = normal.squaredNorm();
    if (!(normal_squared > 0.0)) {
        return std::min({point_segment_distance_squared(point, triangle_a, triangle_b),
                         point_segment_distance_squared(point, triangle_b, triangle_c),
                         point_segment_distance_squared(point, triangle_c, triangle_a)});
    }
    const double signed_distance = normal.dot(ap) / std::sqrt(normal_squared);
    return signed_distance * signed_distance;
}

double segment_segment_distance_squared(const SurfacePaintVec3d& first_a,
                                        const SurfacePaintVec3d& first_b,
                                        const SurfacePaintVec3d& second_a,
                                        const SurfacePaintVec3d& second_b)
{
    const SurfacePaintVec3d u = first_b - first_a;
    const SurfacePaintVec3d v = second_b - second_a;
    const SurfacePaintVec3d w = first_a - second_a;
    const double a = u.dot(u);
    const double b = u.dot(v);
    const double c = v.dot(v);
    const double d = u.dot(w);
    const double e = v.dot(w);
    const double denominator = a * c - b * b;
    double s = 0.0;
    double t = 0.0;

    if (!(a > 1e-24))
        return point_segment_distance_squared(first_a, second_a, second_b);
    if (!(c > 1e-24))
        return point_segment_distance_squared(second_a, first_a, first_b);

    if (denominator > 1e-24) {
        s = std::clamp((b * e - c * d) / denominator, 0.0, 1.0);
        t = (b * s + e) / c;
    } else {
        s = 0.0;
        // Keep the unconstrained parameter: the endpoint cases below must
        // move s along a long edge when the parallel brush segment lies in
        // its interior. Prematurely clamping t pins s to the edge origin and
        // rejects neighbouring cylinder facets during axial capsule strokes.
        t = e / c;
    }
    if (t < 0.0) {
        t = 0.0;
        s = std::clamp(-d / a, 0.0, 1.0);
    } else if (t > 1.0) {
        t = 1.0;
        s = std::clamp((b - d) / a, 0.0, 1.0);
    }
    return (first_a + s * u - (second_a + t * v)).squaredNorm();
}

bool point_in_triangle(const SurfacePaintVec3d& point,
                       const SurfacePaintVec3d& triangle_a,
                       const SurfacePaintVec3d& triangle_b,
                       const SurfacePaintVec3d& triangle_c,
                       double tolerance)
{
    const SurfacePaintVec3d normal = (triangle_b - triangle_a).cross(triangle_c - triangle_a);
    const double normal_length = normal.norm();
    if (!(normal_length > 1e-20))
        return false;
    if (std::abs(normal.dot(point - triangle_a)) > tolerance * normal_length)
        return false;
    const SurfacePaintVec3d v0 = triangle_b - triangle_a;
    const SurfacePaintVec3d v1 = triangle_c - triangle_a;
    const SurfacePaintVec3d v2 = point - triangle_a;
    const double d00 = v0.dot(v0);
    const double d01 = v0.dot(v1);
    const double d11 = v1.dot(v1);
    const double d20 = v2.dot(v0);
    const double d21 = v2.dot(v1);
    const double denominator = d00 * d11 - d01 * d01;
    if (!(denominator > 1e-30))
        return false;
    const double bary_v = (d11 * d20 - d01 * d21) / denominator;
    const double bary_w = (d00 * d21 - d01 * d20) / denominator;
    const double bary_u = 1.0 - bary_v - bary_w;
    return bary_u >= -tolerance && bary_v >= -tolerance && bary_w >= -tolerance;
}

double segment_triangle_distance_squared(const SurfacePaintVec3d& segment_a,
                                         const SurfacePaintVec3d& segment_b,
                                         const SurfacePaintVec3d& triangle_a,
                                         const SurfacePaintVec3d& triangle_b,
                                         const SurfacePaintVec3d& triangle_c,
                                         double tolerance)
{
    const SurfacePaintVec3d direction = segment_b - segment_a;
    const SurfacePaintVec3d normal = (triangle_b - triangle_a).cross(triangle_c - triangle_a);
    const double denominator = normal.dot(direction);
    if (std::abs(denominator) > 1e-24) {
        const double t = normal.dot(triangle_a - segment_a) / denominator;
        if (t >= -tolerance && t <= 1.0 + tolerance &&
            point_in_triangle(segment_a + std::clamp(t, 0.0, 1.0) * direction,
                              triangle_a, triangle_b, triangle_c, tolerance))
            return 0.0;
    }
    return std::min({
        point_triangle_distance_squared(segment_a, triangle_a, triangle_b, triangle_c),
        point_triangle_distance_squared(segment_b, triangle_a, triangle_b, triangle_c),
        segment_segment_distance_squared(segment_a, segment_b, triangle_a, triangle_b),
        segment_segment_distance_squared(segment_a, segment_b, triangle_b, triangle_c),
        segment_segment_distance_squared(segment_a, segment_b, triangle_c, triangle_a)});
}

double point_brush_skeleton_distance_squared(const SurfacePaintVec3d& point,
                                             const PaintBrushFootprint& footprint)
{
    const bool projected = footprint.primitive == PaintBrushPrimitive::Circle ||
                           footprint.primitive == PaintBrushPrimitive::ProjectedCapsule;
    if (projected) {
        const SurfacePaintVec3d normal = to_vec3d(footprint.normal_world).normalized();
        const SurfacePaintVec3d plane_origin = to_vec3d(footprint.start_world);
        const auto project = [&](const SurfacePaintVec3d& value) {
            return value - normal * normal.dot(value - plane_origin);
        };
        return point_segment_distance_squared(project(point), project(plane_origin),
                                              project(to_vec3d(footprint.end_world)));
    }
    return point_segment_distance_squared(point,
                                          to_vec3d(footprint.start_world),
                                          to_vec3d(footprint.end_world));
}

double triangle_brush_skeleton_distance_squared(const SurfacePaintVec3d& triangle_a,
                                                const SurfacePaintVec3d& triangle_b,
                                                const SurfacePaintVec3d& triangle_c,
                                                const PaintBrushFootprint& footprint,
                                                double tolerance)
{
    SurfacePaintVec3d brush_start = to_vec3d(footprint.start_world);
    SurfacePaintVec3d brush_end = to_vec3d(footprint.end_world);
    SurfacePaintVec3d projected_a = triangle_a;
    SurfacePaintVec3d projected_b = triangle_b;
    SurfacePaintVec3d projected_c = triangle_c;
    if (footprint.primitive == PaintBrushPrimitive::Circle ||
        footprint.primitive == PaintBrushPrimitive::ProjectedCapsule) {
        const SurfacePaintVec3d normal = to_vec3d(footprint.normal_world).normalized();
        const SurfacePaintVec3d plane_origin = brush_start;
        const auto project = [&](const SurfacePaintVec3d& value) {
            return value - normal * normal.dot(value - plane_origin);
        };
        brush_start = project(brush_start);
        brush_end = project(brush_end);
        projected_a = project(projected_a);
        projected_b = project(projected_b);
        projected_c = project(projected_c);
    }
    if ((brush_end - brush_start).squaredNorm() <= 1e-24)
        return point_triangle_distance_squared(brush_start, projected_a, projected_b, projected_c);
    return segment_triangle_distance_squared(brush_start, brush_end,
                                             projected_a, projected_b, projected_c,
                                             tolerance);
}

bool triangle_inside_brush(const SurfacePaintVec3d& triangle_a,
                           const SurfacePaintVec3d& triangle_b,
                           const SurfacePaintVec3d& triangle_c,
                           const PaintBrushFootprint& footprint,
                           double radius)
{
    return point_brush_skeleton_distance_squared(triangle_a, footprint) <= radius * radius &&
           point_brush_skeleton_distance_squared(triangle_b, footprint) <= radius * radius &&
           point_brush_skeleton_distance_squared(triangle_c, footprint) <= radius * radius;
}

bool sample_inside_brush(const SurfacePaintVec3d& local_point,
                         const PaintBrushFootprint& footprint,
                         const SurfacePaintTransformMetric& metric,
                         double radius,
                         double tolerance)
{
    const SurfacePaintVec3d world_point = metric.local_to_world_linear * local_point;
    return point_brush_skeleton_distance_squared(world_point, footprint) <=
           (radius + tolerance) * (radius + tolerance);
}

} // namespace

SurfacePaintTransformMetric make_surface_paint_transform_metric(const Transform3d& local_to_world)
{
    SurfacePaintTransformMetric metric;
    metric.local_to_world_linear = local_to_world.linear();
    const Eigen::JacobiSVD<Eigen::Matrix3d> svd(
        metric.local_to_world_linear,
        Eigen::ComputeFullU | Eigen::ComputeFullV);
    metric.min_singular_value = svd.singularValues().minCoeff();

    const bool finite = metric.local_to_world_linear.allFinite() &&
                        std::isfinite(metric.min_singular_value);
    if (!finite || metric.min_singular_value <= 1e-12) {
        metric.valid = false;
        metric.min_singular_value = 0.0;
        return metric;
    }

    metric.world_to_local_linear = metric.local_to_world_linear.inverse();
    metric.local_to_world_normal = metric.world_to_local_linear.transpose();
    metric.valid = metric.world_to_local_linear.allFinite() && metric.local_to_world_normal.allFinite();
    return metric;
}

float surface_paint_conservative_local_radius(const SurfacePaintTransformMetric& metric,
                                              float radius_world)
{
    if (!(radius_world > 0.f) || !std::isfinite(radius_world))
        return 0.f;
    if (!metric.valid || !(metric.min_singular_value > 0.0))
        return std::numeric_limits<float>::max();

    const double radius_local = static_cast<double>(radius_world) / metric.min_singular_value;
    if (!std::isfinite(radius_local))
        return std::numeric_limits<float>::max();
    return static_cast<float>(std::min(radius_local,
                                       static_cast<double>(std::numeric_limits<float>::max())));
}

float paint_conservative_local_radius(const SurfacePaintTransformMetric& metric,
                                      float radius_world)
{
    return surface_paint_conservative_local_radius(metric, radius_world);
}

Vec3f paint_world_to_local_metric(const SurfacePaintTransformMetric& metric,
                                  const Vec3f& world_point)
{
    if (!metric.valid)
        return Vec3f::Zero();
    return (metric.world_to_local_linear * world_point.cast<double>()).cast<float>();
}

PaintFootprintRelation paint_triangle_footprint_relation(
    const PaintBrushFootprint& footprint,
    const Vec3f& triangle_a_local,
    const Vec3f& triangle_b_local,
    const Vec3f& triangle_c_local,
    const SurfacePaintTransformMetric& metric,
    float tolerance_world)
{
    if (!surface_paint_brush_footprint_is_valid(footprint) || !metric.valid ||
        !std::isfinite(tolerance_world) || tolerance_world < 0.f)
        return PaintFootprintRelation::Boundary;

    const SurfacePaintVec3d triangle_a = to_vec3d(surface_paint_local_to_world(metric, triangle_a_local));
    const SurfacePaintVec3d triangle_b = to_vec3d(surface_paint_local_to_world(metric, triangle_b_local));
    const SurfacePaintVec3d triangle_c = to_vec3d(surface_paint_local_to_world(metric, triangle_c_local));
    const double radius = static_cast<double>(footprint.radius_world);
    if (triangle_inside_brush(triangle_a, triangle_b, triangle_c, footprint, radius))
        return PaintFootprintRelation::Inside;

    const double distance_squared = triangle_brush_skeleton_distance_squared(
        triangle_a, triangle_b, triangle_c, footprint, static_cast<double>(tolerance_world));
    return distance_squared <= (radius + static_cast<double>(tolerance_world)) *
                                  (radius + static_cast<double>(tolerance_world))
               ? PaintFootprintRelation::Boundary
               : PaintFootprintRelation::Outside;
}

bool paint_shared_edge_intersects_footprint(
    const PaintBrushFootprint& footprint,
    const Vec3f& edge_a_local,
    const Vec3f& edge_b_local,
    const SurfacePaintTransformMetric& metric,
    float tolerance_world)
{
    if (!surface_paint_brush_footprint_is_valid(footprint) || !std::isfinite(tolerance_world) ||
        tolerance_world < 0.f)
        return true;
    if (!metric.valid)
        return true;

    SurfacePaintVec3d edge_a = to_vec3d(surface_paint_local_to_world(metric, edge_a_local));
    SurfacePaintVec3d edge_b = to_vec3d(surface_paint_local_to_world(metric, edge_b_local));
    SurfacePaintVec3d brush_start = to_vec3d(footprint.start_world);
    SurfacePaintVec3d brush_end = to_vec3d(footprint.end_world);
    if (footprint.primitive == PaintBrushPrimitive::Circle ||
        footprint.primitive == PaintBrushPrimitive::ProjectedCapsule) {
        const SurfacePaintVec3d normal = to_vec3d(footprint.normal_world).normalized();
        const SurfacePaintVec3d plane_origin = brush_start;
        const auto project = [&](const SurfacePaintVec3d& value) {
            return value - normal * normal.dot(value - plane_origin);
        };
        edge_a = project(edge_a);
        edge_b = project(edge_b);
        brush_start = project(brush_start);
        brush_end = project(brush_end);
    }
    const double distance_squared = segment_segment_distance_squared(
        edge_a, edge_b, brush_start, brush_end);
    const double radius = static_cast<double>(footprint.radius_world) + tolerance_world;
    return distance_squared <= radius * radius;
}

uint16_t paint_required_dyadic_level(float triangle_max_edge_world,
                                     float target_cell_size,
                                     uint16_t max_level)
{
    if (!(triangle_max_edge_world > 0.f) || !std::isfinite(triangle_max_edge_world) ||
        !(target_cell_size > 0.f) || !std::isfinite(target_cell_size))
        return max_level;
    const double ratio = static_cast<double>(triangle_max_edge_world) /
                         static_cast<double>(target_cell_size);
    if (ratio <= 1.0)
        return 0;
    const double level = std::ceil(std::log2(ratio));
    if (!std::isfinite(level) || level >= static_cast<double>(max_level))
        return max_level;
    return static_cast<uint16_t>(std::max(0.0, level));
}

PaintCoverageEstimate paint_reference_triangle_coverage(
    const PaintBrushFootprint& footprint,
    const Vec3f& triangle_a_local,
    const Vec3f& triangle_b_local,
    const Vec3f& triangle_c_local,
    const SurfacePaintTransformMetric& metric,
    uint32_t sample_count,
    float tolerance_world)
{
    if (sample_count != 4u && sample_count != 16u)
        return surface_paint_make_coverage_estimate(0.f, 1.f, PaintFootprintRelation::Invalid);

    const PaintFootprintRelation relation = paint_triangle_footprint_relation(
        footprint, triangle_a_local, triangle_b_local, triangle_c_local, metric, tolerance_world);
    if (relation == PaintFootprintRelation::Invalid)
        return surface_paint_make_coverage_estimate(0.f, 1.f, relation);

    const uint32_t side = sample_count == 4u ? 2u : 4u;
    uint32_t inside_count = 0u;
    for (uint32_t i = 0; i < side; ++i) {
        for (uint32_t j = 0; j < side; ++j) {
            const double x = (static_cast<double>(i) + 0.5) / static_cast<double>(side);
            const double y = (static_cast<double>(j) + 0.5) / static_cast<double>(side);
            const double root = std::sqrt(x);
            const double bary_v = 1.0 - root;
            const double bary_w = y * root;
            const double bary_u = 1.0 - bary_v - bary_w;
            const SurfacePaintVec3d local_point = bary_u * to_vec3d(triangle_a_local) +
                                       bary_v * to_vec3d(triangle_b_local) +
                                       bary_w * to_vec3d(triangle_c_local);
            if (sample_inside_brush(local_point, footprint, metric,
                                    static_cast<double>(footprint.radius_world),
                                    static_cast<double>(std::max(0.f, tolerance_world))))
                ++inside_count;
        }
    }

    const float coverage = static_cast<float>(inside_count) / static_cast<float>(sample_count);
    const float error = 1.f / std::sqrt(static_cast<float>(sample_count));
    return surface_paint_make_coverage_estimate(coverage, error, relation);
}

} // namespace Slic3r
