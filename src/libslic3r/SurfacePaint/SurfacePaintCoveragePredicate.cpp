#include "SurfacePaintCoverage.hpp"

namespace Slic3r {

bool surface_paint_coverage_meets_categorical_threshold_u16(
    PaintFootprintRelation relation,
    uint16_t coverage_u16,
    uint16_t error_bound_u16,
    uint16_t threshold_u16)
{
    if (relation == PaintFootprintRelation::Outside)
        return false;
    if (relation == PaintFootprintRelation::Inside)
        return true;
    if (relation != PaintFootprintRelation::Boundary)
        return false;

    const uint16_t lower_bound_u16 = coverage_u16 > error_bound_u16 ?
        static_cast<uint16_t>(coverage_u16 - error_bound_u16) : 0u;
    return lower_bound_u16 >= threshold_u16;
}

} // namespace Slic3r
