#include "HierarchyCompatibilityBridge.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#include <atomic>
#include <climits>
#include <new>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool has_flag(const PaintFacetEdgeRecord& edge, PaintFacetEdgeFlag flag)
{
    return surface_paint_facet_edge_has_flag(edge, flag);
}

bool has_blocking_topology_flag(const PaintFacetEdgeRecord& edge)
{
    constexpr uint16_t accepted_flags =
        surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::Boundary) |
        surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::Manifold) |
        surface_paint_facet_edge_flag_mask(
            PaintFacetEdgeFlag::InconsistentWinding);
    return (edge.manifold_flags & static_cast<uint16_t>(~accepted_flags)) != 0u ||
           has_flag(edge, PaintFacetEdgeFlag::NonManifold) ||
           has_flag(edge, PaintFacetEdgeFlag::DuplicateFace) ||
           has_flag(edge, PaintFacetEdgeFlag::OppositeFace) ||
           has_flag(edge, PaintFacetEdgeFlag::Degenerate);
}

constexpr size_t kCompatibilityTopologyGrainSize = 16u * 1024u;

void atomic_min(std::atomic<uint32_t>& target, uint32_t value)
{
    uint32_t current = target.load(std::memory_order_relaxed);
    while (value < current &&
           !target.compare_exchange_weak(
               current, value, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

SurfacePaintCompatibilityResult build_compatibility_topology_impl(
    const TriangleMesh* mesh, uint32_t facet_count,
    const SurfacePaintFacetTopology& facet_topology,
    SurfacePaintCompatibilityTopology& out_topology)
{
    if (facet_count == 0u || facet_count > static_cast<uint32_t>(INT_MAX) ||
        facet_topology.facet_count() != facet_count ||
        (mesh != nullptr && mesh->its.indices.size() != facet_count))
        return SurfacePaintCompatibilityResult::InvalidTopology;

    if (mesh != nullptr) {
        std::atomic<uint32_t> first_invalid{facet_count};
        tbb::parallel_for(
            tbb::blocked_range<size_t>(
                0u, facet_count, kCompatibilityTopologyGrainSize),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t facet_id = range.begin();
                     facet_id < range.end(); ++facet_id) {
                    const Vec3i32& triangle = mesh->its.indices[facet_id];
                    for (int corner = 0; corner < 3; ++corner) {
                        if (triangle[corner] < 0 ||
                            static_cast<size_t>(triangle[corner]) >=
                                mesh->its.vertices.size()) {
                            atomic_min(first_invalid,
                                       static_cast<uint32_t>(facet_id));
                            break;
                        }
                    }
                }
            });
        if (first_invalid.load(std::memory_order_relaxed) != facet_count)
            return SurfacePaintCompatibilityResult::InvalidTopology;
    }

    try {
        SurfacePaintCompatibilityTopology candidate;
        candidate.facet_count = facet_count;
        candidate.facet_edges.resize(
            static_cast<size_t>(facet_count) * kSurfacePaintFacetEdgeCount);
        std::atomic<uint32_t> first_missing{facet_count};
        tbb::parallel_for(
            tbb::blocked_range<size_t>(
                0u, facet_count, kCompatibilityTopologyGrainSize),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t facet_index = range.begin();
                     facet_index < range.end(); ++facet_index) {
                    const uint32_t facet_id =
                        static_cast<uint32_t>(facet_index);
                    const auto* facet_edges = facet_topology.facet(facet_id);
                    if (facet_edges == nullptr) {
                        atomic_min(first_missing, facet_id);
                        continue;
                    }
                    const Vec3i32* source_triangle = mesh != nullptr ?
                        &mesh->its.indices[facet_id] : nullptr;
                    const bool degenerate = source_triangle != nullptr &&
                        ((*source_triangle)[0] == (*source_triangle)[1] ||
                         (*source_triangle)[1] == (*source_triangle)[2] ||
                         (*source_triangle)[2] == (*source_triangle)[0]);

                    for (uint8_t edge_id = 0u;
                         edge_id < kSurfacePaintFacetEdgeCount; ++edge_id) {
                        SurfacePaintCompatibilityFacetAdjacency adjacency;
                        adjacency.facet_id = facet_id;
                        adjacency.source_edge = edge_id;
                        const PaintFacetEdgeRecord& edge =
                            (*facet_edges)[edge_id];
                        if (!degenerate &&
                            !has_blocking_topology_flag(edge)) {
                            const bool boundary =
                                has_flag(edge, PaintFacetEdgeFlag::Boundary);
                            const bool manifold =
                                has_flag(edge, PaintFacetEdgeFlag::Manifold);
                            const bool clean_boundary = boundary && !manifold &&
                                edge.neighbor_facet ==
                                    kSurfacePaintInvalidFacet &&
                                edge.neighbor_edge ==
                                    kSurfacePaintInvalidEdge &&
                                !edge.orientation_flip &&
                                !has_flag(
                                    edge,
                                    PaintFacetEdgeFlag::InconsistentWinding);
                            if (!clean_boundary) {
                                bool valid_manifold = !boundary && manifold &&
                                    surface_paint_facet_edge_is_traversable(edge) &&
                                    edge.neighbor_facet < facet_count &&
                                    edge.neighbor_facet != facet_id &&
                                    edge.neighbor_edge <
                                        kSurfacePaintFacetEdgeCount &&
                                    has_flag(
                                        edge,
                                        PaintFacetEdgeFlag::InconsistentWinding) !=
                                        edge.orientation_flip;
                                if (valid_manifold) {
                                    const PaintFacetEdgeRecord* reciprocal =
                                        facet_topology.edge(
                                            edge.neighbor_facet,
                                            edge.neighbor_edge);
                                    valid_manifold = reciprocal != nullptr &&
                                        !has_blocking_topology_flag(*reciprocal) &&
                                        surface_paint_facet_edge_is_traversable(
                                            *reciprocal) &&
                                        reciprocal->neighbor_facet == facet_id &&
                                        reciprocal->neighbor_edge == edge_id &&
                                        reciprocal->orientation_flip ==
                                            edge.orientation_flip;
                                    if (valid_manifold && mesh != nullptr) {
                                        const Vec3i32& neighbor_triangle =
                                            mesh->its.indices[
                                                edge.neighbor_facet];
                                        const int source_from =
                                            (*source_triangle)[edge_id];
                                        const int source_to =
                                            (*source_triangle)[
                                                (edge_id + 1u) %
                                                kSurfacePaintFacetEdgeCount];
                                        const int neighbor_from =
                                            neighbor_triangle[
                                                edge.neighbor_edge];
                                        const int neighbor_to =
                                            neighbor_triangle[
                                                (edge.neighbor_edge + 1u) %
                                                kSurfacePaintFacetEdgeCount];
                                        valid_manifold = edge.orientation_flip ?
                                            source_from == neighbor_to &&
                                                source_to == neighbor_from :
                                            source_from == neighbor_from &&
                                                source_to == neighbor_to;
                                    }
                                }
                                if (valid_manifold) {
                                    adjacency.neighbor_facet_id =
                                        edge.neighbor_facet;
                                    adjacency.neighbor_source_edge =
                                        edge.neighbor_edge;
                                    adjacency.reverse_interval =
                                        edge.orientation_flip;
                                }
                            }
                        }
                        candidate.facet_edges[
                            facet_index * kSurfacePaintFacetEdgeCount +
                            edge_id] = adjacency;
                    }
                }
            });
        if (first_missing.load(std::memory_order_relaxed) != facet_count)
            return SurfacePaintCompatibilityResult::InvalidTopology;

        out_topology = std::move(candidate);
        return SurfacePaintCompatibilityResult::Success;
    } catch (const std::bad_alloc&) {
        return SurfacePaintCompatibilityResult::BudgetExceeded;
    }
}
} // namespace

SurfacePaintCompatibilityResult gpu_paint_build_hierarchy_compatibility_topology(
    const TriangleMesh&                mesh,
    const SurfacePaintFacetTopology&   facet_topology,
    SurfacePaintCompatibilityTopology& out_topology)
{
    const size_t facet_count = mesh.its.indices.size();
    if (facet_count == 0u || facet_count > static_cast<size_t>(INT_MAX) ||
        facet_topology.facet_count() != facet_count)
        return SurfacePaintCompatibilityResult::InvalidTopology;
    return build_compatibility_topology_impl(
        &mesh, static_cast<uint32_t>(facet_count), facet_topology,
        out_topology);
}

SurfacePaintCompatibilityResult
gpu_paint_build_hierarchy_compatibility_topology_from_frozen(
    uint32_t facet_count, const SurfacePaintFacetTopology& facet_topology,
    SurfacePaintCompatibilityTopology& out_topology)
{
    return build_compatibility_topology_impl(
        nullptr, facet_count, facet_topology, out_topology);
}
} // namespace Slic3r::GUI
