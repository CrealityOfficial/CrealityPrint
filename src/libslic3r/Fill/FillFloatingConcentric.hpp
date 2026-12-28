#ifndef slic3r_FillFloatingConcentric_hpp_
#define slic3r_FillFloatingConcentric_hpp_

#include <memory>

#include "FillConcentric.hpp"
#include "../Arachne/WallToolPaths.hpp"

namespace Slic3r {

struct FloatingThickline : public ThickLine
{
    FloatingThickline(const Point& a, const Point& b, double wa, double wb, bool floating)
        : ThickLine(a, b, wa, wb), is_floating(floating) {}

    bool is_floating;
};
using FloatingThicklines = std::vector<FloatingThickline>;

// Each edge owns two endpoint widths and one slowdown flag.
struct FloatingThickPolyline : public ThickPolyline
{
    std::vector<bool> floating_edges;

    void set_smoothed_floating_edges(std::vector<bool> vertex_flags, bool closed);

    FloatingThickPolyline rebase_at(size_t idx) const;
    FloatingThicklines floating_thicklines() const;
    // Local to narrow floating infill; resolution is in mm.
    ExtrusionPaths to_extrusion_paths(ExtrusionRole role, const Flow& flow, double resolution) const;
    ExtrusionPaths to_extrusion_paths(ExtrusionRole role, const Flow& flow, double resolution,
        const PrintRegionConfig* config) const;
    void clip_end(double distance);
};
using FloatingThickPolylines = std::vector<FloatingThickPolyline>;

// Prepared once per make_fills call and read by every floating group on that layer.
struct FloatingShellSupport
{
    ExPolygons  unsupported_areas;
    BoundingBox unsupported_bounds;
    Polygons    sparse_footprints;
};

class FillFloatingConcentric : public FillConcentric
{
public:
    ~FillFloatingConcentric() override = default;

    // Sparse/void areas determine the slowdown marker. Actual lower sparse beads
    // are used separately to choose a supported start on a closed path.
    std::shared_ptr<const FloatingShellSupport> lower_support;

    void fill_surface_extrusion(const Surface* surface, const FillParams& params, ExtrusionEntitiesPtr& out) override;

protected:
    Fill* clone() const override { return new FillFloatingConcentric(*this); }

    static FloatingThickPolyline detect_floating_line(const ThickPolyline& line,
        const ExPolygons& floating_areas, double default_width, bool closed, bool force_no_detect);

    void _fill_surface_single(const FillParams& params, unsigned int thickness_layers,
        const std::pair<float, Point>& direction, ExPolygon expolygon, FloatingThickPolylines& thick_polylines_out);
    FloatingThickPolylines fill_surface_arachne_floating(const Surface* surface, const FillParams& params);
    FloatingThickPolylines resplit_order_loops(Point curr_point, const std::vector<const Arachne::ExtrusionLine*>& all_extrusions,
        const FloatingShellSupport& support, coord_t default_width);
};

} // namespace Slic3r

#endif // slic3r_FillFloatingConcentric_hpp_
