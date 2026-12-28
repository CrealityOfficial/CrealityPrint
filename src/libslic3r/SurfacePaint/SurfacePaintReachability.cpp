#include "SurfacePaintReachability.hpp"

// The implementation is deliberately a bounded, source-facet BFS. Each edge
// is visited once from each reached facet, and all publication is deferred
// until validation succeeds. No facet-local coverage or GPU synchronization is
// involved, which makes this a stable CPU oracle for a later Shadow path.

#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <cmath>

namespace Slic3r {
namespace {

bool gate_admits(const std::vector<uint8_t>* gate, uint32_t facet, size_t count)
{
    return gate == nullptr || (gate->size() == count && (*gate)[facet] != 0u);
}

bool front_most_admits(const PaintFacetReachabilityGates& gates,
                       uint32_t facet,
                       size_t count)
{
    return gate_admits(gates.front_most_visible, facet, count) &&
           (gates.front_most_visible_lazy == nullptr ||
            gates.front_most_visible_lazy(
                gates.front_most_visible_lazy_context, facet));
}

bool valid_gate_sizes(const PaintFacetReachabilityGates& gates, size_t count)
{
    return (gates.front_most_visible == nullptr || gates.front_most_visible->size() == count) &&
           (gates.clipping_allowed == nullptr || gates.clipping_allowed->size() == count) &&
           (gates.overhang_allowed == nullptr || gates.overhang_allowed->size() == count) &&
           (gates.facet_normals_world == nullptr || gates.facet_normals_world->size() == count) &&
           std::isfinite(gates.max_normal_angle_degrees) &&
           gates.max_normal_angle_degrees >= 0.f && gates.max_normal_angle_degrees <= 180.f;
}

bool normal_angle_admits(const PaintFacetReachabilityGates& gates,
                         uint32_t current,
                         uint32_t neighbor)
{
    if (gates.facet_normals_world == nullptr)
        return true;
    const Vec3f& lhs = (*gates.facet_normals_world)[current];
    const Vec3f& rhs = (*gates.facet_normals_world)[neighbor];
    const float lhs_norm = lhs.norm();
    const float rhs_norm = rhs.norm();
    if (!(lhs_norm > 1e-12f) || !(rhs_norm > 1e-12f) || !lhs.allFinite() || !rhs.allFinite())
        return false;
    const float cosine = std::clamp(lhs.dot(rhs) / (lhs_norm * rhs_norm), -1.f, 1.f);
    constexpr float kPi = 3.14159265358979323846f;
    const float angle = std::acos(cosine) * 180.f / kPi;
    return angle <= gates.max_normal_angle_degrees + 1e-5f;
}

} // namespace

const char* surface_paint_facet_reachability_result_name(PaintFacetReachabilityResult result)
{
    switch (result) {
    case PaintFacetReachabilityResult::Success: return "success";
    case PaintFacetReachabilityResult::InvalidInput: return "invalid_input";
    case PaintFacetReachabilityResult::SeedFacetOutOfRange: return "seed_facet_out_of_range";
    case PaintFacetReachabilityResult::SeedRejectedByGate: return "seed_rejected_by_gate";
    case PaintFacetReachabilityResult::UnsupportedTopology: return "unsupported_topology";
    }
    return "unknown";
}

PaintFacetReachabilityResult paint_reference_facet_region_grow(
    const indexed_triangle_set&        mesh,
    const SurfacePaintFacetTopology&   topology,
    uint32_t                           seed_facet,
    const PaintBrushFootprint&         footprint,
    const SurfacePaintTransformMetric& metric,
    const PaintFacetReachabilityGates& gates,
    std::vector<uint32_t>&             out_reached_facets,
    PaintFacetReachabilityReport&      out_report,
    float                              tolerance_world,
    PaintFacetReachabilityScratch*     scratch)
{
    PaintFacetReachabilityReport report;
    report.seed_facet = seed_facet;
    const size_t facet_count = topology.facet_count();
    if (facet_count != mesh.indices.size() || facet_count == 0u ||
        !surface_paint_brush_footprint_is_valid(footprint) || !metric.valid ||
        !std::isfinite(tolerance_world) || tolerance_world < 0.f ||
        !valid_gate_sizes(gates, facet_count))
        return PaintFacetReachabilityResult::InvalidInput;
    if (seed_facet >= facet_count)
        return PaintFacetReachabilityResult::SeedFacetOutOfRange;
    if (!front_most_admits(gates, seed_facet, facet_count) ||
        !gate_admits(gates.clipping_allowed, seed_facet, facet_count) ||
        (!gate_admits(gates.overhang_allowed, seed_facet, facet_count) ||
         (gates.overhang_allowed_lazy && !gates.overhang_allowed_lazy(
             gates.overhang_allowed_lazy_context, seed_facet))))
        return PaintFacetReachabilityResult::SeedRejectedByGate;

    PaintFacetReachabilityScratch local_scratch;
    PaintFacetReachabilityScratch& traversal =
        scratch != nullptr ? *scratch : local_scratch;
    if (traversal.visit_epochs.size() != facet_count) {
        traversal.visit_epochs.assign(facet_count, 0u);
        traversal.next_epoch = 1u;
    } else if (traversal.next_epoch == 0u) {
        std::fill(traversal.visit_epochs.begin(),
                  traversal.visit_epochs.end(), 0u);
        traversal.next_epoch = 1u;
    }
    const uint32_t visit_epoch = traversal.next_epoch++;

    std::vector<uint32_t> reached;
    traversal.frontier.clear();
    size_t frontier_head = 0u;
    traversal.visit_epochs[seed_facet] = visit_epoch;
    reached.push_back(seed_facet);
    traversal.frontier.push_back(seed_facet);
    bool unsupported = false;

    while (frontier_head < traversal.frontier.size()) {
        const uint32_t current = traversal.frontier[frontier_head++];
        const auto* edges = topology.facet(current);
        if (edges == nullptr)
            return PaintFacetReachabilityResult::InvalidInput;
        const auto& triangle = mesh.indices[current];
        for (uint8_t edge_id = 0u; edge_id < kSurfacePaintFacetEdgeCount; ++edge_id) {
            ++report.examined_edges;
            const PaintFacetEdgeRecord& edge = (*edges)[edge_id];
            const uint32_t a_index = static_cast<uint32_t>(triangle[edge_id]);
            const uint32_t b_index = static_cast<uint32_t>(triangle[(edge_id + 1u) % kSurfacePaintFacetEdgeCount]);
            if (a_index >= mesh.vertices.size() || b_index >= mesh.vertices.size())
                return PaintFacetReachabilityResult::InvalidInput;
            if (!paint_shared_edge_intersects_footprint(
                    footprint, mesh.vertices[a_index], mesh.vertices[b_index], metric, tolerance_world)) {
                ++report.edge_support_misses;
                continue;
            }
            if (surface_paint_facet_edge_has_flag(edge, PaintFacetEdgeFlag::NonManifold)) {
                ++report.unsupported_non_manifold_edges;
                unsupported = true;
                continue;
            }
            if (!surface_paint_facet_edge_is_traversable(edge)) {
                ++report.blocked_boundary_or_exceptional;
                continue;
            }
            if (edge.neighbor_facet >= facet_count || edge.neighbor_edge >= kSurfacePaintFacetEdgeCount)
                return PaintFacetReachabilityResult::InvalidInput;
            const uint32_t neighbor = edge.neighbor_facet;
            if (traversal.visit_epochs[neighbor] == visit_epoch)
                continue;
            if (!front_most_admits(gates, neighbor, facet_count)) {
                ++report.rejected_front_most;
                continue;
            }
            if (gates.facet_normals_world != nullptr && !normal_angle_admits(gates, current, neighbor)) {
                ++report.rejected_normal_angle;
                continue;
            }
            if (!gate_admits(gates.clipping_allowed, neighbor, facet_count)) {
                ++report.rejected_clipping;
                continue;
            }
            if (!gate_admits(gates.overhang_allowed, neighbor, facet_count) ||
                (gates.overhang_allowed_lazy && !gates.overhang_allowed_lazy(
                    gates.overhang_allowed_lazy_context, neighbor))) {
                ++report.rejected_overhang;
                continue;
            }
            traversal.visit_epochs[neighbor] = visit_epoch;
            reached.push_back(neighbor);
            traversal.frontier.push_back(neighbor);
        }
    }

    std::sort(reached.begin(), reached.end());
    out_reached_facets = std::move(reached);
    out_report = report;
    return unsupported ? PaintFacetReachabilityResult::UnsupportedTopology
                       : PaintFacetReachabilityResult::Success;
}

} // namespace Slic3r
