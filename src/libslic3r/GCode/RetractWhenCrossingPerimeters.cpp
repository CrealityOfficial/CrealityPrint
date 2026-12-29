#include "../ClipperUtils.hpp"
#include "../Layer.hpp"
#include "../Polyline.hpp"

#include "RetractWhenCrossingPerimeters.hpp"

namespace Slic3r {

void RetractWhenCrossingPerimeters::reset()
{
    m_layer = nullptr;
    m_internal_islands.clear();
    m_aabbtree_internal_islands.clear();
    m_support_islands.polys = nullptr;
    m_support_islands.tree.clear();
    m_support_no_retract_areas.polys = nullptr;
    m_support_no_retract_areas.tree.clear();
}

bool RetractWhenCrossingPerimeters::inside_support_islands(const ExPolygons &islands, const Polyline &travel)
{
    return inside_cached(m_support_islands, islands, travel);
}

bool RetractWhenCrossingPerimeters::inside_support_no_retract_areas(const ExPolygons &areas, const Polyline &travel)
{
    return inside_cached(m_support_no_retract_areas, areas, travel);
}

bool RetractWhenCrossingPerimeters::inside_cached(ExPolygonCache &cache, const ExPolygons &polys, const Polyline &travel)
{
    if (cache.polys != &polys) {
        cache.polys = nullptr;
        std::vector<AABBTreeIndirect::BoundingBoxWrapper> bboxes;
        bboxes.reserve(polys.size());
        for (size_t i = 0; i < polys.size(); ++i)
            bboxes.emplace_back(i, get_extents(polys[i]));
        cache.tree.build_modify_input(bboxes);
        cache.polys = &polys;
    }
    if (polys.empty())
        return false;

    // ExPolygon::contains currently tests the uninflated bounds (its inflated()
    // return value is discarded). Preserve that boundary behavior here.
    const BoundingBox bbox_travel = get_extents(travel);
    const AABBTree::BoundingBox bbox_query{ bbox_travel.min, bbox_travel.max };
    bool inside = false;
    AABBTreeIndirect::traverse(cache.tree,
        [&bbox_query](const AABBTree::Node &node) {
            return bbox_query.intersects(node.bbox);
        },
        [&polys, &travel, &bbox_travel, &inside](const AABBTree::Node &node) {
            // The tree has already performed contains()'s bounding-box rejection.
            // Run its exact predicate without rescanning either set of vertices
            // for bounding boxes on every candidate island.
            const BoundingBox island_bounds(node.bbox.min(), node.bbox.max());
            if (!island_bounds.overlap(bbox_travel))
                return true;
            if (diff_pl(travel, polys[node.idx]).empty()) {
                inside = true;
                return false;
            }
            return true;
        });
    return inside;
}

bool RetractWhenCrossingPerimeters::travel_inside_internal_regions(const Layer &layer, const Polyline &travel)
{
    if (m_layer != &layer) {
        // Update cache.
        m_layer = &layer;
        m_internal_islands.clear();
        m_aabbtree_internal_islands.clear();
        // Collect expolygons of internal slices.
        for (const LayerRegion *layerm : layer.regions())
            for (const Surface &surface : layerm->get_slices().surfaces)
                if (surface.is_internal())
                    m_internal_islands.emplace_back(&surface.expolygon);
        // Calculate bounding boxes of internal slices.
        std::vector<AABBTreeIndirect::BoundingBoxWrapper> bboxes;
        bboxes.reserve(m_internal_islands.size());
        for (size_t i = 0; i < m_internal_islands.size(); ++ i)
            bboxes.emplace_back(i, get_extents(*m_internal_islands[i]));
        // Build AABB tree over bounding boxes of internal slices.
        m_aabbtree_internal_islands.build_modify_input(bboxes);
    }

    BoundingBox           bbox_travel = get_extents(travel);
    AABBTree::BoundingBox bbox_travel_eigen{ bbox_travel.min, bbox_travel.max };
    int result = -1;
    bbox_travel.offset(SCALED_EPSILON);
    AABBTreeIndirect::traverse(m_aabbtree_internal_islands, 
        [&bbox_travel_eigen](const AABBTree::Node &node) {
            return bbox_travel_eigen.intersects(node.bbox);
        },
        [&travel, &bbox_travel, &result, &islands = m_internal_islands](const AABBTree::Node &node) {
            assert(node.is_leaf());
            assert(node.is_valid());
            Polygons clipped = ClipperUtils::clip_clipper_polygons_with_subject_bbox(*islands[node.idx], bbox_travel);
            if (diff_pl(travel, clipped).empty()) {
                // Travel path is completely inside an "internal" island. Don't retract.
                result = int(node.idx);
                // Stop traversal.
                return false;
            }
            // Continue traversal.
            return true;
        });
    return result != -1;
}

} // namespace Slic3r
