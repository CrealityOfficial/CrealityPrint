#include "SparsePipeline.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <utility>
namespace Slic3r::GUI {
PaintTopologyBuildResult gpu_paint_prepare_facet_region_topology(
    const indexed_triangle_set& mesh,
    std::shared_ptr<SurfacePaintFacetTopology>& out_topology,
    PaintTopologyBuildReport& out_report)
{
    out_topology.reset();
    auto topology = std::make_shared<SurfacePaintFacetTopology>();
    const auto result = surface_paint_build_facet_topology(mesh, *topology, out_report);
    if (result == PaintTopologyBuildResult::Success)
        out_topology = std::move(topology);
    return result;
}
PaintBrushFootprint gpu_paint_normalize_brush_footprint(
    PaintBrushFootprint footprint)
{
    if (footprint.primitive == PaintBrushPrimitive::Sphere ||
        footprint.primitive == PaintBrushPrimitive::Circle)
        footprint.end_world = footprint.start_world;
    return footprint;
}
} // namespace Slic3r::GUI
