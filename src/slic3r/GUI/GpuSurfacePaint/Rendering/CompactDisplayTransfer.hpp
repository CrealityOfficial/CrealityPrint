#ifndef slic3r_GUI_CompactDisplayTransfer_hpp_
#define slic3r_GUI_CompactDisplayTransfer_hpp_

#include "MeshResources.hpp"

namespace Slic3r::GUI {

// Same-context ownership handoff of one complete active display, never an
// additional history cache. The caller binds project/volume/geometry/context.
// All lifetime operations require that owner GL context to be current.
struct GpuPaintCompactDisplayTransfer {
    GpuPaintCompactDisplayCacheEntry display;
    // A Ready Page residency may be shared across this exact same-context
    // handoff. It keeps the canonical archive/cache and GL page image alive
    // while the painter owner is retired; the scene adopts it only after the
    // published value tuple has been checked again.
    std::shared_ptr<GpuPaintPagedStoreResidency> page_residency;
    // The indexed source body is immutable for a mesh revision. Keep its GL
    // names in the same same-context handoff so the ordinary scene does not
    // upload the 8M-facet position/index/normal streams again on painter exit.
    GLuint source_position_buffer = 0u;
    GLuint source_position_texture = 0u;
    GLuint source_facet_index_buffer = 0u;
    GLuint source_facet_index_texture = 0u;
    GLuint source_facet_normal_buffer = 0u;
    GLuint source_facet_normal_texture = 0u;
    size_t source_position_bytes = 0u;
    size_t source_facet_index_bytes = 0u;
    size_t source_facet_normal_bytes = 0u;
    size_t source_facet_count = 0u;
    int source_mesh_idx = -1;
    uint64_t source_mesh_revision = 0u;
    uint64_t source_domain_revision = 0u;
    GpuPaintIndexedSourceVisibility source_visibility;
    GpuPaintCompactDisplayTransfer() = default;
    ~GpuPaintCompactDisplayTransfer();
    GpuPaintCompactDisplayTransfer(const GpuPaintCompactDisplayTransfer&) = delete;
    GpuPaintCompactDisplayTransfer& operator=(const GpuPaintCompactDisplayTransfer&) = delete;
    GpuPaintCompactDisplayTransfer(GpuPaintCompactDisplayTransfer&&) noexcept;
    GpuPaintCompactDisplayTransfer& operator=(GpuPaintCompactDisplayTransfer&&) noexcept;
    // An exact indexed Page is complete without its optional compact tree.
    // This key is independent of projection so Page adoption retains every
    // revision/semantic/root/default binding when compact admission is denied.
    bool valid() const noexcept { return display.key.valid &&
        (display.projection != nullptr || page_residency != nullptr); }
    bool has_compact_display() const noexcept { return display.projection != nullptr; }
    bool source_valid() const noexcept
    {
        return source_position_buffer != 0u && source_position_texture != 0u &&
            source_facet_index_buffer != 0u && source_facet_index_texture != 0u &&
            source_facet_normal_buffer != 0u && source_facet_normal_texture != 0u &&
            source_facet_count != 0u && source_visibility.valid();
    }
};

bool gpu_paint_compact_display_transfer_ready(const GpuPaintMeshResources& source,
    const GpuPaintCanonicalPageBaseline& exact_value) noexcept;
bool gpu_paint_take_compact_display(GpuPaintMeshResources& source,
    const GpuPaintCanonicalPageBaseline& exact_value,
    GpuPaintCompactDisplayTransfer& target) noexcept;
bool gpu_paint_adopt_compact_display(GpuPaintMeshResources& target,
    GpuPaintCompactDisplayTransfer& source) noexcept;
bool gpu_paint_adopt_indexed_source(GpuPaintMeshResources& target,
    GpuPaintCompactDisplayTransfer& source) noexcept;
bool gpu_paint_adopt_paged_residency(GpuPaintMeshResources& target,
    GpuPaintCompactDisplayTransfer& source) noexcept;
void gpu_paint_release_compact_display_transfer(GpuPaintCompactDisplayTransfer&) noexcept;
// Requires proof that the original context was actually destroyed. A changed
// canvas/context pointer or failed SetCurrent is insufficient. Forget names
// without issuing deletes in a replacement context that may reuse the numbers.
void gpu_paint_abandon_compact_display_transfer(GpuPaintCompactDisplayTransfer&) noexcept;

} // namespace Slic3r::GUI
#endif
