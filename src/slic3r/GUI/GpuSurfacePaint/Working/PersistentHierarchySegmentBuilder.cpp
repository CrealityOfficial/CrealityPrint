#include "PersistentHierarchySegmentBuilder.hpp"

#include "StrokePipeline.hpp"
#include "../Geometry/BrushVisibility.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintCoverage.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {

using Status = GpuPaintPersistentHierarchySegmentBuildStatus;

struct ProjectedVisibilityGateContext {
    const std::vector<Vec3f>* facet_normals_world = nullptr;
    Vec3f direction_world = Vec3f::Zero();
    float overhang_limit = -1.f;
    uint64_t* test_count = nullptr;
};

bool projected_visibility_admits(const void* opaque, uint32_t facet)
{
    const auto* context =
        static_cast<const ProjectedVisibilityGateContext*>(opaque);
    if (context == nullptr || context->facet_normals_world == nullptr ||
        facet >= context->facet_normals_world->size())
        return false;
    if (context->test_count != nullptr)
        ++(*context->test_count);
    const Vec3f& normal = (*context->facet_normals_world)[facet];
    return gpu_paint_seed_visibility(normal, context->direction_world) == GpuPaintSeedVisibility::Front;
}

bool overhang_admits(const void* opaque, uint32_t facet)
{
    const auto& context = *static_cast<const ProjectedVisibilityGateContext*>(opaque);
    return gpu_paint_brush_overhang_admits((*context.facet_normals_world)[facet], context.overhang_limit);
}

void publish_failure(Status status,
                     GpuPaintPersistentHierarchySegmentBuildReport& report,
                     GpuPaintPersistentHierarchySegmentBuildReport& out_report)
{
    report.status = status;
    out_report = report;
}

bool metric_is_usable(const SurfacePaintTransformMetric& metric)
{
    return metric.valid && metric.local_to_world_linear.allFinite() &&
           metric.world_to_local_linear.allFinite() &&
           metric.local_to_world_normal.allFinite() &&
           std::isfinite(metric.min_singular_value) &&
           metric.min_singular_value > 0.0 &&
           std::isfinite(metric.local_to_world_linear.determinant()) &&
           std::abs(metric.local_to_world_linear.determinant()) > 0.0;
}

bool mesh_and_topology_are_usable(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology)
{
    return !mesh.its.indices.empty() &&
           mesh.its.indices.size() == topology.facet_count() &&
           mesh.its.indices.size() <=
               static_cast<size_t>(std::numeric_limits<uint32_t>::max());
}

bool sample_is_usable(const GpuPaintStrokeBrushSample& sample)
{
    // Point primitives canonicalize end_world=start_world and the direction
    // conversion below deliberately has the same +Z fallback as P4H-W1. Do
    // not reject semantically unused p1 or a recoverable direction here.
    return gpu_paint_brush_overhang_valid(sample.overhang_angle) && sample.p0.allFinite() &&
           (sample.mode != GpuPaintStrokeBrushMode::Capsule ||
            sample.p1.allFinite()) &&
           std::isfinite(sample.radius) && sample.radius > 0.f;
}

PaintBrushFootprint make_working_segment_footprint(
    const GpuPaintStrokeBrushSample& sample,
    const SurfacePaintTransformMetric& metric)
{
    PaintBrushFootprint footprint;
    const bool projected = sample.cursor_type == TriangleSelector::CursorType::CIRCLE;
    footprint.primitive = projected ?
        (sample.mode == GpuPaintStrokeBrushMode::Capsule ?
            PaintBrushPrimitive::ProjectedCapsule : PaintBrushPrimitive::Circle) :
        (sample.mode == GpuPaintStrokeBrushMode::Capsule ?
            PaintBrushPrimitive::Capsule : PaintBrushPrimitive::Sphere);

    const Vec3f start = surface_paint_local_to_world(metric, sample.p0);
    const Vec3f end = surface_paint_local_to_world(metric, sample.p1);
    Vec3f direction_world =
        (metric.local_to_world_linear * sample.dir.cast<double>()).cast<float>();
    const bool valid_ray = direction_world.allFinite() && direction_world.squaredNorm() > 1e-12f;
    if (!valid_ray)
        direction_world = Vec3f(0.f, 0.f, 1.f);
    else
        direction_world.normalize();

    footprint.start_world = {{start.x(), start.y(), start.z()}};
    footprint.end_world = {{end.x(), end.y(), end.z()}};
    if (footprint.primitive == PaintBrushPrimitive::Circle ||
        footprint.primitive == PaintBrushPrimitive::Sphere)
        footprint.end_world = footprint.start_world;
    footprint.normal_world = {{direction_world.x(), direction_world.y(),
                               direction_world.z()}};
    footprint.radius_world = sample.radius;
    return gpu_paint_normalize_brush_footprint(footprint);
}

Status build_with_geometry(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const GpuPaintPersistentHierarchySegmentGeometry& geometry,
    const GpuPaintStrokeBrushSample& sample,
    const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report,
    PaintFacetReachabilityScratch* reachability_scratch)
{
    GpuPaintPersistentHierarchySegmentBuildReport report;
    report.source_facet_count = static_cast<uint32_t>(mesh.its.indices.size());
    if (!mesh_and_topology_are_usable(mesh, topology)) {
        publish_failure(Status::InvalidMeshOrTopology, report, out_report);
        return report.status;
    }
    if (!geometry.valid_for(mesh, topology)) {
        publish_failure(Status::GeometryCacheMismatch, report, out_report);
        return report.status;
    }
    if (!surface_paint_precision_contract_is_valid(precision)) {
        publish_failure(Status::InvalidPrecisionContract, report, out_report);
        return report.status;
    }
    if (!sample_is_usable(sample)) {
        publish_failure(Status::InvalidSample, report, out_report);
        return report.status;
    }
    if (sample.facet_hint < 0 ||
        static_cast<size_t>(sample.facet_hint) >= mesh.its.indices.size()) {
        publish_failure(Status::FacetHintOutOfRange, report, out_report);
        return report.status;
    }
    report.seed_facet = static_cast<uint32_t>(sample.facet_hint);

    const PaintBrushFootprint footprint =
        make_working_segment_footprint(sample, geometry.metric);
    Vec3f direction_world =
        (geometry.metric.local_to_world_linear * sample.dir.cast<double>()).cast<float>();
    const bool valid_ray = direction_world.allFinite() && direction_world.squaredNorm() > 1e-12f;
    if (!valid_ray)
        direction_world = Vec3f(0.f, 0.f, 1.f);
    else
        direction_world.normalize();

    const bool projected = sample.cursor_type == TriangleSelector::CursorType::CIRCLE;
    ProjectedVisibilityGateContext visibility_context;
    visibility_context.facet_normals_world = &geometry.facet_normals_world;
    visibility_context.direction_world = direction_world;
    visibility_context.test_count = &report.lazy_visibility_test_count;

    PaintFacetReachabilityGates gates;
    if (projected) {
        gates.front_most_visible_lazy = &projected_visibility_admits;
        gates.front_most_visible_lazy_context = &visibility_context;
    }
    if (sample.overhang_angle >= 0.f) {
        visibility_context.overhang_limit = gpu_paint_brush_overhang_limit(sample.overhang_angle);
        gates.overhang_allowed_lazy = &overhang_admits;
        gates.overhang_allowed_lazy_context = &visibility_context;
        if (!overhang_admits(&visibility_context, report.seed_facet)) {
            report.rejected_overhang = 1u;
            report.reachability_result = PaintFacetReachabilityResult::SeedRejectedByGate;
            publish_failure(Status::OverhangFiltered, report, out_report);
            return report.status;
        }
    }
    gates.facet_normals_world = &geometry.facet_normals_world;
    gates.max_normal_angle_degrees = projected ? 69.512684f : 180.f;
    PaintFacetReachabilityReport reachability_report;
    std::vector<uint32_t> reached;
    report.reachability_result = paint_reference_facet_region_grow(
        mesh.its, topology, report.seed_facet, footprint, geometry.metric, gates,
        reached, reachability_report, 1e-6f, reachability_scratch);
    report.examined_edge_count = reachability_report.examined_edges;
    report.rejected_front_most = reachability_report.rejected_front_most;
    report.rejected_normal_angle = reachability_report.rejected_normal_angle;
    report.rejected_overhang = reachability_report.rejected_overhang;
    report.blocked_boundary_or_exceptional =
        reachability_report.blocked_boundary_or_exceptional;
    report.unsupported_non_manifold_edges =
        reachability_report.unsupported_non_manifold_edges;
    if (!surface_paint_facet_reachability_result_publishes_region(
            report.reachability_result)) {
        // Only a confirmed visibility rejection can be skipped. Overhang
        // was checked above. Invalid input and topology still abort the edit.
        const Vec3f& normal = geometry.facet_normals_world[report.seed_facet];
        if (projected && valid_ray &&
            report.reachability_result == PaintFacetReachabilityResult::SeedRejectedByGate &&
            gpu_paint_seed_visibility(normal, direction_world) == GpuPaintSeedVisibility::BackOrGrazing) {
            report.rejected_front_most = 1u;
            publish_failure(Status::VisibilityFiltered, report, out_report);
            return report.status;
        }
        publish_failure(Status::ReachabilityFailed, report, out_report);
        return report.status;
    }
    if (reached.empty()) {
        publish_failure(Status::EmptyReachability, report, out_report);
        return report.status;
    }
    report.reached_facet_count = static_cast<uint32_t>(reached.size());

    const float target_cell_size =
        surface_paint_target_cell_size(sample.radius, precision);
    report.target_cell_size_world = target_cell_size;
    GpuPaintPersistentHierarchyWorkingSegment candidate;
    std::array<double, 4> clip{};
    if (sample.clipping.is_active()) {
        const Vec3d normal = sample.clipping.normal.cast<double>();
        const double norm = (geometry.metric.world_to_local_linear.transpose() * normal).norm();
        if (!normal.allFinite() || !std::isfinite(sample.clipping.offset) ||
            !std::isfinite(norm) || !(norm > 0.0)) {
            publish_failure(Status::InvalidSample, report, out_report);
            return report.status;
        }
        clip = {{normal.x() / norm, normal.y() / norm, normal.z() / norm, sample.clipping.offset / norm}};
    }
    if (!(target_cell_size > 0.f) || !std::isfinite(target_cell_size) ||
        !gpu_paint_sparse_build_fixed_point_contract(
            mesh.its, reached, footprint, geometry.metric, target_cell_size,
            1e-6f, precision.max_lod, candidate.fixed_point, candidate.roots, clip)) {
        publish_failure(Status::FixedPointContractFailed, report, out_report);
        return report.status;
    }
    report.fixed_root_count = static_cast<uint32_t>(candidate.roots.size());

    const double radius_q = static_cast<double>(sample.radius) /
        candidate.fixed_point.quantum_world;
    if (!std::isfinite(radius_q) || radius_q < 0.5 ||
        radius_q > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
        publish_failure(Status::CoverageRadiusNotRepresentable, report, out_report);
        return report.status;
    }
    candidate.coverage.coverage_radius_q =
        static_cast<uint32_t>(std::round(radius_q));
    candidate.coverage.categorical_threshold_u16 =
        surface_paint_quantize_coverage(precision.coverage_commit_threshold);
    if (!candidate.coverage.valid(candidate.fixed_point)) {
        publish_failure(Status::CoverageContractInvalid, report, out_report);
        return report.status;
    }

    report.status = Status::Success;
    out_segment = std::move(candidate);
    out_report = report;
    return report.status;
}

} // namespace

const char* gpu_paint_persistent_hierarchy_segment_build_status_name(Status status)
{
    switch (status) {
    case Status::Success: return "success";
    case Status::InvalidMeshOrTopology: return "invalid_mesh_or_topology";
    case Status::InvalidTransform: return "invalid_transform";
    case Status::InvalidPrecisionContract: return "invalid_precision_contract";
    case Status::InvalidSample: return "invalid_sample";
    case Status::FacetHintOutOfRange: return "facet_hint_out_of_range";
    case Status::GeometryCacheMismatch: return "geometry_cache_mismatch";
    case Status::WorldNormalBuildFailed: return "world_normal_build_failed";
    case Status::ReachabilityFailed: return "reachability_failed";
    case Status::EmptyReachability: return "empty_reachability";
    case Status::OverhangFiltered: return "overhang_filtered";
    case Status::VisibilityFiltered: return "visibility_filtered";
    case Status::FixedPointContractFailed: return "fixed_point_contract_failed";
    case Status::CoverageRadiusNotRepresentable:
        return "coverage_radius_not_representable";
    case Status::CoverageContractInvalid: return "coverage_contract_invalid";
    case Status::HostAllocationFailed: return "host_allocation_failed";
    case Status::RootLimitExceeded: return "height_root_limit_exceeded";
    }
    return "unknown";
}

bool GpuPaintPersistentHierarchySegmentGeometry::valid_for(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology) const
{
    return metric_is_usable(metric) &&
           source_vertex_count == mesh.its.vertices.size() &&
           source_facet_count == mesh.its.indices.size() &&
           source_facet_count == topology.facet_count() &&
           facet_normals_world.size() == source_facet_count;
}

GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_prepare_persistent_hierarchy_segment_geometry(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const SurfacePaintTransformMetric& metric,
    GpuPaintPersistentHierarchySegmentGeometry& out_geometry,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report)
{
    GpuPaintPersistentHierarchySegmentBuildReport report;
    if (!mesh_and_topology_are_usable(mesh, topology)) {
        publish_failure(Status::InvalidMeshOrTopology, report, out_report);
        return report.status;
    }
    report.source_facet_count = static_cast<uint32_t>(mesh.its.indices.size());
    if (!metric_is_usable(metric)) {
        publish_failure(Status::InvalidTransform, report, out_report);
        return report.status;
    }

    GpuPaintPersistentHierarchySegmentGeometry candidate;
    candidate.metric = metric;
    candidate.source_vertex_count = mesh.its.vertices.size();
    candidate.source_facet_count = mesh.its.indices.size();
    candidate.facet_normals_world.assign(candidate.source_facet_count, Vec3f::Zero());
    const bool mirrored = metric.local_to_world_linear.determinant() < 0.0;
    for (size_t facet = 0u; facet < mesh.its.indices.size(); ++facet) {
        const std::array<Vec3f, 3> local = its_triangle_vertices(mesh.its, facet);
        const Vec3f normal = gpu_paint_seed_normal(local, metric.local_to_world_linear, mirrored);
        if (!normal.allFinite()) {
            publish_failure(Status::WorldNormalBuildFailed, report, out_report);
            return report.status;
        }
        candidate.facet_normals_world[facet] = normal;
    }

    report.status = Status::Success;
    out_geometry = std::move(candidate);
    out_report = report;
    return report.status;
}

GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_build_persistent_hierarchy_working_segment(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const GpuPaintPersistentHierarchySegmentGeometry& geometry,
    const GpuPaintStrokeBrushSample& sample,
    const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report,
    PaintFacetReachabilityScratch* reachability_scratch)
{
    return build_with_geometry(mesh, topology, geometry, sample, precision,
                               out_segment, out_report,
                               reachability_scratch);
}

GpuPaintPersistentHierarchySegmentBuildStatus
gpu_paint_build_persistent_hierarchy_working_segment(
    const TriangleMesh& mesh,
    const SurfacePaintFacetTopology& topology,
    const SurfacePaintTransformMetric& metric,
    const GpuPaintStrokeBrushSample& sample,
    const PaintPrecisionContract& precision,
    GpuPaintPersistentHierarchyWorkingSegment& out_segment,
    GpuPaintPersistentHierarchySegmentBuildReport& out_report)
{
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
    const Status geometry_status =
        gpu_paint_prepare_persistent_hierarchy_segment_geometry(
            mesh, topology, metric, geometry, geometry_report);
    if (geometry_status != Status::Success) {
        out_report = geometry_report;
        return geometry_status;
    }
    return build_with_geometry(mesh, topology, geometry, sample, precision,
                               out_segment, out_report, nullptr);
}

} // namespace Slic3r::GUI
