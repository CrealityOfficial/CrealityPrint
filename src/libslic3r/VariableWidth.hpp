#ifndef slic3r_VariableWidth_hpp_
#define slic3r_VariableWidth_hpp_

#include "Polygon.hpp"
#include "ExtrusionEntity.hpp"
#include "Flow.hpp"

namespace Slic3r {
ExtrusionMultiPath thick_polyline_to_multi_path(const ThickPolyline&           thick_polyline,
                                                ExtrusionRole                  role,
                                                const Flow&                    flow,
                                                const float                    tolerance,
                                                const float                    merge_tolerance,
                                                double                         overhang,
                                                const std::optional<uint32_t>& perimeter_index = std::nullopt);
// Retain a positive single-edge fragment cut from a continuous wall loop.
ExtrusionMultiPath closed_wall_fragment_to_path(const ThickPolyline &fragment, ExtrusionRole role,
                                                const Flow &flow, uint32_t perimeter_index, double overhang);
// Monotonic top gap fill integrates both endpoint widths along each segment.
ExtrusionPaths monotonic_gap_paths(const ThickPolyline &line, const Flow &flow);
void               variable_width(const ThickPolylines&          polylines,
                                  ExtrusionRole                  role,
                                  const Flow&                    flow,
                                  const std::optional<uint32_t>& perimeter_index,
                                  std::vector<ExtrusionEntity*>& out);
// Clip constant-width paths and apply the minimum scaled length to each connected remainder.
void variable_width_clipped(const ThickPolylines &polylines, ExtrusionRole role, const Flow &flow,
                            const Polygons &clip, double min_length, std::vector<ExtrusionEntity *> &out);
} // namespace Slic3r

#endif
