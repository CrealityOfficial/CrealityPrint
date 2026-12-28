#ifndef slic3r_SurfacePaint_SurfacePaintReachability_hpp_
#define slic3r_SurfacePaint_SurfacePaintReachability_hpp_

// CPU-only source-facet reachability reference for surface painting. The
// routine owns no paint state, GPU object, physical page, or committed result;
// it reads an immutable mesh/topology snapshot and publishes a complete facet
// list only after validation. Callers may run it on a worker thread without a
// GL context, provided the borrowed mesh, topology, and gate arrays remain
// unchanged for the duration of the call. Facet IDs are source-mesh identities
// and never physical slots or page generations.

#include "SurfacePaintGeometry.hpp"
#include "SurfacePaintTopology.hpp"

#include <cstdint>
#include <limits>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {

// Call-level outcome. UnsupportedTopology is a valid diagnostic publication:
// the returned region excludes every touched non-manifold edge and is the
// complete deterministic seed-side region. Callers may consume that region as
// a production result while retaining the outcome and counters as diagnostics.
enum class PaintFacetReachabilityResult : uint8_t {
    Success = 0,
    InvalidInput,
    SeedFacetOutOfRange,
    SeedRejectedByGate,
    UnsupportedTopology
};

// Both outcomes publish a complete, deterministic region. UnsupportedTopology
// means that one or more non-manifold edges were treated as local barriers; it
// is diagnostic information, not a reason to invalidate the seed-side region.
inline bool surface_paint_facet_reachability_result_publishes_region(
    PaintFacetReachabilityResult result)
{
    return result == PaintFacetReachabilityResult::Success ||
           result == PaintFacetReachabilityResult::UnsupportedTopology;
}

// Returns a stable lowercase diagnostic token owned by static storage.
const char* surface_paint_facet_reachability_result_name(PaintFacetReachabilityResult result);

// Explicit per-facet admissions for the reference traversal. A null pointer
// means that the corresponding gate is not supplied and therefore admits every
// facet. Non-null vectors must have exactly topology.facet_count() entries;
// non-zero bytes mean "admit". These arrays are borrowed for one call only.
// facet_normals_world is also borrowed and is used for the normal-angle gate.
struct PaintFacetReachabilityGates {
    // Visibility is supplied by the renderer/visibility owner; this CPU module
    // deliberately does not infer front-most status from normal orientation.
    const std::vector<uint8_t>* front_most_visible = nullptr;
    // Clipping and overhang decisions are precomputed policy inputs so the
    // reference traversal does not duplicate GUI tool semantics.
    const std::vector<uint8_t>* clipping_allowed = nullptr;
    const std::vector<uint8_t>* overhang_allowed = nullptr;
    // Unit-length is not required. Finite non-zero world-space normals are
    // normalized by the comparison. The threshold is inclusive degrees in
    // [0,180] between the current and candidate source facets.
    const std::vector<Vec3f>* facet_normals_world = nullptr;
    float max_normal_angle_degrees = 180.f;

    // Optional on-demand visibility admission. When both the dense vector and
    // this predicate are supplied they are combined with logical AND. The
    // callback is invoked only for the seed and topology-reached candidates,
    // allowing large meshes to avoid materializing a full per-sample mask.
    using LazyGatePredicate = bool (*)(const void* context, uint32_t facet);
    LazyGatePredicate front_most_visible_lazy = nullptr;
    const void* front_most_visible_lazy_context = nullptr;
    // Same on-demand contract for frozen overhang predicates. No dense mesh mask.
    LazyGatePredicate overhang_allowed_lazy = nullptr;
    const void* overhang_allowed_lazy_context = nullptr;
};

// Caller-owned traversal scratch. Reusing one instance replaces the per-call
// O(facet_count) visited clear with an epoch comparison. The array is cleared
// only when its shape changes or the uint32 epoch wraps. One scratch instance
// must not be used by concurrent traversals.
struct PaintFacetReachabilityScratch {
    std::vector<uint32_t> visit_epochs;
    std::vector<uint32_t> frontier;
    uint32_t next_epoch = 1u;

    void reset()
    {
        visit_epochs.clear();
        frontier.clear();
        next_epoch = 1u;
    }
};

// Diagnostic counters describe why candidate edges were not traversed. They
// are observational only and do not change the returned facet set. Counts are
// per directed edge examined by this deterministic BFS.
struct PaintFacetReachabilityReport {
    uint32_t seed_facet = std::numeric_limits<uint32_t>::max();
    uint64_t examined_edges = 0;
    uint64_t edge_support_misses = 0;
    uint64_t rejected_front_most = 0;
    uint64_t rejected_normal_angle = 0;
    uint64_t rejected_clipping = 0;
    uint64_t rejected_overhang = 0;
    uint64_t blocked_boundary_or_exceptional = 0;
    uint64_t unsupported_non_manifold_edges = 0;
};

// Grows a source-facet region from seed_facet. Topology propagation is gated
// only by shared-edge support and the explicit visibility/normal/clipping/
// overhang inputs; current-facet micro-cell coverage is intentionally never
// consulted for adjacency. The seed is admitted independently of triangle
// coverage so a brush wholly inside a large facet still reaches that facet and
// can be refined by a later facet-local coverage pass. On failure,
// out_reached_facets and out_report remain unchanged for invalid input or a
// rejected seed; both outputs are owned by the caller and must not alias inputs.
// Success and UnsupportedTopology publish the deterministic sorted region;
// UnsupportedTopology is diagnostic-only and means brush support touched a
// non-manifold edge, which was blocked rather than assigned an arbitrary
// neighbor. The transform metric
// and footprint use the same world/local coordinate contract as
// paint_shared_edge_intersects_footprint().
PaintFacetReachabilityResult paint_reference_facet_region_grow(
    const indexed_triangle_set&       mesh,
    const SurfacePaintFacetTopology&  topology,
    uint32_t                          seed_facet,
    const PaintBrushFootprint&        footprint,
    const SurfacePaintTransformMetric& metric,
    const PaintFacetReachabilityGates& gates,
    std::vector<uint32_t>&             out_reached_facets,
    PaintFacetReachabilityReport&      out_report,
    float                              tolerance_world = 1e-6f,
    PaintFacetReachabilityScratch*     scratch = nullptr);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintReachability_hpp_
