#ifndef slic3r_NoWipeTowerPrintStartInternal_hpp_
#define slic3r_NoWipeTowerPrintStartInternal_hpp_

#include "../AABBTreeLines.hpp"

#include <map>
#include <memory>
#include <vector>

namespace Slic3r {

class Layer;

struct PrintStartWallIndex {
    bool built = false;
    double max_half_width = 0.;
    std::vector<double> half_widths;
    std::unique_ptr<AABBTreeLines::LinesDistancer<Line>> distancer;
};

double no_wipe_tower_wall_clearance(const Layer* layer, const Point& point,
    double distance_mm, std::map<const Layer*, PrintStartWallIndex>& indices);

} // namespace Slic3r

#endif // slic3r_NoWipeTowerPrintStartInternal_hpp_
