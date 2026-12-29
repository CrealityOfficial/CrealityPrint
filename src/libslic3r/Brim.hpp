#ifndef slic3r_Brim_hpp_
#define slic3r_Brim_hpp_

#include "ExPolygon.hpp"
#include "ObjectID.hpp"
#include "Point.hpp"

#include <functional>
#include<map>
#include<vector>

namespace Slic3r {

class Print;
class PrintObject;
class Flow;
class ExtrusionEntityCollection;
class PrintTryCancel;

// Produce brim lines around those objects, that have the brim enabled.
// Collect islands_area to be merged into the final 1st layer convex hull.
ExtrusionEntityCollection make_brim(const Print& print, PrintTryCancel try_cancel, Polygons& islands_area);
void make_brim(const Print& print, PrintTryCancel try_cancel,
    Polygons& islands_area, std::map<ObjectID, ExtrusionEntityCollection>& brimMap,
    std::map<ObjectID, ExtrusionEntityCollection>& supportBrimMap,
    std::map<ObjectInstanceID, ExtrusionEntityCollection>& brimMapByInstance,
    std::map<ObjectInstanceID, ExtrusionEntityCollection>& supportBrimMapByInstance,
    std::vector<std::pair<ObjectID, unsigned int>>& objPrintVec,
    std::vector<unsigned int>& printExtruders,
    std::map<ObjectInstanceID, ExPolygons>* objectBrimAreasByInstanceOut = nullptr);

// Native model footprint, gap and forbidden inner/outer edges in object-local XY.
ExPolygons model_brim_exclusion(const PrintObject &source, const ExPolygons &footprint, float no_brim_offset);

// Reuse native brim geometry and infill rules on settled object-local bed data.
// occupied includes every other grounded model/support/brim footprint.
ExtrusionEntityCollection make_brim_from_footprint(const PrintObject &source, const ExPolygons &footprint,
    const ExPolygons &occupied, const Flow &flow, unsigned filament_id, const std::function<void()> &cancel = {},
    size_t instance_index = 0, const ExPolygons &centerline_exclusion = {});

// BBS: automatically make brim
ExtrusionEntityCollection make_brim_auto(const Print &print, PrintTryCancel try_cancel, Polygons &islands_area);

} // Slic3r

#endif // slic3r_Brim_hpp_
