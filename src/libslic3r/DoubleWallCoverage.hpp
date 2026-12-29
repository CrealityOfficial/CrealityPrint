#ifndef slic3r_DoubleWallCoverage_hpp_
#define slic3r_DoubleWallCoverage_hpp_
#include "ExPolygon.hpp"
#include "ObjectID.hpp"
#include <functional>
#include <string>
#include <vector>
namespace Slic3r {
class ExtrusionEntityCollection;
class Print;
struct DoubleWallCoverageWarning {
    ObjectID object_id;
    std::string object_name;
    // Model slicing layers only; mixed-color sublayers are not counted.
    size_t affected_layers = 0;
    // One-based model slicing layer indices.
    size_t first_layer = 0;
    size_t last_layer = 0;
    // Layer-top print_z, not the lowest Z of a mixed-color sublayer.
    double first_print_z = 0.;
    double last_print_z = 0.;
};
// Inspect actual perimeter paths, inheriting depth from enclosing loops.
// Distances and minimum continuous unsupported length are in mm.
// Gap fill and opposite external walls do not qualify as inner walls.
// Intentional single-wall regions are removed before measuring missing runs.
bool has_unsupported_double_wall_sections(
    const ExtrusionEntityCollection &perimeters, const ExPolygons &material_domain,
    double outer_inner_spacing_mm, double minimum_run_mm = 1.0,
    const std::function<void()> &cancel = {}, const ExPolygons &ignored_regions = {});
// Run on the slicing worker while Print is stable. Unused recipes are ignored.
std::vector<DoubleWallCoverageWarning> collect_double_wall_coverage_warnings(const Print &print);
} // namespace Slic3r
#endif
