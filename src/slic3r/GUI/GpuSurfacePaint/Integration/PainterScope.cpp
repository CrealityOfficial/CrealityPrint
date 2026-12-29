// Select one complete CPU or hierarchy-authority path before a stroke starts.
// Capability and unsupported-tool gates run before GPU work can begin.

#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "BrushInputPolicy.hpp"

#include "slic3r/GUI/GpuSurfacePaint/Policy/HierarchyRollout.hpp"

namespace Slic3r::GUI {

GpuPaintPathConfig GLGizmoPainterBase::gpu_paint_path_config_for_current_scope() const
{
    // All surface-paint gizmos share the sparse hierarchy authority path.
    // Their target annotations are selected by the compatibility layer.
    const bool authority_tool =
        get_painter_type() == PainterGizmoType::MMU_SEGMENTATION ||
        get_painter_type() == PainterGizmoType::FDM_SUPPORTS ||
        get_painter_type() == PainterGizmoType::SEAM ||
        get_painter_type() == PainterGizmoType::FUZZY_SKIN;
    GpuPaintPathConfig requested = authority_tool ?
        gpu_paint_authority_path_config() : gpu_paint_preview_path_config();
    requested.annotation_target = gpu_paint_annotation_target();

    if (m_gpu_paint_stroke_session.active &&
        m_gpu_paint_stroke_session.working_operation == GpuPaintWorkingOperation::RegionCells)
        return requested;

    if (gpu_page_region_tool_available())
        return requested;

    const bool height = m_cursor_type == TriangleSelector::HEIGHT_RANGE && gpu_height_range_available();
    GpuPaintBrushScope scope;
    scope.gpu_available = m_gpu_paint_acceleration.available();
    scope.authority_tool = authority_tool;
    scope.brush_tool = m_tool_type == ToolType::BRUSH;
    scope.surface_cursor = m_cursor_type == TriangleSelector::CursorType::CIRCLE ||
        m_cursor_type == TriangleSelector::CursorType::SPHERE;
    scope.height_cursor = height;
    scope.vertical_only = m_vertical_only;
    scope.horizontal_only = m_horizontal_only;
    scope.overhang_only = overhang_filter_active();
    return scope.supported() ? requested : GpuPaintPathConfig {};
}

} // namespace Slic3r::GUI
