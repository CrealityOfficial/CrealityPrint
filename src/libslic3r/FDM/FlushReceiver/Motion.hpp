#ifndef slic3r_FDM_FlushReceiver_Motion_hpp_
#define slic3r_FDM_FlushReceiver_Motion_hpp_

#include "../../ExtrusionEntity.hpp"
#include "../../ClipperUtils.hpp"

namespace Slic3r::FlushReceiver {

// Fitted planar extrusion only. Lengths are mm, volumes mm3. Invalid or
// incomplete motion returns NaN rather than borrowing its mirror chord length.
double receiver_motion_length(const Polyline& path);
double receiver_motion_volume(const ExtrusionEntity& entity);
// Upper bound on G1 volume whose XY endpoints may coincide at .001 mm output
// precision. Such material cannot receive cleaning credit, even with positive E.
double receiver_motion_rounding_loss(const ExtrusionEntity& entity);
// Executed moves + one initial point, for the existing E rounding bound.
std::size_t receiver_motion_point_count(const Polyline& path);
bool receiver_motion_has_arcs(const Polyline& path);
bool receiver_motion_point_at(const Polyline& path, double distance_mm, Point& point);

// Slice by executed distance; never refit a source or mutate its points.
bool receiver_motion_slice(const Polyline& source, double begin_mm, double end_mm, Polyline& output);

// Chords for geometry queries only. error_scaled bounds their distance from
// the arc, including integer endpoint rounding. Linear paths are unchanged.
bool receiver_motion_sample(const Polyline& source, Polyline& output, double& error_scaled);
enum class MotionFootprintBound { Outer, Inner };
Polygons receiver_motion_footprint(const ExtrusionPath& path, double radius_scaled,
    MotionFootprintBound bound, ClipperLib::EndType ends = DefaultEndType);

// Role-independent complete-root envelope for protection associations.
bool receiver_motion_footprint(const ExtrusionEntity& entity, Polygons& output);

// Native support seam selection and clipping use the same arc metric as the
// reservation. Path order, flow, role and metadata survive the rotation.
bool receiver_motion_rotate_loop(ExtrusionLoop& loop, const Point& nearest);
bool receiver_motion_clip_end(const ExtrusionPaths& source, double clip_mm, ExtrusionPaths& output);

} // namespace Slic3r::FlushReceiver
#endif
