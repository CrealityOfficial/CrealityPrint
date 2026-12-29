#pragma once

namespace Slic3r::GUI {

struct GpuPaintMeshResources;

// Render thread, after a filament remap. Forget captured images without
// touching paint data or requiring a current GL context.
void gpu_paint_invalidate_remap_display_cache(GpuPaintMeshResources& mesh) noexcept;

} // namespace Slic3r::GUI
