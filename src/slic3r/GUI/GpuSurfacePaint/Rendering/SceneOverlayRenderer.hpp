#ifndef slic3r_GUI_GpuPaintSceneOverlayRenderer_hpp_
#define slic3r_GUI_GpuPaintSceneOverlayRenderer_hpp_

// Read-only scene consumer. Returns true when the GPU supplied the surface,
// allowing the caller to skip legacy triangulation/rendering. A provisional
// GPU body also returns true but keeps complete_value_pending set. Inherited values
// need the already-drawn legacy baseline and return false. Published complete
// Stores remain renderable with a live exact annotation proof. When the
// optional pending output is true, the caller may show source geometry until
// the exact image is ready without materializing legacy paint triangles.

#include "libslic3r/Point.hpp"
#include "CompactDisplayTransfer.hpp"

#include <array>
#include <memory>
#include <vector>
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Color.hpp"

class wxGLContext;

namespace Slic3r {
class GLShaderProgram;
class GLVolume;
class Model;
class ModelObject;
class ModelVolume;
struct GpuPaintTestBodyRender;

namespace GUI {
class GLCanvas3D;
class GpuPaintCanonicalStoreOwner;

// Display-only offscreen options. They never acknowledge a normal scene frame.
struct GpuPaintSceneThumbnailOptions {
    GLCanvas3D* canvas = nullptr;
    bool ban_light = false;
    const CustomGCode::Info* custom_gcode = nullptr;
    const std::vector<ColorRGBA>* layer_colors = nullptr;
    const Transform3d* assembly_world_matrix = nullptr;

    // The caller owns the current shader and restores thumbnail mode after the draw.
    bool apply_to(GLShaderProgram& shader) const;
};
// A lifecycle marker restricts fallback; it never grants a render proof.
bool gpu_paint_scene_thumbnail_native_required(const Slic3r::GLVolume&) noexcept;
bool gpu_paint_indexed_source_fits(const ModelVolume& volume, uint64_t reserved_gpu_bytes);
bool gpu_paint_thumbnail_legacy_allowed(const GLVolume&, const ModelVolume&);

bool gpu_paint_render_committed_scene_overlay(
    const Slic3r::GLVolume&      volume,
    const Transform3d&           view_matrix,
    const Transform3d&           projection_matrix,
    const std::array<float, 2>&  z_range,
    const std::array<double, 4>& clipping_plane,
    bool complete_value_only = false,
    bool* complete_value_pending = nullptr,
    // True only for an annotation-verification wait with a geometry/timestamp-
    // qualified Legacy cache. Drawing it does not acknowledge GPU completion.
    bool* retain_current_legacy_cache = nullptr,
    const GpuPaintSceneThumbnailOptions* thumbnail = nullptr,
    GpuPaintTestBodyRender* test_body = nullptr);

// A compact-display decline must not expand an unaffordable legacy color cache.
// Check cache misses only; existing exact render data can continue to be used.
bool gpu_paint_admit_scene_legacy_expansion(uint64_t project_identity, const ModelVolume& volume);

// Release ordinary-scene GL derivatives before the painter allocates its own.
void gpu_paint_release_scene_overlay_cache_for_painter();
// After exact Model publication and logical painter exit, retire all paint-only
// scene derivatives on their owning context. A failed preflight changes nothing.
bool gpu_paint_release_scene_overlay_for_cpu(GLCanvas3D& canvas);

// Scalar publication evidence links an exact Page value to its published
// compatibility Store. No Page payload, framebuffer or complete-frame ACK is
// retained by these same-context active-display ownership transfers.
// A Page-native handoff is a distinct display authority. The preceding Model
// annotation is only fenced against mutation; it is never asserted equal to
// this Page value. Compatibility publication promotes this proof separately,
// preserving the Page display while binding the exact Published registry receipt
// and current annotation timestamp. Later annotation/history changes invalidate it.
bool gpu_paint_can_stage_page_scene_handoff(GLCanvas3D&, const Model&, const ModelObject&,
    const ModelVolume&, uint64_t mesh_hash, const GpuPaintCanonicalPageBaseline&,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>&, const GpuPaintMeshResources&);
bool gpu_paint_stage_page_scene_handoff(GLCanvas3D&, const Model&, const ModelObject&,
    const ModelVolume&, uint64_t mesh_hash, const GpuPaintCanonicalPageBaseline&,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>&, GpuPaintMeshResources&);
void gpu_paint_cancel_page_scene_handoff(GLCanvas3D&, uint64_t volume_id);
bool gpu_paint_page_scene_handoff_pending(const GLCanvas3D&) noexcept;
// All outgoing Page values must have actually drawn in the current frame.
// Called at SwapBuffers, including frames where no volume callback ran.
bool gpu_paint_page_scene_frame_complete(const GLCanvas3D&) noexcept;
void gpu_paint_record_compact_scene_publication(GLCanvas3D&, const Model&, const ModelObject&,
    const ModelVolume&, uint64_t mesh_hash, const GpuPaintCanonicalPageBaseline&,
    const SurfacePaintSparseStructuralIdentity&, uint64_t annotation_token);
// Repeated close callbacks retain an exact Published native Page handoff even
// after the source was moved. Replacements prepare privately before retiring
// any old display owner; returning true never acknowledges a presented frame.
bool gpu_paint_transfer_compact_to_scene(GLCanvas3D&, const Model&, const ModelObject&,
    const ModelVolume&, uint64_t mesh_hash, const SurfacePaintRevision&,
    const SurfacePaintSparseStructuralIdentity&, uint64_t annotation_token, GpuPaintMeshResources&);
void gpu_paint_begin_compact_entry_transfer(GLCanvas3D&, const Model&, const ModelObject&);
bool gpu_paint_compact_entry_transfer_pending(const GLCanvas3D&) noexcept;
// Returns true only for a same-context Scene -> Painter handoff whose proof
// matches this exact model/object/volume/mesh tuple and whose Page owner is
// still usable.  Entry preparation uses this gate to avoid allocating a
// disposable Store-derived bootstrap residency before consuming the handoff.
bool gpu_paint_compact_entry_transfer_matches(const GLCanvas3D&, const Model&,
    const ModelObject&, const ModelVolume&, uint64_t mesh_hash) noexcept;
bool gpu_paint_consume_compact_entry_transfer(GLCanvas3D&, const Model&, const ModelObject&,
    const ModelVolume&, uint64_t mesh_hash, const SurfacePaintSparseStructuralIdentity&,
    GpuPaintMeshResources&, bool* pending = nullptr);
void gpu_paint_finish_compact_transfer(GLCanvas3D&, bool entering);
// Only the actual context owner may report this, after its destructor ran.
// Temporary SetCurrent failure must retain live names and their memory charge.
void gpu_paint_compact_context_destroyed(const wxGLContext*) noexcept;

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_GpuPaintSceneOverlayRenderer_hpp_
