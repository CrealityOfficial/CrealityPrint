#ifndef slic3r_SurfacePaint_SurfacePaintGeometry_hpp_
#define slic3r_SurfacePaint_SurfacePaintGeometry_hpp_

// Surface-paint geometry contract:
// - brush radii are expressed in world units;
// - mesh positions, hit points, and brush endpoints remain in mesh-local units;
// - the frozen linear transform maps local points to the world metric used by
//   CPU fallback, GPU candidate testing, and GPU facet coverage;
// - the normal matrix is inverse-transpose and therefore preserves correct
//   orientation under non-uniform scale and mirrored instances.
// This value object is CPU-owned, immutable after construction, and contains no
// GL handles or thread-affine state. It is safe to copy into a GPU stroke session.

#include "libslic3r/Point.hpp"

#include <cstdint>

namespace Slic3r {

struct PaintBrushFootprint;
struct PaintCoverageEstimate;
enum class PaintFootprintRelation : uint8_t;

struct SurfacePaintTransformMetric {
    // Linear part only; translation cancels from local/world distance tests.
    Eigen::Matrix3d local_to_world_linear = Eigen::Matrix3d::Identity();
    // Inverse linear map, retained for any CPU/GPU reference that needs to move
    // a world-space query back into the mesh domain.
    Eigen::Matrix3d world_to_local_linear = Eigen::Matrix3d::Identity();
    // Inverse-transpose map for normals; this is the required non-uniform-scale
    // and mirror-safe normal contract, not a simple position transform.
    Eigen::Matrix3d local_to_world_normal = Eigen::Matrix3d::Identity();
    // Smallest singular value of M; it is the denominator of the conservative
    // local broadphase radius r / sigma_min(M).
    double          min_singular_value    = 1.0;
    // False means the caller must use the legacy CPU route instead of uploading
    // this metric to GL. Singular transforms cannot provide a finite guarantee.
    bool            valid                 = true;
};

// Builds the immutable metric snapshot for one mesh instance. A singular or
// non-finite transform is rejected so GPU code cannot silently use a bad metric.
SurfacePaintTransformMetric make_surface_paint_transform_metric(const Transform3d& local_to_world);

// Returns the conservative mesh-local broadphase radius for a world-space brush.
// The value is r * ||M^-1||_2 = r / sigma_min(M), so it may over-select but can
// never miss a local point whose transformed world distance is within the brush.
float surface_paint_conservative_local_radius(const SurfacePaintTransformMetric& metric,
                                              float radius_world);

// P1 naming alias for the same conservative broadphase formula. Keeping one
// implementation prevents CPU reference and legacy callers from drifting.
float paint_conservative_local_radius(const SurfacePaintTransformMetric& metric,
                                      float radius_world);

// Converts a world-space query expressed relative to the instance origin into
// mesh-local coordinates. Translation is intentionally outside this value
// object: callers subtract the instance origin before invoking this function.
// The returned point is CPU-owned and has no GL or thread affinity.
Vec3f paint_world_to_local_metric(const SurfacePaintTransformMetric& metric,
                                  const Vec3f& world_point);

// P1 CPU reference geometry contracts. The triangle vertices are mesh-local;
// the footprint is world-space relative to the same instance origin. The
// metric is the immutable transform snapshot shared by CPU fallback and GPU
// session setup. Relations are conservative: Boundary is preferred whenever
// an intersection cannot be disproved, so broadphase never creates a false
// negative.
PaintFootprintRelation paint_triangle_footprint_relation(
    const PaintBrushFootprint& footprint,
    const Vec3f& triangle_a_local,
    const Vec3f& triangle_b_local,
    const Vec3f& triangle_c_local,
    const SurfacePaintTransformMetric& metric,
    float tolerance_world = 1e-6f);

// Tests a source-facet edge against the brush skeleton. This is an
// intersection candidate test, not a committed paint decision; callers must
// still evaluate triangle coverage and state ownership.
bool paint_shared_edge_intersects_footprint(
    const PaintBrushFootprint& footprint,
    const Vec3f& edge_a_local,
    const Vec3f& edge_b_local,
    const SurfacePaintTransformMetric& metric,
    float tolerance_world = 1e-6f);

// Returns the first dyadic subdivision level whose conservative edge size is
// no larger than target_cell_size. Invalid inputs return max_level so the
// caller can reject the request without silently selecting a coarse level.
uint16_t paint_required_dyadic_level(float triangle_max_edge_world,
                                     float target_cell_size,
                                     uint16_t max_level);

// Deterministic CPU coverage reference. Only 4 and 16 samples are accepted;
// both use fixed stratified barycentric points and return a quantized coverage
// plus conservative error bound. Invalid sample counts return an Invalid
// relation and full error, allowing a caller to preserve legacy behavior.
PaintCoverageEstimate paint_reference_triangle_coverage(
    const PaintBrushFootprint& footprint,
    const Vec3f& triangle_a_local,
    const Vec3f& triangle_b_local,
    const Vec3f& triangle_c_local,
    const SurfacePaintTransformMetric& metric,
    uint32_t sample_count = 16u,
    float tolerance_world = 1e-6f);

inline Vec3f surface_paint_local_to_world(const SurfacePaintTransformMetric& metric,
                                          const Vec3f& local_point)
{
    return (metric.local_to_world_linear * local_point.cast<double>()).cast<float>();
}

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintGeometry_hpp_
