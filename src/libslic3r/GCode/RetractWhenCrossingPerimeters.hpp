#ifndef slic3r_RetractWhenCrossingPerimeters_hpp_
#define slic3r_RetractWhenCrossingPerimeters_hpp_

#include <vector>

#include "../AABBTreeIndirect.hpp"
#include "../ExPolygon.hpp"

namespace Slic3r {

// Forward declarations.
class Layer;
class Polyline;

class RetractWhenCrossingPerimeters
{
public:
    void    reset();
    bool    travel_inside_internal_regions(const Layer &layer, const Polyline &travel);
    // Same result as walking polys and calling ExPolygon::contains(travel).
    bool    inside_support_islands(const ExPolygons &islands, const Polyline &travel);
    bool    inside_support_no_retract_areas(const ExPolygons &areas, const Polyline &travel);

private:
    using AABBTree = AABBTreeIndirect::Tree<2, coord_t>;
    struct ExPolygonCache {
        const ExPolygons *polys { nullptr };
        AABBTree          tree;
    };
    bool    inside_cached(ExPolygonCache &cache, const ExPolygons &polys, const Polyline &travel);

    // Last object layer visited, for which a cache of internal islands was created.
    const Layer                        *m_layer { nullptr };
    // Internal islands only, referencing data owned by m_layer->regions()->surfaces().
    std::vector<const ExPolygon*>       m_internal_islands;
    // Search structure over internal islands.
    AABBTree                            m_aabbtree_internal_islands;
    ExPolygonCache                      m_support_islands;
    ExPolygonCache                      m_support_no_retract_areas;
};

} // namespace Slic3r

#endif // slic3r_RetractWhenCrossingPerimeters_hpp_
