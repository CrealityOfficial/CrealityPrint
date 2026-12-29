#pragma once
#include "libslic3r/Point.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace Slic3r::GUI::PageHoverTest {
// The caller keeps the production topology alive and unchanged; no dense copy.
class BorrowedFacetNeighbors {
public:
    explicit BorrowedFacetNeighbors(const SurfacePaintFacetTopology& topology):m_topology(topology) {}
    size_t size()const {return m_topology.facet_count();}
    Vec3i32 operator[](size_t root)const {
        if(root>=size()||root>std::numeric_limits<uint32_t>::max())
            throw std::runtime_error("borrowed topology root out of range");
        Vec3i32 neighbors(-1,-1,-1);
        const auto* records=m_topology.facet(static_cast<uint32_t>(root));
        if(!records)throw std::runtime_error("borrowed topology root unavailable");
        for(uint8_t edge=0;edge<kSurfacePaintFacetEdgeCount;++edge) {
            const auto& record=(*records)[edge];
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::NonManifold))
                throw std::runtime_error("borrowed topology non-manifold edge");
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::Degenerate))
                throw std::runtime_error("borrowed topology degenerate edge");
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::OppositeFace))
                throw std::runtime_error("borrowed topology opposite face");
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::DuplicateFace))
                throw std::runtime_error("borrowed topology duplicate face");
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::InconsistentWinding))
                throw std::runtime_error("borrowed topology inconsistent winding (same-direction edge)");
            if(surface_paint_facet_edge_has_flag(record,PaintFacetEdgeFlag::Boundary)) {
                if(record.manifold_flags!=surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::Boundary)||
                    record.neighbor_facet!=kSurfacePaintInvalidFacet||record.neighbor_edge!=kSurfacePaintInvalidEdge||
                    record.orientation_flip)
                    throw std::runtime_error("borrowed topology invalid boundary record");
                continue;
            }
            if(record.manifold_flags!=surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::Manifold))
                throw std::runtime_error("borrowed topology unsupported edge classification");
            if(!record.orientation_flip)throw std::runtime_error("borrowed topology same-direction edge");
            if(record.neighbor_facet>=size()||record.neighbor_facet>static_cast<uint32_t>(std::numeric_limits<int>::max())||
                record.neighbor_edge>=kSurfacePaintFacetEdgeCount)
                throw std::runtime_error("borrowed topology neighbor out of range");
            const auto* reciprocal=m_topology.edge(record.neighbor_facet,record.neighbor_edge);
            if(!reciprocal||reciprocal->neighbor_facet!=root||reciprocal->neighbor_edge!=edge||
                !reciprocal->orientation_flip||
                reciprocal->manifold_flags!=surface_paint_facet_edge_flag_mask(PaintFacetEdgeFlag::Manifold))
                throw std::runtime_error("borrowed topology nonreciprocal edge");
            neighbors[edge]=static_cast<int>(record.neighbor_facet);
        }
        return neighbors;
    }
private:
    const SurfacePaintFacetTopology& m_topology;
};
}
