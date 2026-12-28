#ifndef slic3r_GUI_GpuPaintHierarchyRollout_hpp_
#define slic3r_GUI_GpuPaintHierarchyRollout_hpp_
#include <cstdint>
namespace Slic3r::GUI {
// Disabled is the CPU/default state and rejects unqualified compatibility requests.
// The intermediate development stages and their environment switches are retired.
enum class GpuPaintHierarchyRolloutStage : uint8_t {
    Disabled = 0,
    HierarchyAuthority = 4
};

// Page authority is rolled out independently from the already established
// structural-hierarchy authority. Brush includes ordinary drag paint and erase;
// RegionCells carries exact fill/gap-fill assignments through the same terminal
// Page receipt and history contract. GPU Working requires a qualified Page source.
enum class GpuPaintPageAuthorityRolloutStage : uint8_t {
    Disabled = 0,
    HeightRange = 1,
    HeightRangeAndBrush = 2,
    HeightRangeBrushAndRegionCells = 3
};
const char* gpu_paint_hierarchy_rollout_stage_name(GpuPaintHierarchyRolloutStage stage);
constexpr GpuPaintHierarchyRolloutStage gpu_paint_requested_hierarchy_rollout_stage()
{
    return GpuPaintHierarchyRolloutStage::HierarchyAuthority;
}
constexpr bool gpu_paint_hierarchy_authority_enabled(GpuPaintHierarchyRolloutStage stage)
{
    return stage == GpuPaintHierarchyRolloutStage::HierarchyAuthority;
}

constexpr GpuPaintPageAuthorityRolloutStage
gpu_paint_requested_page_authority_rollout_stage()
{
    return GpuPaintPageAuthorityRolloutStage::HeightRangeBrushAndRegionCells;
}

constexpr bool gpu_paint_height_range_page_authority_enabled(
    GpuPaintPageAuthorityRolloutStage stage)
{
    return stage == GpuPaintPageAuthorityRolloutStage::HeightRange ||
        stage == GpuPaintPageAuthorityRolloutStage::HeightRangeAndBrush ||
        stage == GpuPaintPageAuthorityRolloutStage::HeightRangeBrushAndRegionCells;
}

constexpr bool gpu_paint_brush_page_authority_enabled(
    GpuPaintPageAuthorityRolloutStage stage)
{
    return stage == GpuPaintPageAuthorityRolloutStage::HeightRangeAndBrush ||
        stage == GpuPaintPageAuthorityRolloutStage::HeightRangeBrushAndRegionCells;
}

constexpr bool gpu_paint_region_cells_page_authority_enabled(
    GpuPaintPageAuthorityRolloutStage stage)
{
    return stage == GpuPaintPageAuthorityRolloutStage::HeightRangeBrushAndRegionCells;
}

constexpr bool gpu_paint_page_authority_enabled(
    GpuPaintPageAuthorityRolloutStage stage)
{
    return gpu_paint_height_range_page_authority_enabled(stage) ||
        gpu_paint_brush_page_authority_enabled(stage) ||
        gpu_paint_region_cells_page_authority_enabled(stage);
}
} // namespace Slic3r::GUI
#endif
