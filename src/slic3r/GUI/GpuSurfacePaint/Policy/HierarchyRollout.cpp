#include "HierarchyRollout.hpp"
namespace Slic3r::GUI {
const char* gpu_paint_hierarchy_rollout_stage_name(GpuPaintHierarchyRolloutStage stage)
{
    switch (stage) {
    case GpuPaintHierarchyRolloutStage::Disabled: return "disabled";
    case GpuPaintHierarchyRolloutStage::HierarchyAuthority: return "hierarchy_authority";
    }
    return "unknown";
}
} // namespace Slic3r::GUI
