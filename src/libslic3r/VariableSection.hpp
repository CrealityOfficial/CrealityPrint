#ifndef slic3r_VariableSection_hpp_
#define slic3r_VariableSection_hpp_

#include "ExPolygon.hpp"

namespace Slic3r::VariableSection {

// Internal build switch. No preset key or GUI control is registered.
bool enabled();

struct Parameters {
    // Flow::auto_extrusion_width(frExternalPerimeter, 0.4f) = 0.45 mm.
    // These are reference dimensions, independent of the configured nozzle.
    double reference_width_mm = 0.45;
    double max_upper_area_ratio = 0.4;
    double contour_tolerance_factor = 1.5;
    double contact_tolerance_factor = 0.1;
    double min_feature_width_factor = 10.;
    // Provisional area gate: a square with the minimum feature width.
    // Calibrate with printing samples; this is NOT an experimentally validated value.
    double min_area_width_squared_factor = 100.;
};

struct LayerPair {
    Polygons top_mask;
    Polygons top_outer_contours;
    Polygons upper_outer_contours;
    ExPolygons perimeter_coverage;
    ExPolygons top_fill;
    ExPolygons upper_fill;
    double solid_spacing_mm = 0.;
    double perimeter_spacing_mm = 0.;
    int wall_loops = 0;
};

// Read-only geometry predicate. Areas use the project's scaled coordinate units.
bool contours_aligned(const Polygons &top, const Polygons &upper, coord_t tolerance);
bool matches(const LayerPair &pair, const Parameters &parameters = {});

} // namespace Slic3r::VariableSection

#endif
