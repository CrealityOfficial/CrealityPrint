#ifndef slic3r_GUI_GpuPaintPersistentHierarchySegmentBuilder_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchySegmentBuilder_hpp_

// CPU-only input preparation for the P4H-W2 persistent working hierarchy.
//
// This module converts one accepted GUI brush sample into the immutable source-
// facet root records consumed by GpuPaintPersistentHierarchyWorking. It owns no
// OpenGL object, working-tree page, committed SurfacePaintStore value, history
// entry, renderer state, or TriangleSelector mutation. In particular it never
// enumerates dyadic micro-cells: source-facet reachability is CPU preprocessing,
// while relation/refinement/coverage/state decisions remain GPU working-tree
// responsibilities.
//
// Positions and brush directions in GpuPaintStrokeBrushSample are mesh-local;
// radius and the generated footprint are world-space. The frozen
// SurfacePaintTransformMetric is the only coordinate conversion used here. The
// optional geometry cache value-owns transformed facet normals and the metric;
// its lifetime is therefore independent of the borrowed TriangleMesh, but its
// owner must invalidate it whenever mesh, topology, or transform revision
// changes. All calls are CPU-only and thread-safe when inputs and output objects
// are not concurrently mutated.

#include "PersistentHierarchyWorking.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintGeometry.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintReachability.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r {
class TriangleMesh;
}

namespace Slic3r::GUI {

struct GpuPaintStrokeBrushSample;

enum class GpuPaintPersistentHierarchySegmentBuildStatus : uint8_t {
    Success = 0,
    InvalidMeshOrTopology,
    InvalidTransform,
    InvalidPrecisionContract,
    InvalidSample,
    FacetHintOutOfRange,
    GeometryCacheMismatch,
    WorldNormalBuildFailed,
    ReachabilityFailed,
    EmptyReachability,
    FixedPointContractFailed,
    CoverageRadiusNotRepresentable,
    CoverageContractInvalid,
    RootLimitExceeded,
    OverhangFiltered, // Valid no-op.
    VisibilityFiltered, // Valid projected hit with no paintable front face.
    HostAllocationFailed
};

const char* gpu_paint_persistent_hierarchy_segment_build_status_name(
    GpuPaintPersistentHierarchySegmentBuildStatus status);

// Revision-bound preprocessing value. The cache stores no raw mesh/topology
// pointer and may be moved between worker tasks. source_vertex_count and
// source_facet_count are defensive shape checks only; the resource owner still
// supplies the authoritative mesh/domain revision identity before reuse.
struct GpuPaintPersistentHierarchySegmentGeometry {
    SurfacePaintTransformMetric metric;
    size_t source_vertex_count = 0u;
    size_t source_facet_count = 0u;
    std::vector<Vec3f> facet_normals_world;

    bool valid_for(const TriangleMesh& mesh,
                   const SurfacePaintFacetTopology& topology) const;
};

struct GpuPaintPersistentHierarchySegmentBuildReport {
    GpuPaintPersistentHierarchySegmentBuildStatus status =
        GpuPaintPersistentHierarchySegmentBuildStatus::InvalidMeshOrTopology;
    PaintFacetReachabilityResult reachability_result =
        PaintFacetReachabilityResult::InvalidInput;
    uint32_t seed_facet = UINT32_MAX;
    uint32_t source_facet_count = 0u;
    uint32_t reached_facet_count = 0u;
    uint32_t fixed_root_count = 0u;
    uint64_t lazy_visibility_test_count = 0u;
    uint64_t examined_edge_count = 0u;
    uint64_t rejected_front_most = 0u;
    uint64_t rejected_normal_angle = 0u;
    uint64_t rejected_overhang = 0u;
    uint64_t blocked_boundary_or_exceptional = 0u;
    uint64_t unsupported_non_manifold_edges = 0u;
    float target_cell_size_world = 0.f;
};

// Builds a transform-bound world-normal cache once per immutable mesh/domain
// revision. The mirrored-transform correction preserves source-facet winding,
// matching the existing P4H-W1 reachability reference. On failure both output
// values are reported, but out_geometry retains its prior usable value.
GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_prepare_persistent_hierarchy_segment_geometry(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const SurfacePaintTransformMetric& metric,
    GpuPaintPersistentHierarchySegmentGeometry& out_geometry,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report);

// Hot-path overload using a revision-qualified geometry cache. The CPU grows a
// source-facet region and quantizes exactly one root triangle per reached facet.
// The optional mesh-owned scratch keeps visited epochs/frontier capacity across
// samples; omitting it retains the isolated-call behavior. It does not choose
// terminal leaves or categorical state. Success replaces out_segment
// transactionally; every failure leaves out_segment unchanged. Non-manifold
// edges are local traversal barriers and are retained in the report as
// diagnostics; their deterministic seed-side region remains buildable.
GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_build_persistent_hierarchy_working_segment(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const GpuPaintPersistentHierarchySegmentGeometry& geometry,
    const GpuPaintStrokeBrushSample& sample,
    const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report,
    PaintFacetReachabilityScratch* reachability_scratch = nullptr);

// Convenience overload matching the complete public input contract. It builds
// a temporary normal cache and is useful for tests or isolated samples; a live
// stroke should use the cache overload so accepted samples do not rescan every
// source facet merely to reproduce unchanged world normals.
GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_build_persistent_hierarchy_working_segment(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const SurfacePaintTransformMetric& metric,
    const GpuPaintStrokeBrushSample& sample,
    const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchySegmentBuilder_hpp_
