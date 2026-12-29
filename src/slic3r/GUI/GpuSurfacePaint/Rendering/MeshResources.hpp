#ifndef slic3r_GUI_MeshResources_hpp_
#define slic3r_GUI_MeshResources_hpp_

// Module contract:
// Owns persistent per-mesh GPU resources used to mirror committed CPU paint
// state and render the interactive overlay. All methods that touch GLuint values
// require the GUI render thread with a current application GL context. The CPU
// selector remains authoritative; these resources are disposable acceleration
// caches and must not be serialized as paint truth.

#include <glad/gl.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <vector>

#include "../Geometry/Domain.hpp"
#include "../Policy/PathConfig.hpp"
#include "PendingPreviewCandidates.hpp"
#include "CompactDisplayPreparationPolicy.hpp"
#include "RenderObservation.hpp"
#include "IndexedSourceVisibility.hpp"
#include "PersistentHierarchyRuntime.hpp"
#include "../Geometry/SparseDomain.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Color.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

namespace Slic3r {
class MeshChunkTree;
struct SurfacePaintHierarchySnapshot;
}

namespace Slic3r::GUI {
// Lossless scalar Page key; never retains the baseline's owners.
inline std::array<uint64_t,16> gpu_paint_render_page_scalars(
    const GpuPaintCanonicalPageBaseline& value, uint64_t mesh_hash, uint64_t token) noexcept
{
    const auto& i=value.semantic_identity;
    return {{value.revision.mesh_revision,value.revision.domain_revision,value.revision.commit_revision,
        value.revision.stroke_id,value.root_count,uint64_t(value.default_state),i.version,i.root_count,
        i.chunk_roots,i.visible_hash,i.structure_hash,i.logical_node_count,mesh_hash,token,0u,value.version}};
}
struct GpuPaintHeightRangePreview;
class GpuPaintHeightCompactRecipe;
class GpuPaintPagedStoreResidency;

// One render call. A Store identity can reuse a matching captured image;
// its optional view must be independently qualified before a cold capture.
// A Page stroke may instead lease its existing immutable source residency.
// Neither variant may capture working paint as a committed baseline.
struct GpuPaintCommittedFrameBaseline {
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity identity;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    GpuPaintPersistentHierarchyGlView view;
    // Optional exact stroke-start Page/Store residency, already retained and
    // charged by the working runtime. This one-call lease survives authority
    // publication without turning the old image into a receipt for the target.
    std::shared_ptr<GpuPaintPagedStoreResidency> page_owner;
};

// Display-only proof that the last complete height composite may be relabelled
// as the just-published Store framebuffer. The image is never authority: the
// commit path arms target_* only after the exact final working view and Store
// identity agree, and the renderer still requires the same camera/viewport/
// shader context before adopting it. Any mismatch falls back to a normal
// committed hierarchy draw.
struct GpuPaintCommittedFrameAdoptionReceipt {
    uint64_t capture_context_signature = 0u;
    uint64_t height_stroke_id = 0u;
    uint64_t height_revision = 0u;
    uint64_t base_commit_revision = 0u;
    uint32_t height_target_state = 0u;
    std::array<float, 3> height_z_row{};
    bool captured_height_composite = false;
    bool pending = false;
    SurfacePaintRevision target_revision{};
    SurfacePaintSparseStructuralIdentity target_identity{};
    SurfacePaintState target_default_state = SurfacePaintState::Unpainted;
};

// Display-only Page-native proof. No archive, working view or CPU projection is
// retained by the image. PageSemanticIdentityV2 must never be cast to a Store
// structural identity. The existing color/depth allocation has only one owner.
struct GpuPaintPageFrameSnapshot {
    SurfacePaintRevision revision;
    GpuPaintPageSemanticIdentityV2 identity;
    uint64_t context_signature = 0u;
    uint64_t context_without_height_guide_signature = 0u;
    // Model, camera, projection, clipping, palette, program, model guides,
    // height guide. These diagnose misses; the full context still qualifies.
    std::array<uint64_t, 8> context_part_signatures{};
    uint64_t input_signature = 0u;
    uint64_t stroke_id = 0u;
    uint64_t hits = 0u;
    uint64_t lookup_fault_count = 0u;
    GLint viewport_width = 0;
    GLint viewport_height = 0;
    GLint framebuffer = 0;
    GLint samples = 0;
    bool valid = false;
    bool committed = false;
    // Accepted-prefix pixels held during preparation; never exact successor evidence.
    bool display_only = false;
};

// Product-level gates for the current persistent render path. These switches are
// read by the host between operations and are not a substitute for the immutable
// per-stroke GpuPaintResolvedPath.
struct GpuPaintFeatureConfig {
    bool gpu_first_enabled = false;
    bool gpu_first_allow_mixed_fallback = true;
    bool gpu_first_force_source_facet_mode = true;
    bool gpu_first_debug_log = false;
};

// Diagnostic result of render-path eligibility evaluation. Non-GPU values explain
// why the host must render through the legacy selector path.
enum class GpuPaintRenderPathState : uint8_t {
    Unknown = 0,
    GPU,
    DisabledByConfig,
    UnsupportedGL,
    WrongTool,
    PointerCursor,
    WrongShader,
    MissingMeshResources,
    MixedSourceFacetFallback,
    RendererNotReady,
    SparsePreviewNotReady
};

struct GpuPaintRenderChunk {
    BoundingBoxf3 bbox_local;
    uint32_t      facet_count = 0;
    uint32_t      first_facet = 0; // Offset in the immutable chunk-to-source map.
};

// Display-only accepted-prefix color. Depth always comes from the canonical
// geometry cache outside the repaint region and current source raster inside.
struct GpuPaintPendingColorCache {
    GLuint fbo = 0u, color = 0u;
    GLsizei width = 0, height = 0, samples = 0;
    uint64_t signature = 0u;
    bool valid = false;
    bool reachable_source_draw = false;
    GpuPaintPageFrameSnapshot frame;
    std::vector<std::array<float, 4>> input_words;
};

struct GpuPaintRenderVisibilityStats {
    bool     valid = false;
    bool     sampled_this_frame = false;
    uint64_t sample_render_count = 0;
    uint32_t chunk_count = 0;
    uint32_t visible_chunk_count = 0;
    uint64_t total_facet_count = 0;
    uint64_t visible_facet_count = 0;
};

struct GpuPaintRenderTimerQuery {
    GLuint   id = 0;
    bool     pending = false;
    uint64_t render_count = 0;
};

enum class GpuPaintPageDrawStage : uint8_t {
    Base, Paint, ProbeBase, ProbePaint, Prepare, SourceBody, Pending, Count
};

// Fixed diagnostic ring. Timestamp pairs can coexist with GL_TIME_ELAPSED
// and fault/coverage queries; unavailable slots are skipped, never waited on.
struct GpuPaintPageDrawTimingFrame {
    static constexpr size_t max_segments = 32u;
    std::array<GLuint, max_segments * 2u> ids{};
    std::array<GpuPaintPageDrawStage, max_segments> stages{};
    uint32_t count = 0u, dropped = 0u;
    bool pending = false;
    uint64_t render_count = 0u, stroke_id = 0u, archive_revision = 0u;
    uint64_t publication_serial = 0u, working_revision = 0u;
};

// Bounded per-stroke comparison of pending rejection/depth rules. All query
// passes are private and color/depth masked; they never publish a paint value.
struct GpuPaintPendingCompositeProbe {
    std::array<GLuint, 5> ids{};
    bool pending = false;
    uint64_t stroke_id = 0u;
    uint64_t render_count = 0u;
    uint64_t input_revision = 0u;
    uint64_t input_records = 0u;
    uint64_t budget_stroke_id = 0u;
    uint32_t budget_stage_mask = 0u;
    uint32_t stage = 0u;
    bool cached = false;
};

// Diagnostic-only asynchronous coverage sample for a visible paint draw. It
// records fragments which actually passed the framebuffer tests, without a
// synchronous glReadPixels stall. A stable camera/full-mesh draw should have a
// stable count; a sharp jump identifies framebuffer/depth/raster state changes
// independently from hierarchy publication changes.
struct GpuPaintRenderCoverageQuery {
    GLuint   id = 0;
    bool     active = false;
    bool     pending = false;
    uint64_t render_count = 0u;
    uint64_t stroke_id = 0u;
    uint64_t input_signature = 0u;
    uint64_t publication_serial = 0u;
    uint64_t working_revision = 0u;
};

// Renderer-side fault feedback is intentionally separate from hierarchy paint
// state. A GLSL 1.40 fault-only occlusion pass discards every valid fragment;
// any surviving sample marks the exact publication tuple as unsafe. The query
// is polled without waiting on a later frame. A completed query also certifies
// that exact immutable tuple so continuous redraw does not issue another hidden
// full-mesh probe; a different publication tuple receives its own probe.
struct GpuPaintHierarchyLookupFaultQuery {
    GLuint   id = 0;
    // A bounded set of disjoint probe intervals permits probe + visible draw
    // while each archive batch is resident. Every interval must complete before
    // certifying the tuple; visible fragments never enter these queries.
    static constexpr uint32_t max_segments = 65u;
    std::array<GLuint, max_segments - 1u> segment_ids {};
    std::array<std::array<uint32_t, 2>, max_segments> segment_roots {};
    // Optional GL 4.3 diagnostic only: one fixed 128-byte record, read after
    // a zero-timeout fence poll. No full-frame readback or shared Page writes.
    GLuint detail_buffer = 0u;
    GLsync detail_fence = nullptr;
    bool detail_enabled = false;
    const char* detail_status = "not_prepared";
    bool lookup_failed = false;
    uint32_t segment_count = 1u;
    uint32_t segments_ended = 0u;
    uint32_t segments_polled = 0u;
    // active covers the interval after a successful glBeginQuery and before
    // its mandatory glEndQuery. pending starts only after that pair completed
    // successfully and therefore means the result may be polled safely.
    bool     active = false;
    bool     pending = false;
    bool     completed = false;
    uint64_t publication_serial = 0u;
    uint64_t working_revision = 0u;
    uint64_t logical_hash = 0u;
};

// Pure state-machine admission shared with CPU-only tests. poll() must run
// before this check so a newly available result can transition pending to
// completed. A tuple change invalidates the completion certificate without
// requiring mutable reset bookkeeping at publication time.
inline bool gpu_paint_hierarchy_fault_probe_should_begin(
    const GpuPaintHierarchyLookupFaultQuery& query,
    uint64_t publication_serial,
    uint64_t working_revision,
    uint64_t logical_hash) noexcept
{
    if (query.active || query.pending || query.detail_fence != nullptr)
        return false;

    return !query.completed ||
           query.publication_serial != publication_serial ||
           query.working_revision != working_revision ||
           query.logical_hash != logical_hash;
}

// Only the notification waits. A provisional frame never becomes a receipt,
// even after the timeout. Repeated redraws must not restart the grace period.
struct GpuPaintPreviewWarningDelay {
    static constexpr uint64_t grace_us = 750000u;
    uint64_t deadline_us = 0u;

    bool waiting(uint64_t now_us) noexcept
    {
        if (!deadline_us)
            deadline_us = now_us + grace_us;
        return now_us < deadline_us;
    }
    void reset() noexcept { deadline_us = 0u; }
};

// Owns all persistent OpenGL objects and CPU upload shadows for one mesh/domain
// revision. init_mesh_resources() establishes ownership; release_mesh_resources()
// deletes owned GL names and invalidates all borrowed texture overrides. The
// vectors are upload/debug mirrors, not authoritative committed state.
class GpuPaintWorkingPageArchive;
struct GpuPaintRootDisplayProjection;
class GpuPaintCompactDisplayReuse;
struct GpuPaintLegacyCompactProjection;

// Immutable value keys do not keep a discarded history branch alive. GL
// publication serials qualify a residency, not the identity of its Page value.
struct GpuPaintCompactDisplayValueKey {
    std::weak_ptr<const GpuPaintWorkingPageArchive> archive;
    std::weak_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    std::weak_ptr<const CanonicalPageSource> canonical_source;
    SurfacePaintRevision revision;
    GpuPaintPageSemanticIdentityV2 identity;
    uint32_t root_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    int mesh_idx = -1;
    bool valid = false;
};

// Complete display derivatives only. Ownership moves between this bounded
// cache and the active fields; it never duplicates buffers or framebuffer proof.
struct GpuPaintCompactDisplayCacheEntry {
    GpuPaintCompactDisplayValueKey key;
    std::shared_ptr<GpuPaintRootDisplayProjection> projection;
    GLuint root_display_buffer = 0u, root_display_texture = 0u;
    GLuint mixed_root_buffer = 0u, mixed_root_texture = 0u;
    GLuint mixed_group_buffer = 0u, mixed_group_texture = 0u;
    GLuint mixed_tail_buffer = 0u, mixed_tail_texture = 0u;
    size_t root_display_bytes = 0u, mixed_root_bytes = 0u;
    size_t mixed_group_bytes = 0u, mixed_group_split_bytes = 0u;
    uint64_t retained_bytes = 0u;
};

struct GpuPaintMeshResources {
    int                             mesh_idx = -1;
    uint64_t                        mesh_revision = 0;
    // Revision of the mesh-derived logical paint domain uploaded to this resource.
    // Phase 0 currently rebuilds the domain with the mesh, so both revisions match.
    uint64_t                        domain_revision = 0;
    size_t                          source_facet_count = 0;
    GpuPaintIndexedSourceVisibility  indexed_source_visibility;
    GLsizei                         index_count = 0;
    bool                            initialized = false;
    bool                            enabled_for_mesh = false;
    bool                            full_state_upload_required = true;
    bool                            has_mixed_source_facets = false;
    GpuPaintDomainMode              domain_mode = GpuPaintDomainMode::Disabled;
    size_t                          domain_facet_desc_count = 0;
    size_t                          domain_page_count = 0;
    size_t                          domain_cell_count = 0;
    size_t                          domain_neighbor_count = 0;
    float                           domain_target_cell_size_ws = 0.0f;
    bool                            lightweight_overlay = false;
    // Frozen at resource rebuild. Page working does not use the P3 Shadow
    // allocator or legacy GPU facet-neighbour/coverage resources.
    bool                            page_native_resources = false;
    // P2B-W1 sparse resources are an explicit shadow-side owner. The legacy
    // renderer never reads this member unless a later package opts in; keeping
    // it here makes rebuild/release ordering unambiguous and idempotent.
    // Explicitly links the embedded sparse owner back to this Phase-0 record.
    // Sparse release preserves the pointer; standalone sparse resources keep a
    // null owner and therefore cannot qualify a P4H seed by accident.
    GpuPaintSparseDomainResources   sparse_domain {this};
    // P4H-W2 owns its verified, double-buffered hierarchy image at the same
    // per-mesh GL lifetime boundary as the overlay geometry. The runtime never
    // borrows Phase-0 label buffers: roots, pages, slot generations, and the
    // publication header are self-owned. release_mesh_resources() must release
    // this owner on the GUI thread before deleting the older sparse/overlay
    // objects. Physical GL names and generations are disposable residency and
    // never become paint identity or serialized state.
    // Mutable only so const render submission may perform the runtime's
    // zero-timeout publication-fence poll at a frame boundary and promote the
    // exact verified tuple into committed renderer residency. Rendering never
    // stages an image or changes logical Store authority; those transitions
    // stay with the rollout bridge.
    mutable GpuPaintPersistentHierarchyRuntime persistent_hierarchy;
    // Derived GL owner only; immutable CPU Store remains the authority.
    mutable std::shared_ptr<GpuPaintPagedStoreResidency> paged_store_residency;
    // Candidate Page residency is built beside the current renderer owner.
    // Publication swaps it only after READY; rejection drops it without
    // exposing a blank frame or releasing the previous Page generation.
    mutable std::shared_ptr<GpuPaintPagedStoreResidency>
        page_authority_residency_pending;
    mutable GpuPaintHierarchyLookupFaultQuery hierarchy_lookup_fault_query;
    mutable bool                    hierarchy_lookup_fault_latched = false;
    mutable uint64_t                hierarchy_lookup_fault_publication_serial = 0u;
    mutable uint64_t                hierarchy_lookup_fault_working_revision = 0u;
    mutable uint64_t                hierarchy_lookup_fault_logical_hash = 0u;
    mutable uint64_t                hierarchy_lookup_fault_count = 0u;

    // Keep the failed tuple quarantined, including when revisiting it after
    // Undo. Only a fully polled clean probe for the view in use can retire
    // the mesh-wide restriction on caching a different publication.
    bool lookup_fault_blocks_view(const GpuPaintPersistentHierarchyGlView& view) const noexcept
    {
        if (!hierarchy_lookup_fault_count)
            return false;
        if (hierarchy_lookup_fault_publication_serial == view.publication_serial &&
            hierarchy_lookup_fault_working_revision == view.working_revision &&
            hierarchy_lookup_fault_logical_hash == view.logical_hash) {
            hierarchy_lookup_fault_latched = true;
            return true;
        }
        const auto& query = hierarchy_lookup_fault_query;
        if (hierarchy_lookup_fault_latched && view.resident && view.publication_verified &&
            query.completed && !query.active && !query.pending && !query.detail_fence &&
            !query.lookup_failed && query.segment_count != 0u &&
            query.segments_ended == query.segment_count && query.segments_polled == query.segment_count &&
            query.publication_serial == view.publication_serial &&
            query.working_revision == view.working_revision && query.logical_hash == view.logical_hash)
            hierarchy_lookup_fault_latched = false;
        return false;
    }

    GLuint                          vertex_vbo = 0;
    GLuint                          index_ibo = 0;
    GLuint                          source_position_buffer = 0;
    GLuint                          source_position_tbo_texture = 0;
    GLuint                          source_facet_index_buffer = 0;
    GLuint                          source_facet_index_tbo_texture = 0;
    GLuint                          source_chunk_facet_buffer = 0;
    GLuint                          source_chunk_facet_texture = 0;
    size_t                          source_chunk_facet_bytes = 0;
    mutable uint64_t                source_chunk_projection_signature = 0;
    mutable std::vector<std::array<int, 4>> source_chunk_screen_bounds;
    GLuint                          source_facet_normal_ssbo = 0;
    GLuint                          source_facet_normal_tbo_texture = 0;
    mutable std::shared_ptr<GpuPaintRootDisplayProjection> root_display_projection;
    mutable GpuPaintCompactDisplayValueKey compact_display_value_key;
    mutable std::vector<GpuPaintCompactDisplayCacheEntry> compact_display_history_cache;
    // Bound upload work while preparing an exact committed display. This is
    // display scheduling, never an authority or complete-frame receipt.
    mutable bool                    compact_commit_preparation = false;
    mutable GpuPaintDisplayUploadBudget display_upload_budget;
    // Only the finalization timer owns this wait. Cold/Undo preparations use
    // the same upload budget without authorizing the queued-Pending wait view.
    mutable bool                    finalization_compact_wait = false;
    // Disposable display derivative of an exact imported 3MF annotation. It
    // never replaces the inherited Model annotation or the structural Store.
    mutable std::shared_ptr<GpuPaintLegacyCompactProjection> legacy_compact_projection;
    mutable GLuint                  legacy_compact_root_buffer = 0;
    mutable GLuint                  legacy_compact_root_texture = 0;
    mutable GLuint                  legacy_compact_group_buffer = 0;
    mutable GLuint                  legacy_compact_group_texture = 0;
    mutable GLuint                  legacy_compact_group_tail_buffer = 0;
    mutable GLuint                  legacy_compact_group_tail_texture = 0;
    mutable size_t                  legacy_compact_group_split_bytes = 0;
    mutable size_t                  legacy_compact_uploaded_bytes = 0;
    mutable bool                    legacy_compact_ready = false;
    mutable GLuint                  root_display_buffer = 0;
    mutable GLuint                  root_display_texture = 0;
    mutable uint64_t               root_display_publication_serial = 0;
    mutable uint64_t               root_display_working_revision = 0;
    mutable uint64_t               root_display_logical_hash = 0;
    mutable size_t                 root_display_uploaded_bytes = 0;
    // Exact immutable Mixed display projection, published only after upload.
    mutable GLuint                  compact_mixed_root_buffer = 0;
    mutable GLuint                  compact_mixed_root_texture = 0;
    mutable GLuint                  compact_mixed_group_buffer = 0;
    mutable GLuint                  compact_mixed_group_texture = 0;
    mutable GLuint                  compact_mixed_group_tail_buffer = 0;
    mutable GLuint                  compact_mixed_group_tail_texture = 0;
    mutable uint64_t                compact_mixed_publication_serial = 0;
    mutable uint64_t                compact_mixed_working_revision = 0;
    mutable uint64_t                compact_mixed_logical_hash = 0;
    mutable size_t                  compact_mixed_uploaded_bytes = 0;
    mutable size_t                  compact_mixed_roots_uploaded_bytes = 0;
    mutable size_t                  compact_mixed_group_split_bytes = 0;
    mutable bool                    compact_mixed_ready = false;
    // Canonical Store roots whose visible hierarchy differs from the implicit
    // default. The Store snapshot omits default roots, so this compact list is
    // cumulative across strokes and shrinks again after a canonical erase.
    // It is renderer-derived state only; logical authority remains in Store.
    GLuint                          committed_active_root_buffer = 0;
    GLuint                          committed_active_root_tbo_texture = 0;
    uint32_t                        committed_active_root_count = 0u;
    uint64_t                        committed_active_root_commit_revision = 0u;
    uint64_t                        committed_active_root_logical_hash = 0u;
    size_t                          committed_active_root_bytes = 0u;
    bool                            committed_active_roots_ready = false;
    // Complete ordinary-scene values resolve every explicit root through
    // their verified canonical archive; no redundant root-ID table is staged.
    bool                            scene_archive_only_roots = false;
    GLuint                          facet_neighbor_ssbo = 0;
    GLuint                          facet_state_tbo_buffer = 0;
    GLuint                          facet_state_tbo_texture = 0;
    GLuint                          domain_facet_desc_ssbo = 0;
    GLuint                          domain_facet_desc_tbo_texture = 0;
    GLuint                          domain_page_desc_ssbo = 0;
    GLuint                          domain_cell_desc_ssbo = 0;
    GLuint                          domain_neighbor_ssbo = 0;
    GLuint                          domain_cell_state_tbo_buffer = 0;
    GLuint                          domain_cell_state_tbo_texture = 0;
    size_t                          source_position_bytes = 0;
    size_t                          source_facet_index_bytes = 0;
    size_t                          source_facet_normal_bytes = 0;
    size_t                          facet_neighbor_bytes = 0;
    size_t                          overlay_vertex_bytes = 0;
    size_t                          overlay_index_bytes = 0;
    uint64_t                        cpu_full_sync_count = 0;
    uint64_t                        cpu_dirty_sync_count = 0;
    uint64_t                        cpu_dirty_query_total = 0;
    size_t                          last_cpu_dirty_query_count = 0;
    bool                            last_cpu_sync_was_full = false;
    uint64_t                        full_upload_count = 0;
    uint64_t                        dirty_upload_count = 0;
    uint64_t                        dirty_facet_upload_total = 0;
    size_t                          last_dirty_upload_count = 0;
    size_t                          last_full_upload_facet_count = 0;
    bool                            last_upload_was_full = false;
    mutable GpuPaintRenderPathState last_render_path_state = GpuPaintRenderPathState::Unknown;
    mutable bool                    last_render_used_gpu = false;
    mutable bool                    last_render_used_pending_composite = false;
    // Cold navigation can omit paint. A sealed predecessor + input transition
    // can be complete but still lacks the target's committed draw. Neither may
    // qualify a stroke receipt or acknowledge the current display handoff.
    mutable bool                    last_render_provisional = false;
    // True only while the independent exact Page display worker/upload is
    // progressing. Admission rejection does not request a continuous redraw.
    mutable bool                    last_page_recovery_pending = false;
    mutable GpuPaintPreviewWarningDelay preview_warning_delay;
    mutable const char*             last_page_recovery_status = "not_started";
    mutable bool                    last_render_compact_display = false;
    mutable uint64_t                gpu_render_count = 0;
    mutable uint64_t                deferred_entry_body_draw_count = 0;
    mutable uint64_t                cpu_render_count = 0;
    mutable uint64_t                last_overlay_draw_render_count = 0;
    mutable uint64_t                last_overlay_draw_dirty_upload_count = 0;
    mutable uint64_t                last_overlay_draw_full_upload_count = 0;
    mutable uint64_t                skipped_overlay_render_count = 0;
    uint64_t                        render_chunk_facet_total = 0;
    std::vector<GpuPaintRenderChunk> render_chunks;
    mutable GpuPaintRenderVisibilityStats last_render_visibility_stats;
    mutable std::array<GpuPaintRenderTimerQuery, 4> render_timer_queries;
    mutable std::array<GpuPaintPageDrawTimingFrame, 4> page_draw_timing_frames;
    mutable uint32_t page_draw_timing_next = 0u;
    mutable bool                    render_timer_initialized = false;
    mutable bool                    render_timer_supported = false;
    mutable uint32_t                render_timer_next_query = 0;
    mutable uint64_t                render_timer_sample_count = 0;
    mutable uint64_t                render_timer_unavailable_count = 0;
    mutable uint64_t                last_gpu_draw_time_us = 0;
    mutable uint64_t                last_gpu_draw_time_render_count = 0;
    mutable std::array<GpuPaintRenderCoverageQuery, 4>
                                    render_coverage_queries;
    mutable bool                    render_coverage_initialized = false;
    mutable bool                    render_coverage_supported = false;
    mutable uint32_t                render_coverage_next_query = 0u;
    mutable uint64_t                render_coverage_sample_count = 0u;
    mutable uint64_t                render_coverage_unavailable_count = 0u;
    mutable GpuPaintPendingCompositeProbe pending_composite_probe;
    mutable uint64_t                live_render_trace_count = 0u;
    mutable uint64_t                live_render_last_stroke_id = 0u;
    mutable uint64_t                live_render_last_input_signature = 0u;
    mutable uint64_t                live_render_last_gl_state_hash = 0u;
    mutable uint64_t                live_route_trace_count = 0u;
    // Color+depth snapshot immediately after the committed mesh was rendered.
    // Hover and inherited overlays restore both images. Complete-source live
    // composition restores color, then establishes depth from this frame's
    // source geometry before pending input or sparse COW roots replace color.
    mutable GLuint                  hover_frame_cache_fbo = 0;
    mutable GLuint                  hover_frame_cache_color_renderbuffer = 0;
    // Paired depth is retained for pure cached display and legacy composition.
    // Complete-source material passes test against fresh geometric depth,
    // avoiding equality against depth copied through a cache framebuffer.
    mutable GLuint                  hover_frame_cache_depth_stencil_renderbuffer = 0;
    mutable GLsizei                 hover_frame_cache_width = 0;
    mutable GLsizei                 hover_frame_cache_height = 0;
    mutable GLsizei                 hover_frame_cache_samples = 0;
    mutable uint64_t                hover_frame_cache_signature = 0;
    // A logical Store identity alone does not prove that the captured pixels
    // contain the committed archive. Keep the archive draw evidence beside
    // the framebuffer so an incomplete baseline can never be reused after a
    // residency/segment transition.
    mutable uint64_t                hover_frame_cache_archive_revision = 0;
    mutable uint64_t                hover_frame_cache_archive_root_count = 0;
    mutable uint64_t                hover_frame_cache_archive_roots_drawn = 0;
    mutable bool                    hover_frame_cache_archive_complete = false;
    // Transient height contours/colors must not be captured/restored as paint data.
    mutable std::vector<std::array<float, 4>> pending_input_words;
    mutable uint64_t pending_input_revision = 0, pending_input_uploaded_revision = 0;
    mutable GLuint pending_input_buffer = 0, pending_input_texture = 0;
    // Borrowed from PageGapSession; sorted RGBA32UI facet/Morton interval/target
    // rows are a preview only. The session owns their GL lifetime.
    GLuint gap_preview_texture = 0, gap_preview_buffer = 0;
    uint32_t gap_preview_count = 0;
    bool gap_preview_active = false;
    mutable bool gap_preview_rejected = false;
    uint64_t gap_preview_generation = 0;
    mutable uint64_t gap_preview_draws = 0, gap_preview_last_drawn_generation = 0;
    mutable bool pending_input_upload_failed = false;
    mutable uint64_t pending_input_queue_revision = 0;
    mutable uint64_t pending_input_live_stroke_id = 0, pending_input_live_sample_serial = 0;
    // Append-only admission list in packed pending-record order. The GPU copy
    // uploads only new entries while the same original stroke is dragging.
    mutable std::vector<std::array<uint32_t, 2>> pending_reachable_entries;
    mutable std::vector<uint32_t> pending_reachable_record_indices;
    mutable uint64_t pending_reachable_owner_id = 0;
    mutable size_t pending_reachable_sample_count = 0;
    mutable size_t pending_reachable_uploaded_count = 0;
    mutable size_t pending_reachable_gpu_capacity = 0;
    mutable GLuint pending_reachable_buffer = 0, pending_reachable_texture = 0;
    mutable bool pending_reachable_complete = false;
    // Conservative chunk-map ranges for the packed pending input. Empty
    // complete ranges mean no intersection; incomplete ranges use the full mesh.
    mutable std::vector<GLint> pending_draw_first;
    mutable std::vector<GLsizei> pending_draw_count;
    mutable bool pending_draw_ranges_complete = false;
    mutable std::vector<std::array<Vec3d, 8>> pending_group_local_corners;
    mutable GpuPaintPendingCandidateCache pending_candidate_cache;
    mutable GpuPaintPendingColorCache pending_color_cache;
    mutable const char* pending_candidate_reason = "no_input";
    // Only a complete accepted input history may replace live COW drawing over
    // the separately verified committed Store color/depth baseline.
    mutable bool pending_input_covers_working = false;
    // A full-frame baseline must not restore stale pixels from another mesh
    // being painted in the same scope. Set by the painter before rendering.
    bool                            canonical_frame_cache_scope_isolated = false;
    mutable bool                    height_preview_active = false;
    mutable GLuint                  height_paint_band_buffer = 0u;
    mutable GLuint                  height_paint_band_texture = 0u;
    mutable uint64_t                height_paint_uploaded_stroke = 0u;
    mutable uint64_t                height_paint_uploaded_revision = 0u;
    mutable bool                    hover_frame_cache_valid = false;
    // At most one POD; allocation capacity+32 bytes use the existing hard Host ledger.
    mutable SurfacePaintHostVector<GpuPaintCachedColorCertificate> hover_frame_cache_color_certificate;
    void clear_color_certificate() const noexcept {
        // This previous-frame owner never belongs to a caller's private preparation scope.
        // Only deallocation is isolated; the shared hard ledger still releases its actual charge.
        auto*& active_scope=surface_paint_host_memory_scope();
        auto* previous_scope=active_scope; active_scope=nullptr;
        { SurfacePaintHostVector<GpuPaintCachedColorCertificate>().swap(hover_frame_cache_color_certificate); }
        active_scope=previous_scope;
    }
    bool store_color_certificate(GpuPaintCachedColorCertificate value) const noexcept {
        clear_color_certificate();
        if(surface_paint_host_memory_scope()!=nullptr) return false;
        try {
            hover_frame_cache_color_certificate.resize(1u);
            hover_frame_cache_color_certificate.front()=value;
            return true;
        } catch(const std::bad_alloc&) { return false; }
    }
    const GpuPaintCachedColorCertificate* color_certificate() const noexcept {
        return hover_frame_cache_color_certificate.size()==1u ? hover_frame_cache_color_certificate.data() : nullptr;
    }
    // Selector-only fallback image: never proof that committed Store paint is present.
    mutable bool                    hover_frame_cache_legacy_baseline = false;
    // Same color/depth allocation, but never a committed baseline. Contains
    // only the source default body and accepted analytic previews.
    mutable bool                    hover_frame_cache_transient_body = false;
    mutable bool                    hover_frame_cache_height_composite = false;
    // True only when source geometry owns depth and material passes read it.
    // A legacy/biased cache must never feed the complete-surface EQUAL path.
    mutable bool                    hover_frame_cache_source_surface_depth = false;
    // The inherited committed color stays a legacy cache, while a verified
    // full-source depth-only pass may replace just its depth attachment.
    mutable bool                    hover_frame_cache_inherited_source_depth = false;
    mutable GpuPaintCommittedFrameAdoptionReceipt
                                    hover_frame_cache_adoption_receipt;
    mutable GpuPaintPageFrameSnapshot page_frame_snapshot;
    // Opaque, sealed display-only operation. Owns no archive or GL allocation.
    mutable std::shared_ptr<GpuPaintHeightCompactRecipe> height_compact_recipe;
    mutable uint64_t page_frame_fallback_stroke = 0u;
    mutable uint32_t page_frame_fallback_reason = 0u;
    bool committed_frame_cache_is_input_independent() const {
        // Depth provenance selects the later overlay/depth-test mode; it does
        // not make committed color/depth depend on transient brush input.
        // Requiring source-owned depth here discarded otherwise exact
        // committed baselines on every drag sample and forced a full recapture.
        return hover_frame_cache_valid && !page_frame_snapshot.valid &&
            !hover_frame_cache_legacy_baseline && !hover_frame_cache_transient_body &&
            !hover_frame_cache_height_composite;
    }
    mutable uint64_t                hover_frame_cache_capture_count = 0;
    mutable uint64_t                hover_frame_cache_hit_count = 0;
    mutable uint64_t                hover_frame_cache_miss_count = 0;
    mutable uint64_t                paged_full_draw_identity = 0;
    std::vector<uint32_t>           uploaded_facet_states;
    std::vector<uint32_t>           uploaded_domain_cell_states;
    // True only when the CPU owner supplied a complete categorical state for
    // every explicit domain cell. Renderer upload fallbacks may populate the
    // vector from source-facet summaries, so vector size alone is not proof
    // that a mixed TriangleSelector subtree can be reconstructed exactly.
    bool                            uploaded_domain_cell_states_exact = false;
    uint64_t                        uploaded_domain_cell_states_exact_mesh_revision = 0u;
    uint64_t                        uploaded_domain_cell_states_exact_domain_revision = 0u;
    uint64_t                        uploaded_domain_cell_states_exact_commit_revision = 0u;
    std::vector<GpuPaintDomainFacetDesc> domain_facet_descs;
    std::vector<GpuPaintDomainPageDesc>  domain_page_descs;
    std::vector<GpuPaintDomainCellDesc>  domain_cell_descs;
    std::vector<GpuPaintDomainNeighbor>  domain_neighbors;
};

// Index-stable container mapping model-part mesh indices to persistent resources.
// Resizing or clearing invalidates pointers returned by mesh().
class GpuPaintPhase0Resources {
public:
    void clear();
    void resize(size_t mesh_count);
    size_t mesh_count() const { return m_meshes.size(); }

    GpuPaintMeshResources*       mesh(int mesh_idx);
    const GpuPaintMeshResources* mesh(int mesh_idx) const;

private:
    std::vector<GpuPaintMeshResources> m_meshes;
};

// CPU-side upload mirror of TriangleSelector state. The host updates it only after
// an authoritative selector/GPU commit transition. It owns cached values and a
// monotonic commit revision, but never supersedes the selector as persisted truth.
class CpuFacetStateMirror {
public:
    struct MeshState {
        std::vector<uint32_t> source_facet_states;
        std::vector<uint32_t> domain_cell_states;
        // Monotonic revision of the authoritative CPU commit state. GPU strokes
        // snapshot this value to detect future stale-commit hazards.
        uint64_t              commit_revision = 0;
        bool                  selector_state_deferred = false; // No source/domain mirror; exact hierarchy only.
        bool                  domain_cell_states_authoritative = false;
        bool                  has_mixed_state = false;
        std::vector<int>      mixed_facets;
    };

    void clear();
    void resize(size_t mesh_count);
    size_t mesh_count() const { return m_meshes.size(); }

    MeshState*       mesh(int mesh_idx);
    const MeshState* mesh(int mesh_idx) const;

private:
    std::vector<MeshState> m_meshes;
};

// Values owned by the paint gizmo's current camera/guide state. An optional
// indexed body program receives them explicitly: GL uniforms belong to one
// program and cannot be inherited from gpu_paint_gouraud.
struct GpuPaintIndexedBodyGuides {
    std::array<float, 2> z_range {};
    bool slope_active = false;
    float slope_normal_z = 0.0f;
    Matrix3f slope_world_normal_matrix = Matrix3f::Identity();
    bool height_hover_active = false;
    std::array<float, 2> height_hover_z {};
};

// Sealed by complete compilation, not by a framebuffer capture. Physical root
// counts describe the compiled representation and may differ after a same-value
// handoff; identity and full source coverage remain invariant.
struct GpuPaintCompactDisplayCoverageProof {
    GpuPaintPageSemanticIdentityV2 identity;
    uint32_t source_roots = 0u, explicit_roots = 0u;
    uint32_t uniform_roots = 0u, mixed_roots = 0u;
    // Distinct uploaded groups; several Mixed roots may share one exact group.
    uint64_t groups = 0u;
    bool verified = false;

    bool valid() const noexcept
    {
        return verified && identity.valid() && identity.default_state == 0u &&
            source_roots != 0u && identity.root_count == source_roots && explicit_roots <= source_roots &&
            uint64_t(uniform_roots) + mixed_roots == explicit_roots &&
            (mixed_roots == 0u ? groups == 0u : groups != 0u);
    }

    bool covers_draw(const GpuPaintPageSemanticIdentityV2& target_identity,
        uint32_t target_source_roots, uint64_t drawn_mixed_roots,
        uint64_t label_bytes, uint64_t mixed_root_bytes, uint64_t group_bytes) const noexcept
    {
        return valid() && identity == target_identity &&
            source_roots == target_source_roots && drawn_mixed_roots == mixed_roots &&
            label_bytes == source_roots && mixed_root_bytes == uint64_t(mixed_roots) * 8u &&
            groups <= UINT64_MAX / 16u && group_bytes == groups * 16u;
    }
};

// CPU-only candidate built from a validated, immutable committed archive.
// The render thread reads the payload only after ready becomes true; the GL
// texture created from it remains a separate disposable mesh resource.
struct GpuPaintRootDisplayProjection {
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    GpuPaintCompactDisplayCoverageProof coverage;
    // Small encoded display only; inactive history releases this CPU owner.
    std::shared_ptr<const GpuPaintCompactDisplayReuse> compact_reuse;
    std::shared_ptr<const GpuPaintCompactDisplayReuse> compact_reuse_baseline;
    uint64_t compact_reused_roots = 0u, compact_reused_physical_groups = 0u;
    uint64_t publication_serial = 0;
    uint64_t working_revision = 0;
    uint64_t logical_hash = 0;
    uint64_t build_started_us = 0;
    uint64_t build_elapsed_us = 0;
    uint64_t reader_materialized_pages = 0u, reader_cached_pages = 0u;
    uint64_t reader_encoded_blocks = 0u, reader_encode_us = 0u;
    uint64_t reader_canonical_compact_roots = 0u, reader_canonical_compact_groups = 0u;
    uint64_t reader_canonical_compact_failed_roots = 0u;
    uint64_t reader_cache_budget_bytes = 0u;
    uint64_t reader_cold_blocks = 0u, reader_cold_read_us = 0u;
    uint64_t reader_cold_read_bytes = 0u, reader_cold_cached_pages = 0u;
    uint64_t reader_cache_misses = 0u, reader_cache_evictions = 0u;
    uint64_t reader_cache_peak_bytes = 0u, reader_failed_blocks = 0u;
    std::atomic<bool> ready {false};
    std::atomic<bool> failed {false};
    std::atomic<bool> cancelled {false};
    SurfacePaintHostVector<uint8_t> labels;
    // Each RG32UI entry is (source facet, root token). A token's high bit
    // selects a four-child group; otherwise it is a printable material state.
    SurfacePaintHostVector<std::array<uint32_t, 2>> compact_mixed_roots;
    SurfacePaintHostVector<uint32_t> compact_group_words;
    bool compact_requested = false;
    uint64_t compact_stage_budget_bytes = 0;
    uint64_t compact_admission_budget_bytes = 0;
    uint64_t compact_admission_peak_bytes = 0;
    uint64_t compact_admission_owner_bytes = 0;
    uint64_t compact_admission_last_retry_us = 0;
    uint64_t compact_build_host_limit_bytes = 0;
    uint64_t compact_build_gpu_limit_bytes = 0;
    uint64_t compact_build_host_peak_bytes = 0;
    uint64_t compact_build_planned_groups = 0;
    uint64_t compact_build_planned_mixed_roots = 0;
    uint64_t compact_build_planned_host_peak_bytes = 0;
    uint64_t compact_build_actual_groups = 0;
    uint64_t compact_build_actual_mixed_roots = 0;
    uint64_t compact_dedup_physical_groups = 0, compact_dedup_reused_groups = 0;
    uint64_t compact_dedup_processed_roots = 0, compact_dedup_skipped_roots = 0;
    uint64_t compact_dedup_scratch_bytes = 0;
    bool compact_dedup_repacked = false;
    const char* compact_build_count_source = "none";
    const char* compact_build_failure_reason = "none";
    bool compact_build_complete = false;
    bool compact_build_failed = false;
    bool compact_build_memory_limited = false;
    // Archive root-list intervals, preserving the indices required by the
    // existing Page cache and cow_override_index shader contract.
    std::vector<std::array<uint32_t, 2>> mixed_ranges;
    bool mixed_ranges_complete = true;
    uint32_t uniform_roots = 0;
    uint32_t mixed_roots = 0;
    uint32_t max_material = 0;
};

// Owned on the GL thread before dispatch; a worker never borrows Model data.
// The display parser needs only the exact mapping and bitstream. used_states
// remains Model metadata and is never used as a rendering approximation.
struct GpuPaintLegacyCompactAnnotation {
    SurfacePaintHostVector<TriangleSelector::TriangleBitStreamMapping> triangles_to_split;
    SurfacePaintHostVector<bool> bitstream;
};

// One process-wide bounded worker constructs a private exact derivative. Every
// allocation remains charged until its actual last owner releases it, including
// a cancelled worker. ready/failed publish only after the CPU quota closes.
struct GpuPaintLegacyCompactProjection {
    // Existing inherited-baseline callers retain their immutable identity;
    // cold-scene callers bind Model timestamp + mesh ownership outside this type.
    std::shared_ptr<const TriangleSelector::TriangleSplittingData> annotation;
    std::shared_ptr<const GpuPaintLegacyCompactAnnotation> snapshot;
    uint64_t cpu_limit_bytes = 0u, snapshot_host_bytes = 0u;
    uint64_t cpu_peak_bytes = 0u, gpu_limit_bytes = 0u;
    uint64_t planned_groups = 0u, planned_gpu_bytes = 0u;
    const char* failure_reason = "none";
    uint32_t source_facets = 0;
    uint64_t started_us = 0;
    uint64_t build_us = 0;
    uint64_t draw_count = 0;
    std::atomic<bool> ready {false};
    std::atomic<bool> failed {false};
    std::atomic<bool> cancelled {false};
    SurfacePaintHostVector<uint32_t> root_tokens;
    SurfacePaintHostVector<uint32_t> group_words;
    uint32_t max_material = 0;
};

// GL-owner cleanup, shared with the main mesh teardown.
void gpu_paint_release_legacy_compact_projection(
    const GpuPaintMeshResources& src);

enum class GpuPaintSceneCompactStatus : uint8_t {
    Pending,
    Ready,
    Unsupported
};

// Every draw of the optional diagnostic shader needs valid SSBO backing,
// including read-only visible draws. This scope binds the mesh's fixed small
// buffer without clearing an in-flight record, then restores the caller's
// binding point/range and generic binding. A shader without the block is a no-op.
class GpuPaintLookupDetailDrawBinding {
public:
    GpuPaintLookupDetailDrawBinding(const GpuPaintMeshResources& src, GLuint program);
    ~GpuPaintLookupDetailDrawBinding();
    GpuPaintLookupDetailDrawBinding(const GpuPaintLookupDetailDrawBinding&) = delete;
    GpuPaintLookupDetailDrawBinding& operator=(const GpuPaintLookupDetailDrawBinding&) = delete;
    bool ready() const noexcept { return m_ready; }
private:
    bool m_ready = true, m_bound = false;
    GLint m_generic = 0, m_buffer = 0;
    GLint64 m_start = 0, m_size = 0;
};

struct GpuPaintSceneThumbnailOptions;

// Geometry may belong to the live painter. The projection owns only this
// save's compact colors and draw diagnostics, never borrowed GL names.
struct GpuPaintCompactThumbnail {
    const GpuPaintMeshResources& geometry;
    size_t base_extruder;
    const GpuPaintSceneThumbnailOptions& options;
    bool preserve_colors;
};

// Creates, updates, and draws persistent overlay resources. Every public method
// except readiness queries requires a current GL context; the object itself does
// not own a mesh or committed-state lifetime.
class GpuPaintRenderer {
public:
    // Draws an exact imported legacy baseline from its immutable annotation
    // using one source-mesh pass. Returns false until the derivative is fully
    // uploaded, so the caller can preserve the existing exact CPU fallback.
    bool render_legacy_compact_baseline(
        const GpuPaintMeshResources& src,
        const std::shared_ptr<const TriangleSelector::TriangleSplittingData>& annotation,
        const std::vector<ColorRGBA>& palette,
        const Transform3d& model, const Transform3d& view,
        const Transform3d& projection,
        const std::array<float, 4>& clipping,
        const GpuPaintIndexedBodyGuides& guides,
        bool show_wireframe) const;
    // GL-owner-only cold legacy capture/preflight. The caller invalidates the
    // resources when annotation id/timestamp, immutable mesh owner or context
    // changes. The first call copies the borrowed value into a ledger-backed
    // immutable snapshot before starting a worker; no Model borrow escapes it.
    // Unsupported is terminal for this candidate and keeps exact legacy fallback.
    GpuPaintSceneCompactStatus prepare_legacy_compact_baseline(
        const GpuPaintMeshResources& src,
        const TriangleSelector::TriangleSplittingData& annotation) const;
    // Ready alone is not a frame receipt: only this successful exact draw may
    // replace the old scene image. Palette/transform changes need no reparse.
    bool render_prepared_legacy_compact_baseline(
        const GpuPaintMeshResources& src,
        const std::vector<ColorRGBA>& palette,
        const Transform3d& model, const Transform3d& view,
        const Transform3d& projection,
        const std::array<float, 4>& clipping,
        const GpuPaintIndexedBodyGuides& guides,
        bool show_wireframe, const GpuPaintCompactThumbnail* thumbnail = nullptr) const;
    // Cold scene display and in-painter thumbnails share the same guarded
    // source-mesh draw. A thumbnail cannot acknowledge a Scene frame.
    bool render_legacy_compact_view(
        const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
        const Transform3d& world, const Transform3d& view, const Transform3d& projection,
        const std::array<float, 2>& z_range, const std::array<double, 4>& clipping,
        bool mirrored, const GpuPaintCompactThumbnail* thumbnail = nullptr) const;
    // Original mesh only, while the entry dialog waits for exact residency.
    // Always provisional: cannot satisfy any frame, paint or history barrier.
    bool render_source_body_while_preparing(const GpuPaintMeshResources& src,
        const std::vector<ColorRGBA>& palette, const Transform3d& model,
        const Transform3d& view, const Transform3d& projection,
        const std::array<float, 4>& clipping, const GpuPaintIndexedBodyGuides& guides) const;
    // Display-only recovery from the current immutable Page authority. It
    // never reads the faulted GPU page directory or the stale CPU selector.
    // While the exact compact derivative is pending, a plain source body is
    // explicitly provisional; only a complete derivative qualifies as exact.
    // The caller must not publish a render barrier for a provisional result.
    bool render_page_recovery(
        const GpuPaintMeshResources& src,
        const std::vector<ColorRGBA>& palette,
        const Transform3d& model, const Transform3d& view,
        const Transform3d& projection,
        const std::array<float, 4>& clipping, bool show_wireframe,
        const GpuPaintIndexedBodyGuides* guides = nullptr,
        const GpuPaintHeightRangePreview* height_preview = nullptr,
        bool require_exact = false, bool committed_height_recipe = false) const;

    // Builds the P3 Shadow pool only for a legacy resource layout. Page layouts
    // keep this owner non-resident and use their independent working admission.
    void initialize_sparse_domain_contract(
        GpuPaintMeshResources& dst,
        size_t                 child_block_capacity = kGpuPaintSparseDefaultChildBlockCapacity);

    // Replaces dst with resources derived from mesh and chunk_tree. On failure dst
    // remains non-ready and the host must use the legacy render path. mesh and
    // chunk_tree are borrowed only for the duration of this call.
    void init_mesh_resources(
        GpuPaintMeshResources& dst,
        int                    mesh_idx,
        const TriangleMesh&    mesh,
        uint64_t               mesh_revision,
        const Slic3r::MeshChunkTree* chunk_tree = nullptr);

    // Initializes a disposable inherited-overlay cache outside the gizmo.
    // It creates no dense facet-state mirror, micro-cell domain, neighbour
    // table, source-mesh TBO, or sparse stroke allocator. The ordinary scene
    // supplies the legacy baseline; this cache draws explicit committed roots.
    // Complete committed values use the indexed method below instead.
    void init_committed_scene_overlay_resources(
        GpuPaintMeshResources& dst,
        int                    mesh_idx,
        size_t                 source_facet_count,
        uint64_t               mesh_revision,
        uint64_t               domain_revision);

    // Complete committed Stores use only indexed source positions, facet IDs
    // and normals. The scene owns neither stroke-domain data nor a full
    // deindexed paint mesh.
    void init_committed_scene_indexed_resources(
        GpuPaintMeshResources& dst,
        int                    mesh_idx,
        const TriangleMesh&    mesh,
        uint64_t               mesh_revision,
        uint64_t               domain_revision);

    // Non-blocking exact scene preflight. While the compact Mixed-root tree
    // builds or uploads, the caller may draw the plain source model. Ready
    // guarantees the indexed + compact path can replace the legacy geometry
    // without streaming the full Page archive on every camera frame.
    // Scene and paint commit both accept a fully verified Page-native owner.
    // paint_commit controls staging/upload scheduling only. Pending retains
    // sealed input and the display barrier; it does not permit a partial draw.
    GpuPaintSceneCompactStatus prepare_committed_scene_compact_display(
        const GpuPaintMeshResources& src,
        const std::vector<ColorRGBA>& palette, bool paint_commit = false,
        const char** failure_reason = nullptr) const;

    // Replaces disposable scene geometry from a canonical snapshot. Inherited
    // overlays submit explicit roots; complete values submit all source roots
    // so old annotation colors are also replaced at implicit/default roots.
    // Never expands hierarchy leaves. Failure leaves old geometry intact and
    // changes neither hierarchy residency nor authority.
    bool upload_committed_scene_overlay_geometry(
        GpuPaintMeshResources&            dst,
        const TriangleMesh&               mesh,
        const SurfacePaintHierarchySnapshot& snapshot) const noexcept;

    // Deletes all GL objects owned by dst. Must run on the owning GL context and
    // must be called before destroying/replacing a live resource record.
    void release_mesh_resources(GpuPaintMeshResources& dst);
    // GL owner thread only. Mandatory consumers may retire speculative
    // history derivatives while keeping the current display and frame proof.
    void discard_compact_display_history_cache(const GpuPaintMeshResources& src) const;
    // Same-value cold migration changes only immutable backing. Rebind complete
    // derivatives after commit; a future draw still proves its current view.
    bool has_exact_ready_compact_display(const GpuPaintMeshResources& src,
        const GpuPaintCanonicalPageBaseline& value) const noexcept;
    void rebind_cold_history_compact_display(GpuPaintMeshResources& src) const noexcept;

    // Replaces the complete GPU-visible state from committed CPU vectors. Optional
    // domain states must match the resource domain; otherwise the implementation
    // derives/falls back to facet-compatible data.
    void upload_full_facet_states(
        GpuPaintMeshResources&       dst,
        const std::vector<uint32_t>& facet_states,
        const std::vector<uint32_t>* domain_cell_states = nullptr);

    // Uploads only listed source facets plus corresponding domain state. Invalid
    // IDs are ignored; structural size/revision mismatch escalates to a full upload
    // requirement rather than partially accepting incompatible data.
    void upload_dirty_facet_states(
        GpuPaintMeshResources&       dst,
        const std::vector<int>&      dirty_facet_ids,
        const std::vector<uint32_t>& facet_states,
        const std::vector<uint32_t>* domain_cell_states = nullptr);

    // Pure readiness check over resource metadata and GL names; performs no upload
    // and does not make fallback decisions for the host.
    bool is_render_path_ready(const GpuPaintMeshResources& src) const;

    // SparsePreview is a display-only stage. With P4H disabled it retains the
    // explicit-domain contract below. At HierarchyAuthority it accepts
    // only a host-verified persistent candidate (preferred) or committed image;
    // it never consumes diagnostic Shadow pages or a STAGING publication. The
    // hierarchy branch may perform a zero-timeout fence poll and verified
    // residency promotion on the GUI GL thread; it never waits, uploads, or
    // changes Store authority. Failure selects one whole-mesh Legacy fallback.
    bool is_sparse_preview_path_ready(
        const GpuPaintMeshResources& src,
        GLuint                       domain_cell_state_texture_override = 0) const;

    // Draws one overlay from src. The optional texture is a borrowed, complete
    // legacy stroke-preview label texture. The optional hierarchy view is a
    // borrowed, already-verified W2 working image valid only for this call.
    // Pending work is represented by nullptr and keeps the last committed GPU
    // hierarchy visible. A non-null tuple that becomes invalid before binding
    // rejects the complete mesh instead of partially drawing it.
    // It returns false without drawing when its selected source is not complete, so
    // the caller can render the entire mesh through the Legacy selector path.
    bool render_mesh(
        const GpuPaintMeshResources&  src,
        const std::vector<ColorRGBA>& palette,
        const Transform3d&            trafo_matrix,
        const Transform3d&            view_matrix,
        const Transform3d&            projection_matrix,
        const std::array<float, 4>&   clipping_plane,
        bool                          show_wireframe,
        RenderBackend                 render_backend,
        bool                          sparse_preview_display_aa_enabled,
        bool                          cursor_hover_motion_preview = false,
        GLuint                        domain_cell_state_texture_override = 0,
        const GpuPaintPersistentHierarchyGlView*
                                      hierarchy_working_view_override = nullptr,
        // A retained final W2 view is physically layered COW but logically an
        // immutable committed source. Keep this role explicit so render_mesh
        // never mistakes pointer presence for an active mutable stroke.
        bool                          hierarchy_override_is_committed_handoff = false,
        // Non-zero only while this mesh owns the active pointer stroke. It
        // enables per-frame diagnostics and correlates renderer observations
        // with the stroke pipeline without changing paint authority.
        uint64_t                      diagnostic_stroke_id = 0u,
        // True only for an Inherited-default structural Store. In this mode
        // the framebuffer already contains the exact legacy selector baseline
        // and hierarchy fragments equal to Inherited are transparent.
        bool                          exact_legacy_baseline_overlay = false,
        const GpuPaintHeightRangePreview* height_paint_preview = nullptr,
        // Caller compared this exact handoff and the paged owner against the
        // same live Store revision and complete structural identity.
        bool                          hierarchy_handoff_matches_paged_store = false,
        // Internal cold-baseline capture excludes every pending input record.
        bool                          committed_baseline_only = false,
        const GpuPaintCommittedFrameBaseline* committed_frame_baseline = nullptr,
        // Pointer input is immutable and Page-native continuation work stays
        // private until terminal publication. Reuse an exact height composite
        // instead of streaming the same committed archive for progress frames.
        bool                          sealed_height_drain = false,
        const GpuPaintIndexedBodyGuides* indexed_body_guides = nullptr,
        // Only the idle painter may show an incomplete navigation image.
        // Drag paint/erase, snapshots, and ordinary-scene consumers stay exact.
        bool                          allow_cold_navigation_preview = false,
        // Read-only, owner-free actual caller identity; null callers cannot mint image certificates.
        const GpuPaintRenderBinding*   observation_binding = nullptr,
        GpuPaintRenderObservation*     observation = nullptr,
        uint32_t                      background_signature = 0u) const;

    // Render the verified immutable Page baseline plus frozen analytic height
    // input once, or restore its image. A null preview may redraw a sealed
    // current-value compact recipe using the current camera before capturing it.
    bool render_page_height_snapshot(
        const GpuPaintMeshResources& src, const std::vector<ColorRGBA>& palette,
        const Transform3d& model, const Transform3d& view, const Transform3d& projection,
        const std::array<float, 4>& clipping, bool show_wireframe, uint32_t background_signature,
        const GpuPaintCanonicalPageBaseline& baseline,
        const GpuPaintHeightRangePreview* frozen_preview,
        const GpuPaintIndexedBodyGuides* guides = nullptr) const;
    bool adopt_page_height_snapshot(GpuPaintMeshResources& src,
        const GpuPaintHeightRangePreview& preview,
        const GpuPaintCanonicalPageBaseline& predecessor,
        const GpuPaintCanonicalPageBaseline& published,
        uint64_t working_serial) const;
    // Move already allocated preview color into the existing color/depth cache.
    // A successful publication authorizes temporary display, not exact frame reuse.
    bool retain_page_commit_display(GpuPaintMeshResources& src,
        const GpuPaintCanonicalPageBaseline& predecessor,
        const GpuPaintCanonicalPageBaseline& published, uint64_t stroke_id) const;
    void release_page_height_snapshot(GpuPaintMeshResources& src) const;
    uint64_t committed_page_height_geometry_stroke(
        const GpuPaintMeshResources& src) const noexcept;

    // O(1) / GL-metadata-only probe used before drawing an exact legacy
    // bootstrap baseline. A hit proves that the cached framebuffer already
    // contains both that baseline and the matching committed hierarchy overlay,
    // so a live stroke may restore it and submit only sparse COW roots. The
    // method never uploads, waits, or changes Store authority.
    bool can_reuse_exact_legacy_composed_frame(
        const GpuPaintMeshResources&  src,
        const std::vector<ColorRGBA>& palette,
        const Transform3d&            trafo_matrix,
        const Transform3d&            view_matrix,
        const Transform3d&            projection_matrix,
        const std::array<float, 4>&   clipping_plane,
        bool                          show_wireframe,
        RenderBackend                 render_backend,
        bool                          sparse_preview_display_aa_enabled,
        bool                          height_range_preview_active,
        const GpuPaintCommittedFrameBaseline* committed_frame_baseline,
        uint32_t background_signature = 0u) const;

    // Called immediately after TriangleSelector rendered a complete stable
    // mesh. This seeds the same framebuffer cache used by the first live GPU
    // hierarchy stroke, before a committed GPU hierarchy exists.
    void capture_stable_frame_after_legacy_mesh(
        const GpuPaintMeshResources&  src,
        const std::vector<ColorRGBA>& palette,
        const Transform3d&            trafo_matrix,
        const Transform3d&            view_matrix,
        const Transform3d&            projection_matrix,
        const std::array<float, 4>&   clipping_plane,
        bool                          show_wireframe,
        RenderBackend                 render_backend,
        bool                          sparse_preview_display_aa_enabled,
        uint32_t                      background_signature = 0u) const;
private:
    bool render_indexed_source_body(const GpuPaintMeshResources& src,
        const std::vector<ColorRGBA>& palette, const Transform3d& model,
        const Transform3d& view, const Transform3d& projection,
        const std::array<float, 4>& clipping, const GpuPaintIndexedBodyGuides& guides,
        bool height_guide_only) const;
};

// Polls derived residency without waiting; never returns an unverified image.
GpuPaintPersistentHierarchyGlView gpu_paint_mesh_hierarchy_view(
    const GpuPaintMeshResources& src);
// Invalidates every derived renderer owner after authority/source changes.
void gpu_paint_invalidate_mesh_hierarchy(GpuPaintMeshResources& dst) noexcept;

// Publishes the canonical snapshot's cumulative non-default source-root list
// into the Phase-0 renderer owner. The operation is O(explicit nodes), never
// scans source_facet_count, and fails closed by disabling sparse-root drawing.
// It changes no Store or hierarchy authority.
bool gpu_paint_upload_committed_active_roots(
    GpuPaintMeshResources&               dst,
    const SurfacePaintHierarchySnapshot& snapshot,
    uint64_t                             committed_revision,
    uint64_t                             logical_hash) noexcept;

void gpu_paint_invalidate_committed_active_roots(
    GpuPaintMeshResources& dst) noexcept;

// Arms O(1) framebuffer adoption for a completed height stroke. The caller
// has already compared the retained final working view with the published
// Store. This function only records a display receipt; it never changes Store,
// history, hierarchy residency, or undo/redo state.
bool gpu_paint_arm_committed_frame_cache_adoption(
    GpuPaintMeshResources&                        dst,
    const GpuPaintHeightRangePreview&             preview,
    uint64_t                                      base_commit_revision,
    const SurfacePaintRevision&                   target_revision,
    const SurfacePaintSparseStructuralIdentity&   target_identity,
    SurfacePaintState                             target_default_state,
    bool                                          final_working_matches_store) noexcept;

} // namespace Slic3r::GUI

#endif // slic3r_GUI_MeshResources_hpp_
