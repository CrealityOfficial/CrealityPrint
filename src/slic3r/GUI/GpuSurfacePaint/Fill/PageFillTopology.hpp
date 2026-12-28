#pragma once

#include "CpuSparseCore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse {

// Hover and click must use the same source-edge policy as brush reachability:
// known exceptional edges stop propagation locally, not the whole query.
// Only a well-formed blocked record is an opening. Corrupt adjacency is a hard
// error (not direct::Unsupported), so a fallback cannot silently accept it.
inline Link page_topology_neighbor(const SurfacePaintFacetTopology& topology, uint32_t root, uint32_t edge)
{
    using Flag = PaintFacetEdgeFlag;
    constexpr auto mask = surface_paint_facet_edge_flag_mask;
    constexpr uint16_t barriers = mask(Flag::Boundary) | mask(Flag::NonManifold) |
        mask(Flag::DuplicateFace) | mask(Flag::OppositeFace) | mask(Flag::Degenerate);
    constexpr uint16_t traversable = mask(Flag::Manifold) | mask(Flag::InconsistentWinding);
    constexpr uint16_t known = barriers | traversable;

    const auto checked_record = [&](uint32_t facet, uint32_t side) -> const PaintFacetEdgeRecord& {
        detail::require(facet < topology.facet_count() && side < kSurfacePaintFacetEdgeCount,
            "Page fill topology range");
        const auto* record = topology.edge(facet, uint8_t(side));
        detail::require(record != nullptr, "Page fill missing topology");
        const uint16_t flags = record->manifold_flags;
        detail::require(flags != 0 && (flags & ~known) == 0, "Page fill unknown topology flags");
        if (flags & barriers) {
            detail::require((flags & traversable) == 0 &&
                (!(flags & mask(Flag::Boundary)) || flags == mask(Flag::Boundary)) &&
                !((flags & mask(Flag::NonManifold)) && (flags & mask(Flag::Degenerate))) &&
                (!(flags & mask(Flag::OppositeFace)) || (flags & mask(Flag::DuplicateFace))),
                "Page fill conflicting topology flags");
            detail::require(record->neighbor_facet == kSurfacePaintInvalidFacet &&
                record->neighbor_edge == kSurfacePaintInvalidEdge && !record->orientation_flip,
                "Page fill malformed topology barrier");
        } else {
            detail::require(surface_paint_facet_edge_is_traversable(*record) &&
                record->neighbor_facet < topology.facet_count() && record->neighbor_facet != facet,
                "Page fill malformed topology neighbor");
            detail::require(record->orientation_flip == !(flags & mask(Flag::InconsistentWinding)),
                "Page fill topology orientation mismatch");
        }
        return *record;
    };

    const auto& record = checked_record(root, edge);
    if (record.manifold_flags & barriers) return {};
    const auto& reverse = checked_record(record.neighbor_facet, record.neighbor_edge);
    detail::require(reverse.neighbor_facet == root && reverse.neighbor_edge == edge &&
        reverse.orientation_flip == record.orientation_flip, "Page fill nonreciprocal topology");
    return {record.neighbor_facet, record.neighbor_edge, record.orientation_flip};
}

} // namespace Slic3r::GUI::PageFill::cpu_sparse
