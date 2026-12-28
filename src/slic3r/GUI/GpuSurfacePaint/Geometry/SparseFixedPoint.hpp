#ifndef slic3r_GUI_GpuPaintSparseFixedPoint_hpp_
#define slic3r_GUI_GpuPaintSparseFixedPoint_hpp_

// Deterministic numeric contract for hierarchy working geometry.
// The host constructs one brush-relative orthonormal frame, transforms only the
// reached source roots, and quantizes those roots to a signed integer lattice.
// CPU and GLSL then consume the same records. Child midpoints, conservative
// relation proofs, and the precision-edge test use integer operations only;
// no device-specific floating-point division or square root participates in a
// logical decision. This module owns no GL object or authoritative paint state.

#include "libslic3r/SurfacePaint/SurfacePaintGeometry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"

#include <array>
#include <cstdint>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r::GUI {

// Coordinates deliberately remain below 2^27. A coordinate difference is then
// below 2^28, and the sum of three squared differences is below 2^58. The same
// bound lets GLSL 4.30 represent every decision value exactly as two uint limbs.
inline constexpr int32_t kGpuPaintSparseFixedPointCoordinateLimit =
    (int32_t{1} << 27) - 1;

// Version of the feature-aware Boundary precision metric used by the working
// hierarchy. This is separate from the fixed-point root ABI: it
// changes only when the terminal proof changes, not when root bytes change.
inline constexpr uint32_t kGpuPaintSparseBoundaryPrecisionMetricVersion = 1u;

// std430 binding 6. Scalar fields make the 64-byte C++ and GLSL stride explicit.
// facet_id is the stable source identity; the frontier's first word is the index
// of this record, allowing descendants to retain a compact root lookup without
// changing the existing 32-byte frontier ABI.
struct alignas(16) GpuPaintSparseFixedPointRootGpuRecord {
    int32_t  ax = 0;
    int32_t  ay = 0;
    int32_t  az = 0;
    uint32_t facet_id = 0u;
    int32_t  bx = 0;
    int32_t  by = 0;
    int32_t  bz = 0;
    uint32_t reserved0 = 0u;
    int32_t  cx = 0;
    int32_t  cy = 0;
    int32_t  cz = 0;
    uint32_t reserved1 = 0u;
    // Signed world distance / quantum_world; positive is clipped. The same
    // dyadic midpoint rule bounds clip error by max_lod + 2 lattice units.
    int32_t clip_a = 0;
    int32_t clip_b = 0;
    int32_t clip_c = 0;
    uint32_t clip_enabled = 0u;
};

static_assert(sizeof(GpuPaintSparseFixedPointRootGpuRecord) == 64u);
static_assert(alignof(GpuPaintSparseFixedPointRootGpuRecord) == 16u);

// Host-owned values uploaded as scalar integer uniforms. relation_dimensions is
// two for projected Circle/ProjectedCapsule footprints and three for spatial
// Sphere/Capsule footprints. brush_end_q is the canonical segment endpoint on
// +X; point primitives freeze it to zero. quantum_world is telemetry/host-only.
struct GpuPaintSparseFixedPointContract {
    double   quantum_world = 0.0;
    uint32_t relation_dimensions = 0u;
    int32_t  brush_end_q = 0;
    uint32_t inside_radius_q = 0u;
    uint32_t outside_radius_q = 0u;
    uint32_t precision_edge_limit_q = 0u;
    uint32_t coordinate_error_q = 0u;
    uint32_t inside_proof_enabled = 0u;
    uint16_t max_lod = 0u;

    bool valid() const;
};

struct GpuPaintSparseFixedPointTriangle {
    std::array<std::array<int32_t, 3>, 3> vertices{};
    std::array<int32_t, 3> clip{};
    bool clip_enabled = false;
};

// Validates the public root-consumption boundary, including reserved ABI words.
// Keeping every coordinate within +/-2^27 is a premise of the CPU uint64 and
// GLSL two-limb overflow proofs; callers must not bypass this check.
bool gpu_paint_sparse_fixed_point_root_is_valid(
    const GpuPaintSparseFixedPointRootGpuRecord& root);

// Integer diagnostics mirror the three proof quantities written into the
// terminal record (whose 32-byte ABI is retained). The shader stores their low
// limbs for first-difference logging; logical equality never consumes them.
struct GpuPaintSparseFixedPointDiagnostics {
    uint64_t max_vertex_distance_squared_q = 0u;
    uint64_t triangle_aabb_distance_squared_q = 0u;
    uint64_t max_edge_squared_q = 0u;
};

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
    const std::array<double, 4>& clipping_plane = {});

// Reconstructs a dyadic child through the same root-first truncating integer
// midpoint used by GLSL. key.facet_id must match root.facet_id; rejecting a
// mismatched logical owner prevents a valid child path from being replayed over
// another source facet's quantized geometry.
bool gpu_paint_sparse_fixed_point_cell_triangle(
    const GpuPaintSparseFixedPointRootGpuRecord& root,
    const SurfacePaintCellKey& key,
    GpuPaintSparseFixedPointTriangle& out_triangle);

// Convex-containment is an Inside proof: every triangle vertex must be inside
// the conservatively shrunken canonical capsule/cylinder. Outside is proved only
// when the triangle AABB's exact lower distance to the canonical segment exceeds
// the expanded radius. Every unresolved case is Boundary.
PaintFootprintRelation gpu_paint_sparse_fixed_point_relation(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics = nullptr);

// Returns true only when every reconstructed 3D edge is no longer than the
// conservatively shrunken integer precision threshold.
bool gpu_paint_sparse_fixed_point_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics = nullptr);

// A1: a boundary cell fully inside a projected capsule's straight side
// (0 < x < brush_end) has an x-invariant boundary, so its coverage error is
// bounded by the lateral (y) extent. Returns false (caller falls back to
// max-edge) for endpoint/cap cells, point primitives, and 3D footprints.
bool gpu_paint_sparse_fixed_point_lateral_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract);

enum class GpuPaintSparseDistanceFeature : uint8_t {
    Mixed = 0u,
    Point = 1u,
    StartCap = 2u,
    StraightSide = 3u,
    EndCap = 4u
};

// Auditable values from the Feature-Aware Bernstein distance proof. Bounds are
// on squared distance to one homogeneous capsule feature. Mixed/seam cells are
// intentionally rejected and retain the conservative max-edge fallback.
struct GpuPaintSparseBernsteinDiagnostics {
    GpuPaintSparseDistanceFeature feature = GpuPaintSparseDistanceFeature::Mixed;
    uint64_t lower_distance_squared_q = 0u;
    uint64_t upper_distance_squared_q = 0u;
    uint64_t radial_floor_squared_q = 0u;
    uint64_t allowed_squared_span_q = 0u;
    bool feature_homogeneous = false;
    bool precision_complete = false;
};

// Proves that the hard-brush signed-distance oscillation over a triangle is at
// most precision_edge_limit_q. For one homogeneous point/cap/side feature,
// ||u||^2 is quadratic in barycentric coordinates; its Bernstein coefficients
// give a conservative lower/upper range without sqrt or signed 64-bit dot.
bool gpu_paint_sparse_fixed_point_bernstein_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    uint32_t coverage_radius_q,
    GpuPaintSparseBernsteinDiagnostics* out_diagnostics = nullptr);

// Computes conservative squared-distance bounds for one homogeneous capsule
// feature. Unlike the precision predicate above, this proof is independent of
// the coverage radius and can safely strengthen an unresolved AABB Outside
// test. Mixed cells return false and keep the legacy relation unchanged.
bool gpu_paint_sparse_fixed_point_bernstein_distance_bounds(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseBernsteinDiagnostics& out_diagnostics);

// W1/W2 relation classifier. Inside remains the legacy convex-containment
// proof; an AABB-unresolved cell may additionally become Outside when the
// homogeneous-feature Bernstein lower bound exceeds outside_radius_q^2.
PaintFootprintRelation gpu_paint_sparse_fixed_point_working_relation(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    GpuPaintSparseFixedPointDiagnostics* out_diagnostics = nullptr);

// W1/W2 Boundary terminal rule: cheap projected-side proof, legacy max-edge
// proof, then Feature-Aware Bernstein proof.
bool gpu_paint_sparse_fixed_point_boundary_precision_complete(
    const GpuPaintSparseFixedPointTriangle& triangle,
    const GpuPaintSparseFixedPointContract& contract,
    uint32_t coverage_radius_q);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintSparseFixedPoint_hpp_
