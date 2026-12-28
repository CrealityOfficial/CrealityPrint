#ifndef slic3r_GUI_GpuPaintSparsePipeline_hpp_
#define slic3r_GUI_GpuPaintSparsePipeline_hpp_
// Shared CPU geometry preparation for the hierarchy working pipeline.
#include "libslic3r/SurfacePaint/SurfacePaintReachability.hpp"
#include "SparseFixedPoint.hpp"
#include "SparseDomain.hpp"
#include <memory>
namespace Slic3r::GUI {
PaintTopologyBuildResult gpu_paint_prepare_facet_region_topology(
    const indexed_triangle_set& mesh,
    std::shared_ptr<SurfacePaintFacetTopology>& out_topology,
    PaintTopologyBuildReport& out_report);
PaintBrushFootprint gpu_paint_normalize_brush_footprint(PaintBrushFootprint footprint);
} // namespace Slic3r::GUI
#endif
