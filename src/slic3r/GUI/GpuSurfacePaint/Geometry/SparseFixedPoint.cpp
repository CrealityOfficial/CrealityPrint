#include "SparseFixedPoint.hpp"

// Shared numeric contract for exact hierarchy working geometry and precision proofs.

#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {

Vec3d least_aligned_axis(const Vec3d& direction)
{
    const Vec3d absolute = direction.cwiseAbs();
    if (absolute.x() <= absolute.y() && absolute.x() <= absolute.z())
        return Vec3d::UnitX();
    if (absolute.y() <= absolute.z())
        return Vec3d::UnitY();
    return Vec3d::UnitZ();
}

bool quantize_nearest(double value, double quantum, int32_t& out)
{
    if (!std::isfinite(value) || !std::isfinite(quantum) || !(quantum > 0.0))
        return false;
    const double scaled = value / quantum;
    if (!std::isfinite(scaled) ||
        scaled < -static_cast<double>(kGpuPaintSparseFixedPointCoordinateLimit) - 0.5 ||
        scaled > static_cast<double>(kGpuPaintSparseFixedPointCoordinateLimit) + 0.5)
        return false;
    const double rounded = std::round(scaled);
    if (rounded < -static_cast<double>(kGpuPaintSparseFixedPointCoordinateLimit) ||
        rounded > static_cast<double>(kGpuPaintSparseFixedPointCoordinateLimit))
        return false;
    out = static_cast<int32_t>(rounded);
    return true;
}

double power_of_two_ceiling(double value)
{
    if (!std::isfinite(value) || !(value > 0.0))
        return 0.0;
    int exponent = 0;
    std::frexp(value, &exponent);
    double result = std::ldexp(1.0, exponent - 1);
    if (result < value)
        result = std::ldexp(result, 1);
    return result;
}

uint64_t squared_i64(int64_t value)
{
    const uint64_t magnitude = value < 0 ? static_cast<uint64_t>(-value) :
                                           static_cast<uint64_t>(value);
    return magnitude * magnitude;
}

uint64_t point_segment_distance_squared_q(
    const std::array<int32_t, 3>& point,
    const GpuPaintSparseFixedPointContract& contract)
{
    int64_t dx = 0;
    if (point[0] < 0)
        dx = -static_cast<int64_t>(point[0]);
    else if (point[0] > contract.brush_end_q)
        dx = static_cast<int64_t>(point[0]) - contract.brush_end_q;
    uint64_t result = squared_i64(dx) + squared_i64(point[1]);
    if (contract.relation_dimensions == 3u)
        result += squared_i64(point[2]);
    return result;
}

uint64_t triangle_aabb_segment_distance_squared_q(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract)
{
    std::array<int32_t, 3> minimum = triangle.vertices[0];
    std::array<int32_t, 3> maximum = triangle.vertices[0];
    for (size_t vertex = 1u; vertex < triangle.vertices.size(); ++vertex) {
        for (size_t axis = 0u; axis < 3u; ++axis) {
            minimum[axis] = std::min(minimum[axis], triangle.vertices[vertex][axis]);
            maximum[axis] = std::max(maximum[axis], triangle.vertices[vertex][axis]);
        }
    }

    int64_t dx = 0;
    if (maximum[0] < 0)
        dx = -static_cast<int64_t>(maximum[0]);
    else if (minimum[0] > contract.brush_end_q)
        dx = static_cast<int64_t>(minimum[0]) - contract.brush_end_q;
    const auto distance_to_zero = [](int32_t low, int32_t high) -> int64_t {
        if (high < 0)
            return -static_cast<int64_t>(high);
        if (low > 0)
            return low;
        return 0;
    };
    const int64_t dy = distance_to_zero(minimum[1], maximum[1]);
    uint64_t result = squared_i64(dx) + squared_i64(dy);
    if (contract.relation_dimensions == 3u) {
        const int64_t dz = distance_to_zero(minimum[2], maximum[2]);
        result += squared_i64(dz);
    }
    return result;
}

uint64_t edge_distance_squared_q(
    const std::array<int32_t, 3>& lhs,
    const std::array<int32_t, 3>& rhs)
{
    return squared_i64(static_cast<int64_t>(lhs[0]) - rhs[0]) +
           squared_i64(static_cast<int64_t>(lhs[1]) - rhs[1]) +
           squared_i64(static_cast<int64_t>(lhs[2]) - rhs[2]);
}

GpuPaintSparseDistanceFeature distance_feature(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract)
{
    if (contract.brush_end_q == 0)
        return GpuPaintSparseDistanceFeature::Point;

    const auto& vertices = triangle.vertices;
    const int64_t min_x = std::min<int64_t>(
        {vertices[0][0], vertices[1][0], vertices[2][0]});
    const int64_t max_x = std::max<int64_t>(
        {vertices[0][0], vertices[1][0], vertices[2][0]});
    const int64_t guard = contract.coordinate_error_q;
    const int64_t end = contract.brush_end_q;
    if (max_x <= -guard)
        return GpuPaintSparseDistanceFeature::StartCap;
    if (min_x >= end + guard)
        return GpuPaintSparseDistanceFeature::EndCap;
    if (end > 2 * guard && min_x >= guard && max_x <= end - guard)
        return GpuPaintSparseDistanceFeature::StraightSide;
    return GpuPaintSparseDistanceFeature::Mixed;
}

std::array<int64_t, 3> distance_feature_vector(
    const std::array<int32_t, 3>& vertex,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseDistanceFeature feature)
{
    std::array<int64_t, 3> result{
        static_cast<int64_t>(vertex[0]),
        static_cast<int64_t>(vertex[1]),
        contract.relation_dimensions == 3u ?
            static_cast<int64_t>(vertex[2]) : 0};
    if (feature == GpuPaintSparseDistanceFeature::StraightSide)
        result[0] = 0;
    else if (feature == GpuPaintSparseDistanceFeature::EndCap)
        result[0] -= contract.brush_end_q;
    return result;
}

uint64_t vector_distance_squared_q(const std::array<int64_t, 3>& value)
{
    return squared_i64(value[0]) + squared_i64(value[1]) +
           squared_i64(value[2]);
}

uint64_t vector_edge_squared_q(const std::array<int64_t, 3>& lhs,
                               const std::array<int64_t, 3>& rhs)
{
    return squared_i64(lhs[0] - rhs[0]) +
           squared_i64(lhs[1] - rhs[1]) +
           squared_i64(lhs[2] - rhs[2]);
}

// 2 * dot(lhs, rhs) = ||lhs||^2 + ||rhs||^2 - ||lhs-rhs||^2.
// A negative Bernstein coefficient may be raised to zero because squared
// distance itself is non-negative; this avoids signed 64-bit arithmetic and
// is exactly reproducible by GLSL's two-limb U64 operations.
uint64_t nonnegative_bernstein_pair(uint64_t lhs_squared,
                                    uint64_t rhs_squared,
                                    uint64_t edge_squared)
{
    const uint64_t sum = lhs_squared + rhs_squared;
    return sum > edge_squared ? (sum - edge_squared) / 2u : 0u;
}

} // namespace

bool GpuPaintSparseFixedPointContract::valid() const
{
    return std::isfinite(quantum_world) && quantum_world > 0.0 &&
           (relation_dimensions == 2u || relation_dimensions == 3u) &&
           brush_end_q >= 0 &&
           brush_end_q <= kGpuPaintSparseFixedPointCoordinateLimit &&
           inside_radius_q <= outside_radius_q &&
           outside_radius_q <= static_cast<uint32_t>(
               kGpuPaintSparseFixedPointCoordinateLimit) &&
           precision_edge_limit_q != 0u &&
           precision_edge_limit_q <= static_cast<uint32_t>(
               kGpuPaintSparseFixedPointCoordinateLimit) &&
           coordinate_error_q == static_cast<uint32_t>(max_lod) + 2u &&
           max_lod <= kSurfacePaintMaxLevel &&
           inside_proof_enabled <= 1u;
}

bool gpu_paint_sparse_fixed_point_root_is_valid(
    const GpuPaintSparseFixedPointRootGpuRecord& root)
{
    const auto valid_coordinate = [](int32_t value) {
        return value >= -kGpuPaintSparseFixedPointCoordinateLimit &&
               value <= kGpuPaintSparseFixedPointCoordinateLimit;
    };
    return valid_coordinate(root.ax) && valid_coordinate(root.ay) &&
           valid_coordinate(root.az) && valid_coordinate(root.bx) &&
           valid_coordinate(root.by) && valid_coordinate(root.bz) &&
           valid_coordinate(root.cx) && valid_coordinate(root.cy) &&
           valid_coordinate(root.cz) && root.reserved0 == 0u &&
           root.reserved1 == 0u && root.clip_enabled <= 1u &&
           valid_coordinate(root.clip_a) && valid_coordinate(root.clip_b) &&
           valid_coordinate(root.clip_c) &&
           (root.clip_enabled != 0u ||
            (root.clip_a == 0 && root.clip_b == 0 && root.clip_c == 0));
}

bool gpu_paint_sparse_build_fixed_point_contract(
    const indexed_triangle_set& mesh,
    const std::vector<uint32_t>& reached_facets,
    const PaintBrushFootprint& footprint,
    const SurfacePaintTransformMetric& metric,
    float target_cell_size_world,
    float tolerance_world,
    uint16_t max_lod,
    GpuPaintSparseFixedPointContract& out_contract,
    std::vector<GpuPaintSparseFixedPointRootGpuRecord>& out_roots,
    const std::array<double, 4>& clipping_plane)
{
    for (double value : clipping_plane)
        if (!std::isfinite(value)) return false;
    const bool clipped = clipping_plane[0] != 0.0 || clipping_plane[1] != 0.0 || clipping_plane[2] != 0.0;
    if (reached_facets.empty() || !metric.valid ||
        !surface_paint_brush_footprint_is_valid(footprint) ||
        !std::isfinite(target_cell_size_world) || !(target_cell_size_world > 0.f) ||
        !std::isfinite(tolerance_world) || tolerance_world < 0.f ||
        max_lod > kSurfacePaintMaxLevel)
        return false;

    const bool projected = footprint.primitive == PaintBrushPrimitive::Circle ||
                           footprint.primitive == PaintBrushPrimitive::ProjectedCapsule;
    const bool point_primitive = footprint.primitive == PaintBrushPrimitive::Circle ||
                                 footprint.primitive == PaintBrushPrimitive::Sphere;
    const Vec3d start(footprint.start_world[0], footprint.start_world[1],
                      footprint.start_world[2]);
    const Vec3d end(footprint.end_world[0], footprint.end_world[1],
                    footprint.end_world[2]);
    if (!start.allFinite() || !end.allFinite())
        return false;

    Vec3d axis_x = Vec3d::UnitX();
    Vec3d axis_y = Vec3d::UnitY();
    Vec3d axis_z = Vec3d::UnitZ();
    Vec3d skeleton = Vec3d::Zero();
    if (!point_primitive)
        skeleton = end - start;
    if (projected) {
        axis_z = Vec3d(footprint.normal_world[0], footprint.normal_world[1],
                       footprint.normal_world[2]);
        const double normal_length = axis_z.norm();
        if (!axis_z.allFinite() || !(normal_length > 1e-20))
            return false;
        axis_z /= normal_length;
        skeleton -= axis_z * skeleton.dot(axis_z);
        const double skeleton_length = skeleton.norm();
        if (skeleton_length > 1e-20) {
            axis_x = skeleton / skeleton_length;
        } else {
            axis_x = axis_z.cross(least_aligned_axis(axis_z));
            const double tangent_length = axis_x.norm();
            if (!(tangent_length > 1e-20))
                return false;
            axis_x /= tangent_length;
            skeleton.setZero();
        }
        axis_y = axis_z.cross(axis_x);
        const double y_length = axis_y.norm();
        if (!(y_length > 1e-20))
            return false;
        axis_y /= y_length;
    } else if (!point_primitive) {
        const double skeleton_length = skeleton.norm();
        if (skeleton_length > 1e-20) {
            axis_x = skeleton / skeleton_length;
            axis_y = least_aligned_axis(axis_x);
            axis_y -= axis_x * axis_y.dot(axis_x);
            const double y_length = axis_y.norm();
            if (!(y_length > 1e-20))
                return false;
            axis_y /= y_length;
            axis_z = axis_x.cross(axis_y);
        } else {
            skeleton.setZero();
        }
    } else {
        skeleton.setZero();
    }
    if (!axis_x.allFinite() || !axis_y.allFinite() || !axis_z.allFinite())
        return false;

    struct HostRoot {
        uint32_t facet_id = 0u;
        std::array<Vec3d, 3> vertices;
        std::array<double, 3> clip{};
    };
    std::vector<HostRoot> host_roots;
    host_roots.reserve(reached_facets.size());
    double maximum_coordinate = std::max({
        1.0, std::abs(static_cast<double>(footprint.radius_world)),
        std::abs(static_cast<double>(footprint.radius_world) + tolerance_world),
        std::abs(static_cast<double>(target_cell_size_world)), skeleton.norm()});
    for (uint32_t facet : reached_facets) {
        if (facet >= mesh.indices.size())
            return false;
        const auto& source = mesh.indices[facet];
        HostRoot root;
        root.facet_id = facet;
        for (size_t vertex_index = 0u; vertex_index < 3u; ++vertex_index) {
            const int vertex = source[vertex_index];
            if (vertex < 0 || static_cast<size_t>(vertex) >= mesh.vertices.size())
                return false;
            const Vec3d world = metric.local_to_world_linear *
                                mesh.vertices[vertex].cast<double>();
            const Vec3d relative = world - start;
            const Vec3d canonical(relative.dot(axis_x), relative.dot(axis_y),
                                  relative.dot(axis_z));
            if (!canonical.allFinite())
                return false;
            root.vertices[vertex_index] = canonical;
            if (clipped) {
                const Vec3d local = mesh.vertices[vertex].cast<double>();
                root.clip[vertex_index] = local.x() * clipping_plane[0] +
                    local.y() * clipping_plane[1] + local.z() * clipping_plane[2] - clipping_plane[3];
                if (!std::isfinite(root.clip[vertex_index])) return false;
                maximum_coordinate = std::max(maximum_coordinate, std::abs(root.clip[vertex_index]));
            }
            maximum_coordinate = std::max({maximum_coordinate,
                std::abs(canonical.x()), std::abs(canonical.y()),
                std::abs(canonical.z())});
        }
        host_roots.push_back(root);
    }

    const uint32_t coordinate_error_q = static_cast<uint32_t>(max_lod) + 2u;
    const uint32_t maximum_margin_q = 6u * coordinate_error_q + 4u;
    if (maximum_margin_q >= static_cast<uint32_t>(
            kGpuPaintSparseFixedPointCoordinateLimit))
        return false;
    const double available_coordinate = static_cast<double>(
        static_cast<uint32_t>(kGpuPaintSparseFixedPointCoordinateLimit) -
        maximum_margin_q);
    const double quantum = power_of_two_ceiling(maximum_coordinate / available_coordinate);
    if (!std::isfinite(quantum) || !(quantum > 0.0))
        return false;

    const uint32_t relation_dimensions = projected ? 2u : 3u;
    const uint32_t relation_margin_q =
        relation_dimensions * coordinate_error_q + 2u;
    const uint32_t edge_margin_q = 6u * coordinate_error_q + 2u;
    const double inside_radius_world = std::max(
        0.0, static_cast<double>(footprint.radius_world) - tolerance_world);
    const double radius_q = inside_radius_world / quantum;
    const double outside_radius_q =
        (static_cast<double>(footprint.radius_world) + tolerance_world) / quantum;
    const double precision_q = static_cast<double>(target_cell_size_world) / quantum;
    const double skeleton_q = skeleton.norm() / quantum;
    if (!std::isfinite(radius_q) || !std::isfinite(outside_radius_q) ||
        !std::isfinite(precision_q) || !std::isfinite(skeleton_q) ||
        radius_q < 0.0 || outside_radius_q < 0.0 || skeleton_q < 0.0)
        return false;

    const uint64_t radius_floor = static_cast<uint64_t>(std::floor(radius_q));
    const uint64_t outside_ceil = static_cast<uint64_t>(std::ceil(outside_radius_q));
    const uint64_t precision_floor = static_cast<uint64_t>(std::floor(precision_q));
    const uint64_t skeleton_rounded = static_cast<uint64_t>(std::round(skeleton_q));
    if (outside_ceil + relation_margin_q > static_cast<uint64_t>(
            kGpuPaintSparseFixedPointCoordinateLimit) ||
        skeleton_rounded > static_cast<uint64_t>(
            kGpuPaintSparseFixedPointCoordinateLimit) ||
        precision_floor <= edge_margin_q)
        return false;

    GpuPaintSparseFixedPointContract contract;
    contract.quantum_world = quantum;
    contract.relation_dimensions = relation_dimensions;
    contract.brush_end_q = static_cast<int32_t>(skeleton_rounded);
    contract.coordinate_error_q = coordinate_error_q;
    contract.inside_proof_enabled = radius_floor > relation_margin_q ? 1u : 0u;
    contract.inside_radius_q = contract.inside_proof_enabled != 0u ?
        static_cast<uint32_t>(radius_floor - relation_margin_q) : 0u;
    contract.outside_radius_q = static_cast<uint32_t>(
        outside_ceil + relation_margin_q);
    contract.precision_edge_limit_q = static_cast<uint32_t>(
        precision_floor - edge_margin_q);
    contract.max_lod = max_lod;
    if (!contract.valid())
        return false;

    std::vector<GpuPaintSparseFixedPointRootGpuRecord> roots;
    roots.reserve(host_roots.size());
    for (const HostRoot& source : host_roots) {
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = source.facet_id;
        if (!quantize_nearest(source.vertices[0].x(), quantum, root.ax) ||
            !quantize_nearest(source.vertices[0].y(), quantum, root.ay) ||
            !quantize_nearest(source.vertices[0].z(), quantum, root.az) ||
            !quantize_nearest(source.vertices[1].x(), quantum, root.bx) ||
            !quantize_nearest(source.vertices[1].y(), quantum, root.by) ||
            !quantize_nearest(source.vertices[1].z(), quantum, root.bz) ||
            !quantize_nearest(source.vertices[2].x(), quantum, root.cx) ||
            !quantize_nearest(source.vertices[2].y(), quantum, root.cy) ||
            !quantize_nearest(source.vertices[2].z(), quantum, root.cz))
            return false;
        if (clipped) {
            root.clip_enabled = 1u;
            if (!quantize_nearest(source.clip[0], quantum, root.clip_a) ||
                !quantize_nearest(source.clip[1], quantum, root.clip_b) ||
                !quantize_nearest(source.clip[2], quantum, root.clip_c)) return false;
        }
        roots.push_back(root);
    }

    out_contract = contract;
    out_roots = std::move(roots);
    return true;
}

bool gpu_paint_sparse_fixed_point_cell_triangle(
    const GpuPaintSparseFixedPointRootGpuRecord& root,
    const SurfacePaintCellKey& key,
    GpuPaintSparseFixedPointTriangle& out_triangle)
{
    if (!surface_paint_cell_key_is_valid(key) || key.facet_id != root.facet_id ||
        !gpu_paint_sparse_fixed_point_root_is_valid(root))
        return false;
    std::array<int32_t, 4> a{{root.ax, root.ay, root.az, root.clip_a}};
    std::array<int32_t, 4> b{{root.bx, root.by, root.bz, root.clip_b}};
    std::array<int32_t, 4> c{{root.cx, root.cy, root.cz, root.clip_c}};
    const auto midpoint = [](const std::array<int32_t, 4>& lhs,
                             const std::array<int32_t, 4>& rhs) {
        std::array<int32_t, 4> result;
        for (size_t axis = 0u; axis < 4u; ++axis) {
            const int64_t sum = static_cast<int64_t>(lhs[axis]) + rhs[axis];
            result[axis] = static_cast<int32_t>(sum / 2);
        }
        return result;
    };
    for (uint16_t depth = 0u; depth < key.level; ++depth) {
        const uint8_t child = static_cast<uint8_t>(
            (key.child_path >> (2u * depth)) & 0x3u);
        const std::array<int32_t, 4> ab = midpoint(a, b);
        const std::array<int32_t, 4> bc = midpoint(b, c);
        const std::array<int32_t, 4> ca = midpoint(c, a);
        if (child == 0u) {
            b = ab;
            c = ca;
        } else if (child == 1u) {
            a = ab;
            c = bc;
        } else if (child == 2u) {
            a = bc;
            b = c;
            c = ca;
        } else {
            a = ab;
            b = bc;
            c = ca;
        }
    }
    out_triangle.vertices = {{{{a[0], a[1], a[2]}}, {{b[0], b[1], b[2]}}, {{c[0], c[1], c[2]}}}};
    out_triangle.clip = {{a[3], b[3], c[3]}};
    out_triangle.clip_enabled = root.clip_enabled != 0u;
    return true;
}

PaintFootprintRelation gpu_paint_sparse_fixed_point_relation(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics)
{
    if (!contract.valid())
        return PaintFootprintRelation::Invalid;
    const uint64_t inside_radius_squared =
        static_cast<uint64_t>(contract.inside_radius_q) * contract.inside_radius_q;
    uint64_t maximum_vertex_distance_squared = 0u;
    bool inside = contract.inside_proof_enabled != 0u;
    for (const std::array<int32_t, 3>& vertex : triangle.vertices) {
        const uint64_t distance = point_segment_distance_squared_q(vertex, contract);
        maximum_vertex_distance_squared = std::max(
            maximum_vertex_distance_squared, distance);
        inside &= distance <= inside_radius_squared;
    }
    if (out_diagnostics != nullptr)
        out_diagnostics->max_vertex_distance_squared_q =
            maximum_vertex_distance_squared;
    if (inside) {
        if (out_diagnostics != nullptr)
            out_diagnostics->triangle_aabb_distance_squared_q = 0u;
        return PaintFootprintRelation::Inside;
    }
    const uint64_t aabb_distance_squared =
        triangle_aabb_segment_distance_squared_q(triangle, contract);
    if (out_diagnostics != nullptr)
        out_diagnostics->triangle_aabb_distance_squared_q =
            aabb_distance_squared;
    const uint64_t outside_radius_squared =
        static_cast<uint64_t>(contract.outside_radius_q) * contract.outside_radius_q;
    return aabb_distance_squared > outside_radius_squared ?
        PaintFootprintRelation::Outside : PaintFootprintRelation::Boundary;
}

bool gpu_paint_sparse_fixed_point_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics)
{
    if (!contract.valid())
        return false;
    const uint64_t edge0 = edge_distance_squared_q(
        triangle.vertices[0], triangle.vertices[1]);
    const uint64_t edge1 = edge_distance_squared_q(
        triangle.vertices[1], triangle.vertices[2]);
    const uint64_t edge2 = edge_distance_squared_q(
        triangle.vertices[2], triangle.vertices[0]);
    const uint64_t maximum_edge_squared = std::max({edge0, edge1, edge2});
    if (out_diagnostics != nullptr)
        out_diagnostics->max_edge_squared_q = maximum_edge_squared;
    const uint64_t precision_squared =
        static_cast<uint64_t>(contract.precision_edge_limit_q) *
        contract.precision_edge_limit_q;
    return maximum_edge_squared <= precision_squared;
}

bool gpu_paint_sparse_fixed_point_lateral_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract)
{
    if (!contract.valid() || contract.relation_dimensions != 2u ||
        contract.brush_end_q <= 0)
        return false;
    const auto& v = triangle.vertices;
    const int32_t min_x = std::min({v[0][0], v[1][0], v[2][0]});
    const int32_t max_x = std::max({v[0][0], v[1][0], v[2][0]});
    const int32_t min_y = std::min({v[0][1], v[1][1], v[2][1]});
    const int32_t max_y = std::max({v[0][1], v[1][1], v[2][1]});
    // Leave a quantization/reconstruction guard at both feature seams. Cells
    // in that guard fall back to max-edge/Bernstein mixed-feature handling.
    const int64_t guard = contract.coordinate_error_q;
    if (!(static_cast<int64_t>(contract.brush_end_q) > 2 * guard &&
          min_x >= guard &&
          static_cast<int64_t>(max_x) <= contract.brush_end_q - guard))
        return false;
    return static_cast<uint64_t>(max_y - min_y) <=
           contract.precision_edge_limit_q;
}

bool gpu_paint_sparse_fixed_point_bernstein_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    uint32_t coverage_radius_q,
    GpuPaintSparseBernsteinDiagnostics* out_diagnostics)
{
    GpuPaintSparseBernsteinDiagnostics diagnostics;
    if (coverage_radius_q == 0u ||
        coverage_radius_q > static_cast<uint32_t>(
            kGpuPaintSparseFixedPointCoordinateLimit)) {
        if (out_diagnostics != nullptr)
            *out_diagnostics = diagnostics;
        return false;
    }
    if (!gpu_paint_sparse_fixed_point_bernstein_distance_bounds(
            triangle, contract, diagnostics)) {
        if (out_diagnostics != nullptr)
            *out_diagnostics = diagnostics;
        return false;
    }

    const uint64_t epsilon = contract.precision_edge_limit_q;
    const uint64_t radial_floor = coverage_radius_q > epsilon ?
        coverage_radius_q - epsilon : 0u;
    diagnostics.radial_floor_squared_q = radial_floor * radial_floor;
    diagnostics.allowed_squared_span_q =
        2u * radial_floor * epsilon + epsilon * epsilon;
    diagnostics.precision_complete =
        diagnostics.radial_floor_squared_q <=
            diagnostics.lower_distance_squared_q &&
        diagnostics.upper_distance_squared_q -
                diagnostics.lower_distance_squared_q <=
            diagnostics.allowed_squared_span_q;
    if (out_diagnostics != nullptr)
        *out_diagnostics = diagnostics;
    return diagnostics.precision_complete;
}

bool gpu_paint_sparse_fixed_point_bernstein_distance_bounds(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseBernsteinDiagnostics& out_diagnostics)
{
    out_diagnostics = GpuPaintSparseBernsteinDiagnostics {};
    if (!contract.valid())
        return false;

    out_diagnostics.feature = distance_feature(triangle, contract);
    if (out_diagnostics.feature == GpuPaintSparseDistanceFeature::Mixed)
        return false;
    out_diagnostics.feature_homogeneous = true;

    std::array<std::array<int64_t, 3>, 3> feature_vectors;
    std::array<uint64_t, 3> vertex_squared{};
    for (size_t vertex = 0u; vertex < 3u; ++vertex) {
        feature_vectors[vertex] = distance_feature_vector(
            triangle.vertices[vertex], contract, out_diagnostics.feature);
        vertex_squared[vertex] = vector_distance_squared_q(
            feature_vectors[vertex]);
    }
    const uint64_t pair01 = nonnegative_bernstein_pair(
        vertex_squared[0], vertex_squared[1],
        vector_edge_squared_q(feature_vectors[0], feature_vectors[1]));
    const uint64_t pair12 = nonnegative_bernstein_pair(
        vertex_squared[1], vertex_squared[2],
        vector_edge_squared_q(feature_vectors[1], feature_vectors[2]));
    const uint64_t pair20 = nonnegative_bernstein_pair(
        vertex_squared[2], vertex_squared[0],
        vector_edge_squared_q(feature_vectors[2], feature_vectors[0]));
    out_diagnostics.lower_distance_squared_q = std::min(
        {vertex_squared[0], vertex_squared[1], vertex_squared[2],
         pair01, pair12, pair20});
    out_diagnostics.upper_distance_squared_q = std::max(
        {vertex_squared[0], vertex_squared[1], vertex_squared[2]});
    return true;
}

PaintFootprintRelation gpu_paint_sparse_fixed_point_working_relation(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics)
{
    PaintFootprintRelation relation =
        gpu_paint_sparse_fixed_point_relation(
            triangle, contract, out_diagnostics);
    if (triangle.clip_enabled) {
        const auto limits = std::minmax_element(triangle.clip.begin(), triangle.clip.end());
        const int32_t error = int32_t(contract.coordinate_error_q);
        if (*limits.first > error) return PaintFootprintRelation::Outside;
        if (*limits.second > -error && relation == PaintFootprintRelation::Inside)
            relation = PaintFootprintRelation::Boundary;
    }
    if (relation != PaintFootprintRelation::Boundary)
        return relation;

    GpuPaintSparseBernsteinDiagnostics bernstein;
    if (!gpu_paint_sparse_fixed_point_bernstein_distance_bounds(
            triangle, contract, bernstein))
        return relation;
    const uint64_t outside_radius_squared =
        static_cast<uint64_t>(contract.outside_radius_q) *
        contract.outside_radius_q;
    return bernstein.lower_distance_squared_q > outside_radius_squared ?
        PaintFootprintRelation::Outside : relation;
}

bool gpu_paint_sparse_fixed_point_boundary_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    uint32_t coverage_radius_q)
{
    if (triangle.clip_enabled) {
        const auto limits = std::minmax_element(triangle.clip.begin(), triangle.clip.end());
        const int32_t error = int32_t(contract.coordinate_error_q);
        if (*limits.first <= error && *limits.second > -error &&
            uint32_t(*limits.second - *limits.first) > contract.precision_edge_limit_q)
            return false;
        // Once the clip boundary is precise, a brush that contains the entire
        // cell has no additional boundary to refine (including a coplanar clip).
        if (gpu_paint_sparse_fixed_point_relation(triangle, contract) == PaintFootprintRelation::Inside)
            return true;
    }
    return gpu_paint_sparse_fixed_point_lateral_precision_complete(
               triangle, contract) ||
           gpu_paint_sparse_fixed_point_precision_complete(
               triangle, contract) ||
           gpu_paint_sparse_fixed_point_bernstein_precision_complete(
               triangle, contract, coverage_radius_q);
}

} // namespace Slic3r::GUI
