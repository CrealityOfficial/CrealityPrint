#include "../Compute/ComputeBackend.hpp"
#include "SceneOverlayRenderer.hpp"
#include "../Integration/PainterProjectSave.hpp"
#include "SceneThumbnailPolicy.hpp"
#include "PagedStoreResidency.hpp"
#include "PageDisplayLeaseState.hpp"
#include "SceneAnnotationVerificationPolicy.hpp"
#include "CompactSceneHandoffPolicy.hpp"

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "MeshResources.hpp"
#include "../Policy/Acceleration.hpp"
#include "../Policy/CpuModeAdmission.hpp"
#include "../Policy/MemoryBudget.hpp"
#include <boost/log/trivial.hpp>
#include "../Working/StrokePipeline.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/Utils/TestHelper.hpp"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {
namespace {

constexpr size_t kSceneOverlayMaximumCachedVolumes = 32u;

enum class SceneOverlayAuthoritySource : uint8_t {
    None = 0,
    ProjectRegistry,
    PageHandoff
};

struct ScenePageDisplayProof {
    uint64_t project = 0u, object = 0u, volume = 0u, mesh_hash = 0u;
    GpuPaintPageDisplayLeaseState lease;
    // Written only after this value was fully drawn in this canvas frame.
    uint64_t complete_scene_frame_serial = 0u;
    std::weak_ptr<const TriangleMesh> geometry;
    GLCanvas3D* canvas = nullptr;
    const wxGLContext* context = nullptr;
};

// Model snapshots may change the annotation timestamp on leaving a gizmo
// without changing its serialized paint. Verify the live value off the GUI
// thread before letting a published Store replace ordinary scene geometry.
struct SceneAnnotationVerification : GpuPaintSceneAnnotationVerification {
    using GpuPaintSceneAnnotationVerification::GpuPaintSceneAnnotationVerification;
    // Owner-thread diagnostics; the worker only calls complete().
    bool result_reported = false;
};

const char* scene_overlay_authority_source_name(
    SceneOverlayAuthoritySource source)
{
    switch (source) {
    case SceneOverlayAuthoritySource::ProjectRegistry:
        return "project_registry";
    case SceneOverlayAuthoritySource::PageHandoff:
        return "page_handoff";
    case SceneOverlayAuthoritySource::None:
        break;
    }
    return "none";
}

struct SceneOverlayEntry
{
    GpuPaintAuthorityModelVolumeKey key;
    size_t source_geometry_id = 0u;
    SurfacePaintRevision staged_revision;
    SurfacePaintSparseStructuralIdentity staged_identity;
    SceneOverlayAuthoritySource staged_source =
        SceneOverlayAuthoritySource::None;
    bool staged = false;
    bool scene_hierarchy_owned = false;
    uint64_t explicit_root_hash = 0u;
    size_t explicit_root_count = 0u;
    uint64_t last_rendered_commit_revision =
        std::numeric_limits<uint64_t>::max();
    bool last_rendered_publication_pending = true;
    uint64_t last_failure_signature = 0u;
    uint64_t compact_fallback_revision = std::numeric_limits<uint64_t>::max();
    const char* compact_fallback_reason = nullptr;
    uint32_t residency_retry_count = 0u;
    uint64_t last_used_serial = 0u;
    uint64_t last_scene_frame_serial = 0u;
    std::shared_ptr<ScenePageDisplayProof> page_display_proof;
    GpuPaintSceneAnnotationVerificationKey cold_legacy_key;
    bool cold_legacy_active = false, cold_legacy_failed = false;
    // Transient palette eligibility, bound to cold_legacy_key + context. Keep
    // only this small memo after retiring an unsupported exact derivative.
    uint32_t cold_legacy_required_palette_entries = 0u;
    GpuPaintMeshResources resources;
    std::weak_ptr<const TriangleMesh> geometry;
    const wxGLContext* context = nullptr;
};

struct SceneCompactProof {
    uint64_t project = 0u, object = 0u, volume = 0u, mesh_hash = 0u, annotation_token = 0u;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    GpuPaintPageSemanticIdentityV2 page_identity;
    uint32_t roots = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    std::weak_ptr<const TriangleMesh> geometry;
    GLCanvas3D* canvas = nullptr;
    const wxGLContext* context = nullptr;
};

struct SceneCompactHandoff {
    SceneCompactProof proof;
    std::shared_ptr<ScenePageDisplayProof> page_display_proof;
    bool entering = false;
    bool retiring = false;
    bool retained_page_reported = false;
    uint64_t bytes = 0u;
    GpuPaintCompactDisplayTransfer transfer;
};

static_assert(std::is_nothrow_move_constructible<SceneCompactHandoff>::value &&
    std::is_nothrow_move_assignable<SceneCompactHandoff>::value,
    "Prepared scene handoff replacement must not fail after source ownership moves");

struct SceneOverlayState
{
    GpuPaintAccelerationGate acceleration;
    const GLCanvas3D* capability_canvas = nullptr;
    uint64_t project_identity = kGpuPaintAuthorityInvalidProjectIdentity;
    uint64_t use_serial = 0u;
    bool cpu_display_warning_reported = false;
    GpuPaintRenderer renderer;
    GpuPaintStrokePipeline pipeline;
    std::map<uint64_t, SceneOverlayEntry> entries;
    // Verification is small project state, not an evictable GPU display. With
    // more than 32 visible volumes, the display LRU must not restart workers
    // before the next frame can consume their results.
    std::map<uint64_t, std::shared_ptr<SceneAnnotationVerification>> annotation_verifications;
    std::map<uint64_t, SceneCompactProof> publication_proofs;
    std::map<uint64_t, SceneCompactHandoff> handoffs;
};

// Deliberately process-owned without static destruction. GL names must be
// released while a context is current (project transition/LRU eviction), not
// from a C++ static destructor after the application GL context has vanished.
SceneOverlayState*& scene_overlay_state_storage()
{
    static SceneOverlayState* state = nullptr;
    return state;
}

SceneOverlayState& scene_overlay_state()
{
    auto& state = scene_overlay_state_storage();
    if (!state) state = new SceneOverlayState();
    return *state;
}

bool compact_transfer_has_owner(const GpuPaintCompactDisplayTransfer& transfer) noexcept
{
    const auto& entry = transfer.display;
    return transfer.page_residency != nullptr ||
        transfer.source_position_buffer != 0u ||
        transfer.source_position_texture != 0u ||
        transfer.source_facet_index_buffer != 0u ||
        transfer.source_facet_index_texture != 0u ||
        transfer.source_facet_normal_buffer != 0u ||
        transfer.source_facet_normal_texture != 0u ||
        entry.projection != nullptr || entry.root_display_buffer != 0u ||
        entry.root_display_texture != 0u || entry.mixed_root_buffer != 0u ||
        entry.mixed_root_texture != 0u || entry.mixed_group_buffer != 0u ||
        entry.mixed_group_texture != 0u || entry.mixed_tail_buffer != 0u ||
        entry.mixed_tail_texture != 0u;
}

bool retire_compact_handoff(SceneCompactHandoff& handoff, GLCanvas3D* current_canvas)
{
    const bool already_retiring = handoff.retiring;
    handoff.retiring = true;
    // Never dereference a remembered canvas: its context can outlive it. A
    // failed SetCurrent leaves real allocations alive, so retain their sole
    // owner and tracker charge until a live canvas can use that same context.
    handoff.proof.canvas = nullptr;
    if (!compact_transfer_has_owner(handoff.transfer)) return true;
    if (!current_canvas || current_canvas->gpu_paint_gl_context_identity() != handoff.proof.context ||
        !current_canvas->make_current_for_postinit()) {
        if (!already_retiring) PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_compact_transfer result=retirement_deferred"
                << " reason=context_unavailable volume_id=" << handoff.proof.volume
                << " bytes=" << handoff.bytes << " owner_retained=1 tracker_retirement_bytes=0";
        });
        return false;
    }
    gpu_paint_release_compact_display_transfer(handoff.transfer);
    if (already_retiring) PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_compact_transfer result=retired_deferred"
            << " volume_id=" << handoff.proof.volume << " bytes=" << handoff.bytes;
    });
    return true;
}

void drain_retiring_compact_handoffs(SceneOverlayState& state, GLCanvas3D* canvas)
{
    for (auto it = state.handoffs.begin(); it != state.handoffs.end();) {
        if (it->second.retiring && retire_compact_handoff(it->second, canvas))
            it = state.handoffs.erase(it);
        else ++it;
    }
}

void clear_compact_handoffs(SceneOverlayState& state, GLCanvas3D* canvas)
{
    for (auto it = state.handoffs.begin(); it != state.handoffs.end();) {
        if (retire_compact_handoff(it->second, canvas)) it = state.handoffs.erase(it);
        else ++it;
    }
}

void request_scene_overlay_retry(Plater& plater)
{
    if (GLCanvas3D* canvas = plater.get_current_canvas3D()) {
        canvas->set_as_dirty();
        canvas->request_extra_frame();
    }
}

void release_entry_display(SceneOverlayState& state, SceneOverlayEntry& entry)
{
    state.renderer.release_mesh_resources(entry.resources);
    entry.staged = false;
    entry.staged_source = SceneOverlayAuthoritySource::None;
    entry.scene_hierarchy_owned = false;
    entry.explicit_root_hash = 0u;
    entry.explicit_root_count = 0u;
    entry.last_rendered_commit_revision =
        std::numeric_limits<uint64_t>::max();
    entry.residency_retry_count = 0u;
    entry.page_display_proof.reset();
    entry.cold_legacy_key = {};
    entry.cold_legacy_active = entry.cold_legacy_failed = false;
    entry.cold_legacy_required_palette_entries = 0u;
}

void clear_scene_overlay_entries(SceneOverlayState& state)
{
    for (auto& item : state.entries)
        release_entry_display(state, item.second);
    state.entries.clear();
    state.annotation_verifications.clear();
}

// The context owner calls this only after the native GL context has actually
// been destroyed.  It must not call any GL entry point: a replacement context
// may reuse the old numeric names.  Nested owners have their own abandonment
// protocol; the remaining mesh names are accounted as retired and forgotten.
void abandon_scene_mesh_resources_context(GpuPaintMeshResources& resources) noexcept
{
    const auto forget_buffer = [](GLuint& name) noexcept {
        if (name != 0u)
            gpu_paint_track_buffer_retirement(name);
        name = 0u;
    };

    if (resources.paged_store_residency) {
        resources.paged_store_residency->abandon_context();
        resources.paged_store_residency.reset();
    }
    if (resources.page_authority_residency_pending) {
        resources.page_authority_residency_pending->abandon_context();
        resources.page_authority_residency_pending.reset();
    }
    gpu_paint_persistent_hierarchy_abandon_context(resources.persistent_hierarchy);

    // SparseDomain owns only these three SSBOs. The other names are borrowed
    // aliases into this resource and are invalid with the destroyed context.
    forget_buffer(resources.sparse_domain.root_link_ssbo);
    forget_buffer(resources.sparse_domain.child_block_pool_ssbo);
    forget_buffer(resources.sparse_domain.pool_metadata_ssbo);
    resources.sparse_domain.borrowed_root_state_buffer = 0u;
    resources.sparse_domain.borrowed_source_position_buffer = 0u;
    resources.sparse_domain.borrowed_source_facet_index_buffer = 0u;
    resources.sparse_domain.borrowed_source_facet_normal_ssbo = 0u;
    resources.sparse_domain.borrowed_facet_neighbor_ssbo = 0u;
    resources.sparse_domain.resident = false;
    resources.sparse_domain.contract_initialized = false;

    if (resources.root_display_projection)
        resources.root_display_projection->cancelled.store(true, std::memory_order_relaxed);
    resources.root_display_projection.reset();
    if (resources.legacy_compact_projection)
        resources.legacy_compact_projection->cancelled.store(true, std::memory_order_relaxed);
    resources.legacy_compact_projection.reset();

    for (auto& cached : resources.compact_display_history_cache) {
        forget_buffer(cached.root_display_buffer);
        forget_buffer(cached.mixed_root_buffer);
        forget_buffer(cached.mixed_group_buffer);
        forget_buffer(cached.mixed_tail_buffer);
        cached.root_display_texture = 0u;
        cached.mixed_root_texture = 0u;
        cached.mixed_group_texture = 0u;
        cached.mixed_tail_texture = 0u;
        cached.projection.reset();
        cached = {};
    }
    resources.compact_display_history_cache.clear();

    forget_buffer(resources.vertex_vbo);
    forget_buffer(resources.index_ibo);
    forget_buffer(resources.source_position_buffer);
    forget_buffer(resources.source_facet_index_buffer);
    forget_buffer(resources.source_chunk_facet_buffer);
    forget_buffer(resources.source_facet_normal_ssbo);
    forget_buffer(resources.root_display_buffer);
    forget_buffer(resources.compact_mixed_root_buffer);
    forget_buffer(resources.compact_mixed_group_buffer);
    forget_buffer(resources.compact_mixed_group_tail_buffer);
    forget_buffer(resources.committed_active_root_buffer);
    forget_buffer(resources.facet_neighbor_ssbo);
    forget_buffer(resources.facet_state_tbo_buffer);
    forget_buffer(resources.domain_facet_desc_ssbo);
    forget_buffer(resources.domain_page_desc_ssbo);
    forget_buffer(resources.domain_cell_desc_ssbo);
    forget_buffer(resources.domain_neighbor_ssbo);
    forget_buffer(resources.domain_cell_state_tbo_buffer);
    forget_buffer(resources.pending_input_buffer);
    forget_buffer(resources.pending_reachable_buffer);
    forget_buffer(resources.height_paint_band_buffer);
    forget_buffer(resources.legacy_compact_root_buffer);
    forget_buffer(resources.legacy_compact_group_buffer);
    forget_buffer(resources.legacy_compact_group_tail_buffer);
    forget_buffer(resources.hierarchy_lookup_fault_query.detail_buffer);

    // Texture names, renderbuffers, queries and sync objects cannot be passed
    // to GL after teardown. Clearing them is sufficient because the enclosing
    // entry is erased immediately after this helper returns.
    resources.source_position_tbo_texture = 0u;
    resources.source_facet_index_tbo_texture = 0u;
    resources.source_chunk_facet_texture = 0u;
    resources.source_facet_normal_tbo_texture = 0u;
    resources.root_display_texture = 0u;
    resources.compact_mixed_root_texture = 0u;
    resources.compact_mixed_group_texture = 0u;
    resources.compact_mixed_group_tail_texture = 0u;
    resources.committed_active_root_tbo_texture = 0u;
    resources.facet_state_tbo_texture = 0u;
    resources.domain_facet_desc_tbo_texture = 0u;
    resources.domain_cell_state_tbo_texture = 0u;
    resources.pending_input_texture = 0u;
    resources.pending_reachable_texture = 0u;
    resources.height_paint_band_texture = 0u;
    resources.legacy_compact_root_texture = 0u;
    resources.legacy_compact_group_texture = 0u;
    resources.legacy_compact_group_tail_texture = 0u;
    resources.hover_frame_cache_fbo = 0u;
    resources.hover_frame_cache_color_renderbuffer = 0u;
    resources.hover_frame_cache_depth_stencil_renderbuffer = 0u;
    resources.hierarchy_lookup_fault_query = {};
    resources.pending_composite_probe = {};
    resources.render_timer_queries = {};
    resources.render_coverage_queries = {};
    resources.render_timer_initialized = false;
    resources.render_coverage_initialized = false;
    resources.pending_input_words.clear();
    resources.pending_reachable_entries.clear();
    resources.pending_reachable_record_indices.clear();
    resources.pending_draw_first.clear();
    resources.pending_draw_count.clear();
    resources.pending_group_local_corners.clear();
    resources.pending_candidate_cache.clear();
    resources.pending_color_cache = {};
    resources.hover_frame_cache_valid = false;
    resources.clear_color_certificate();
    resources.page_frame_snapshot = {};
}

void reset_project_cache(SceneOverlayState& state, uint64_t project_identity, GLCanvas3D* canvas)
{
    if (state.project_identity == project_identity)
        return;
    clear_scene_overlay_entries(state);
    clear_compact_handoffs(state, canvas);
    state.publication_proofs.clear();
    state.project_identity = project_identity;
    state.cpu_display_warning_reported = false;
}

bool compact_proof_matches(const SceneCompactProof& proof, GLCanvas3D& canvas,
    const Model& model, const ModelObject& object, const ModelVolume& volume,
    uint64_t mesh_hash, const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity)
{
    return proof.project == model.id().id && proof.object == object.id().id &&
        proof.volume == volume.id().id && proof.mesh_hash == mesh_hash && mesh_hash != 0u &&
        proof.revision == revision && proof.store_identity == identity &&
        proof.roots == volume.mesh().facets_count() &&
        proof.geometry.lock() == volume.mesh_ptr() && proof.canvas == &canvas &&
        proof.context != nullptr && proof.context == canvas.gpu_paint_gl_context_identity();
}

bool same_page_value(const GpuPaintCanonicalPageBaseline& left,
    const GpuPaintCanonicalPageBaseline& right) noexcept
{
    return GpuPaintPageDisplayLeaseState::same_baseline(left, right);
}

bool page_display_proof_matches(const ScenePageDisplayProof& proof,
    const GLCanvas3D& canvas, const Model& model, const ModelObject& object,
    const ModelVolume& volume, bool require_preceding_annotation = true)
{
    if (!(proof.project == model.id().id && proof.object == object.id().id &&
        proof.volume == volume.id().id && proof.mesh_hash != 0u &&
        proof.geometry.lock() == volume.mesh_ptr() &&
        proof.lease.baseline().root_count == volume.mesh().facets_count() &&
        proof.lease.baseline().default_state == SurfacePaintState::Unpainted &&
        proof.canvas == &canvas && proof.context != nullptr &&
        proof.context == canvas.gpu_paint_gl_context_identity() &&
        proof.lease.current_value_matches()))
        return false;
    // Publication promotion rebinds the annotation fence only after obtaining
    // a fresh exact registry lease below; it may ignore the preceding timestamp.
    if (!require_preceding_annotation)
        return true;
    const uint64_t timestamp = volume.surface_paint_annotation(
        SurfacePaintAnnotationTarget::MmuSegmentation).timestamp();
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    key.project_identity = proof.project; key.object_id = proof.object;
    key.volume_id = proof.volume; key.mesh_hash = proof.mesh_hash;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    GpuPaintAuthorityProjectReport report;
    return proof.lease.lease_current(gpu_paint_authority_project_registry(key.annotation_target),
        key, timestamp, receipt, report) == GpuPaintAuthorityProjectStatus::Ready;
}

GpuPaintCompactSceneHandoffScope compact_handoff_scope(const SceneCompactProof& proof)
{
    GpuPaintCompactSceneHandoffScope scope;
    scope.key.project_identity = proof.project; scope.key.object_id = proof.object;
    scope.key.volume_id = proof.volume; scope.key.mesh_hash = proof.mesh_hash;
    scope.revision = proof.revision; scope.store_identity = proof.store_identity;
    scope.annotation_token = proof.annotation_token; scope.geometry = proof.geometry;
    scope.canvas = proof.canvas; scope.context = proof.context;
    return scope;
}

bool compact_handoff_payload_complete(const SceneCompactHandoff& handoff,
    const GpuPaintCanonicalPageBaseline& value,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& page_owner)
{
    const auto& transfer = handoff.transfer;
    if (!transfer.valid() || !transfer.source_valid() || !transfer.page_residency ||
        transfer.page_residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        !same_page_value(transfer.page_residency->page_baseline(), value))
        return false;
    const auto& retained_owner = transfer.page_residency->canonical_store_owner();
    if (retained_owner != page_owner || retained_owner.owner_before(page_owner) ||
        page_owner.owner_before(retained_owner))
        return false;
    const auto view = transfer.page_residency->view();
    const auto& display = transfer.display;
    const auto& key = display.key;
    const auto& candidate = display.projection;
    if (!candidate) {
        if (!value.page_authority || !page_owner || !page_owner->page_authority_active() ||
            !same_page_value(value, page_owner->current_page_baseline()) ||
            !key.valid || key.revision != value.revision || key.identity != value.semantic_identity ||
            key.root_count != value.root_count || key.default_state != value.default_state ||
            key.mesh_idx != transfer.source_mesh_idx || transfer.source_facet_count != value.root_count ||
            transfer.source_mesh_revision != value.revision.mesh_revision ||
            transfer.source_domain_revision != value.revision.domain_revision ||
            !view.resident || !view.publication_verified || !view.cow_parent_page_cache ||
            view.cow_parent_page_cache->archive != value.archive ||
            view.working_revision != value.revision.commit_revision ||
            display.root_display_buffer || display.root_display_texture ||
            display.mixed_root_buffer || display.mixed_root_texture ||
            display.mixed_group_buffer || display.mixed_group_texture ||
            display.mixed_tail_buffer || display.mixed_tail_texture)
            return false;
        for (GLuint buffer : {transfer.source_position_buffer,
                transfer.source_facet_index_buffer, transfer.source_facet_normal_buffer})
            if (::glIsBuffer(buffer) != GL_TRUE) return false;
        for (GLuint texture : {transfer.source_position_texture,
                transfer.source_facet_index_texture, transfer.source_facet_normal_texture})
            if (::glIsTexture(texture) != GL_TRUE) return false;
        return true;
    }
    if (!key.valid || key.revision != value.revision || key.identity != value.semantic_identity ||
        key.root_count != value.root_count || key.default_state != value.default_state ||
        key.mesh_idx != transfer.source_mesh_idx || transfer.source_facet_count != value.root_count ||
        transfer.source_mesh_revision != value.revision.mesh_revision ||
        transfer.source_domain_revision != value.revision.domain_revision ||
        !view.resident || !view.publication_verified || !view.cow_parent_page_cache ||
        view.cow_parent_page_cache->archive != value.archive ||
        view.working_revision != value.revision.commit_revision ||
        !candidate->ready.load(std::memory_order_acquire) ||
        candidate->failed.load(std::memory_order_acquire) ||
        candidate->cancelled.load(std::memory_order_relaxed) ||
        !candidate->compact_build_complete || candidate->compact_build_failed ||
        candidate->working_revision != value.revision.commit_revision ||
        candidate->publication_serial != view.publication_serial || candidate->logical_hash != view.logical_hash ||
        candidate->uniform_roots != candidate->coverage.uniform_roots ||
        candidate->mixed_roots != candidate->coverage.mixed_roots ||
        candidate->compact_build_actual_groups != candidate->coverage.groups ||
        candidate->compact_build_actual_mixed_roots != candidate->coverage.mixed_roots ||
        !candidate->labels.empty() || !candidate->compact_mixed_roots.empty() ||
        !candidate->compact_group_words.empty() ||
        !candidate->coverage.covers_draw(value.semantic_identity, value.root_count, candidate->mixed_roots,
            display.root_display_bytes, display.mixed_root_bytes, display.mixed_group_bytes) ||
        !display.root_display_buffer || !display.root_display_texture ||
        (candidate->mixed_roots != 0u && (!display.mixed_root_buffer || !display.mixed_root_texture ||
            !display.mixed_group_buffer || !display.mixed_group_texture)) ||
        display.mixed_group_split_bytes > display.mixed_group_bytes ||
        display.mixed_group_split_bytes % 16u != 0u ||
        (display.mixed_group_split_bytes != display.mixed_group_bytes &&
            (!display.mixed_tail_buffer || !display.mixed_tail_texture)))
        return false;
    for (GLuint buffer : {display.root_display_buffer, display.mixed_root_buffer,
            display.mixed_group_buffer, display.mixed_tail_buffer, transfer.source_position_buffer,
            transfer.source_facet_index_buffer, transfer.source_facet_normal_buffer})
        if (buffer && ::glIsBuffer(buffer) != GL_TRUE) return false;
    for (GLuint texture : {display.root_display_texture, display.mixed_root_texture,
            display.mixed_group_texture, display.mixed_tail_texture, transfer.source_position_texture,
            transfer.source_facet_index_texture, transfer.source_facet_normal_texture})
        if (texture && ::glIsTexture(texture) != GL_TRUE) return false;
    return true;
}

void log_compact_transfer(const char* result, const SceneCompactHandoff& handoff)
{
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_compact_transfer result=" << result
            << " direction=" << (handoff.entering ? "scene_to_painter" : "painter_to_scene")
            << " volume_id=" << handoff.proof.volume
            << " commit_revision=" << handoff.proof.revision.commit_revision
            << " bytes=" << handoff.bytes
            << " allocation_bytes=0 upload_bytes=0 complete_frame_ack=0";
    });
}

bool reserve_scene_overlay_entry(SceneOverlayState& state, uint64_t volume_id,
    uint64_t scene_frame = 0u)
{
    if (state.entries.find(volume_id) != state.entries.end() ||
        state.entries.size() < kSceneOverlayMaximumCachedVolumes)
        return true;
    auto oldest = state.entries.end();
    for (auto it = state.entries.begin(); it != state.entries.end(); ++it) {
        // Keep the current/preceding frame's working set, including workers
        // still preparing its exact display. Overflow uses published Legacy
        // below instead of restarting the same 32 GPU jobs every frame.
        if (scene_frame != 0u && it->second.last_scene_frame_serial + 1u >= scene_frame)
            continue;
        if (oldest == state.entries.end() || it->second.last_used_serial < oldest->second.last_used_serial)
            oldest = it;
    }
    if (oldest == state.entries.end()) return false;
    release_entry_display(state, oldest->second);
    state.entries.erase(oldest);
    return true;
}

std::pair<uint64_t, size_t> explicit_root_signature(
    const SurfacePaintHierarchySnapshot& snapshot)
{
    constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
    constexpr uint64_t kFnvPrime = 1099511628211ULL;
    uint64_t hash = kFnvOffset;
    size_t count = 0u;
    for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
        if (node.key.level != 0u)
            continue;
        uint32_t value = node.key.facet_id;
        for (size_t byte = 0u; byte < sizeof(value); ++byte) {
            hash ^= static_cast<uint8_t>((value >> (byte * 8u)) & 0xffu);
            hash *= kFnvPrime;
        }
        ++count;
    }
    return {hash, count};
}

uint64_t failure_signature(GpuPaintAuthorityProjectStatus status,
                           SurfacePaintAuthorityObligationStatus core,
                           uint64_t volume_id,
                           uint64_t commit_revision)
{
    uint64_t value = static_cast<uint64_t>(status);
    value = value * 1315423911u + static_cast<uint64_t>(core);
    value = value * 1315423911u + volume_id;
    value = value * 1315423911u + commit_revision;
    return value == 0u ? 1u : value;
}

void log_failure_once(SceneOverlayEntry& entry,
                      GpuPaintAuthorityProjectStatus status,
                      SurfacePaintAuthorityObligationStatus core,
                      uint64_t volume_id,
                      uint64_t commit_revision,
                      const char* reason)
{
    const uint64_t signature = failure_signature(
        status, core, volume_id, commit_revision);
    if (entry.last_failure_signature == signature)
        return;
    entry.last_failure_signature = signature;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_scene_overlay"
            << " result=not_rendered"
            << " reason=" << reason
            << " volume_id=" << volume_id
            << " commit_revision=" << commit_revision
            << " project_status=" << static_cast<int>(status)
            << " core_status="
            << surface_paint_authority_obligation_status_name(core)
            << " legacy_baseline_preserved=1"
            << " cpu_full_materialization=0"
            << " authority_mutated=0";
    });
}

} // namespace

void gpu_paint_compact_context_destroyed(const wxGLContext* context) noexcept
{
    // Called only after the actual context owner completed delete, including
    // the failed-context initialization path. No static-state allocation or GL
    // call belongs here. Until this proof arrives, replacement is not death.
    auto* state = scene_overlay_state_storage();
    if (!state || !context) return;
    // The same canvas object may later own a replacement native context. Force
    // capability probing again instead of treating that replacement as the
    // already-qualified context cached by the previous scene.
    state->capability_canvas = nullptr;
    state->acceleration.reset();
    for (auto it = state->handoffs.begin(); it != state->handoffs.end();) {
        const bool matching_context = it->second.proof.context == context ||
            (it->second.proof.context == nullptr &&
             it->second.page_display_proof != nullptr &&
             it->second.page_display_proof->context == context);
        if (matching_context) {
            gpu_paint_abandon_compact_display_transfer(it->second.transfer);
            it->second.page_display_proof.reset();
            it = state->handoffs.erase(it);
        } else ++it;
    }
    for (auto it = state->entries.begin(); it != state->entries.end();) {
        const bool matching_context = it->second.context == context ||
            (it->second.context == nullptr &&
             it->second.page_display_proof != nullptr &&
             it->second.page_display_proof->context == context);
        if (matching_context) {
            abandon_scene_mesh_resources_context(it->second.resources);
            it = state->entries.erase(it);
        } else ++it;
    }
    for (auto it = state->publication_proofs.begin(); it != state->publication_proofs.end();) {
        if (it->second.context == context) it = state->publication_proofs.erase(it);
        else ++it;
    }
}

bool gpu_paint_can_stage_page_scene_handoff(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object, const ModelVolume& volume, uint64_t mesh_hash,
    const GpuPaintCanonicalPageBaseline& value,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const GpuPaintMeshResources& resources)
try {
    if (mesh_hash == 0u || !owner || !owner->page_authority_active() ||
        !value.page_authority || !same_page_value(value, owner->current_page_baseline()) ||
        value.root_count != volume.mesh().facets_count() || !volume.is_model_part() ||
        std::find(model.objects.begin(), model.objects.end(), &object) == model.objects.end() ||
        std::find(object.volumes.begin(), object.volumes.end(), &volume) == object.volumes.end() ||
        !canvas.make_current_for_postinit() || !canvas.gpu_paint_gl_context_identity() ||
        !gpu_paint_compact_display_transfer_ready(resources, value))
        return false;
    auto& state = scene_overlay_state();
    reset_project_cache(state, model.id().id, &canvas);
    drain_retiring_compact_handoffs(state, &canvas);
    const auto entry = state.entries.find(volume.id().id);
    if (entry != state.entries.end() && entry->second.resources.initialized &&
        entry->second.context != canvas.gpu_paint_gl_context_identity())
        return false;
    return state.handoffs.size() < kSceneOverlayMaximumCachedVolumes &&
        state.handoffs.find(volume.id().id) == state.handoffs.end();
} catch (...) {
    return false;
}

bool gpu_paint_stage_page_scene_handoff(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object, const ModelVolume& volume, uint64_t mesh_hash,
    const GpuPaintCanonicalPageBaseline& value,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    GpuPaintMeshResources& resources)
{
    bool transferred = false;
    try {
        if (!gpu_paint_can_stage_page_scene_handoff(canvas, model, object,
                volume, mesh_hash, value, owner, resources))
            return false;
        auto page_proof = std::make_shared<ScenePageDisplayProof>();
        page_proof->project = model.id().id; page_proof->object = object.id().id;
        page_proof->volume = volume.id().id; page_proof->mesh_hash = mesh_hash;
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
        key.project_identity = model.id().id; key.object_id = object.id().id;
        key.volume_id = volume.id().id; key.mesh_hash = mesh_hash;
        if (!page_proof->lease.bind_pending(key, owner, value, volume.surface_paint_annotation(
                SurfacePaintAnnotationTarget::MmuSegmentation).timestamp()))
            return false;
        page_proof->geometry = volume.mesh_ptr(); page_proof->canvas = &canvas;
        page_proof->context = canvas.gpu_paint_gl_context_identity();
        auto& state = scene_overlay_state();
        if (!reserve_scene_overlay_entry(state, volume.id().id)) return false;
        // Allocate both bounded records before moving the only active GL owner.
        auto& entry = state.entries.try_emplace(volume.id().id).first->second;
        release_entry_display(state, entry);
        // Keep a cancellable proof beside the staged handoff. The entry has
        // no GL owner yet, but this lets partial all-volume staging erase its
        // placeholder deterministically before the next scene frame.
        entry.context = page_proof->context;
        entry.page_display_proof = page_proof;
        auto handoff_it = state.handoffs.try_emplace(volume.id().id).first;
        auto& handoff = handoff_it->second;
        handoff.proof.project = page_proof->project; handoff.proof.object = page_proof->object;
        handoff.proof.volume = page_proof->volume; handoff.proof.mesh_hash = mesh_hash;
        handoff.proof.revision = value.revision; handoff.proof.page_identity = value.semantic_identity;
        handoff.proof.roots = value.root_count; handoff.proof.default_state = value.default_state;
        handoff.proof.geometry = volume.mesh_ptr(); handoff.proof.canvas = &canvas;
        handoff.proof.context = page_proof->context;
        handoff.page_display_proof = std::move(page_proof);
        if (!gpu_paint_take_compact_display(resources, value, handoff.transfer)) {
            state.handoffs.erase(handoff_it);
            return false;
        }
        transferred = true;
        handoff.bytes = handoff.transfer.display.retained_bytes;
        log_compact_transfer("page_native_staged", handoff);
        return true;
    } catch (...) {
        return transferred;
    }
}

void gpu_paint_cancel_page_scene_handoff(GLCanvas3D& canvas, uint64_t volume_id)
{
    auto* state = scene_overlay_state_storage();
    if (!state) return;
    const auto handoff = state->handoffs.find(volume_id);
    if (handoff != state->handoffs.end() && handoff->second.page_display_proof &&
        handoff->second.page_display_proof->canvas == &canvas &&
        retire_compact_handoff(handoff->second, &canvas))
        state->handoffs.erase(handoff);
    const auto entry = state->entries.find(volume_id);
    if (entry != state->entries.end() && entry->second.page_display_proof &&
        entry->second.page_display_proof->canvas == &canvas &&
        entry->second.context == canvas.gpu_paint_gl_context_identity() &&
        canvas.make_current_for_postinit()) {
        release_entry_display(*state, entry->second);
        state->entries.erase(entry);
    }
}

bool gpu_paint_page_scene_handoff_pending(const GLCanvas3D& canvas) noexcept
{
    const auto* state = scene_overlay_state_storage();
    if (!state) return false;
    for (const auto& item : state->handoffs)
        if (!item.second.retiring && item.second.page_display_proof &&
            item.second.page_display_proof->lease.handoff_pending() &&
            item.second.page_display_proof->canvas == &canvas) return true;
    for (const auto& item : state->entries)
        if (item.second.page_display_proof &&
            item.second.page_display_proof->lease.handoff_pending() &&
            item.second.page_display_proof->canvas == &canvas) return true;
    return false;
}

bool gpu_paint_page_scene_frame_complete(const GLCanvas3D& canvas) noexcept
{
    const auto* state = scene_overlay_state_storage();
    if (!state) return true;
    // No render callback means no evidence for an unconsumed Page handoff.
    // Published displays retain their Page proof for rendering, but no longer
    // impose a handoff obligation on hidden/skipped ordinary scene volumes.
    for (const auto& item : state->handoffs) {
        const auto& handoff = item.second;
        if (!handoff.entering && handoff.page_display_proof &&
            handoff.page_display_proof->lease.handoff_pending() &&
            handoff.page_display_proof->canvas == &canvas) return false;
    }
    for (const auto& item : state->entries) {
        const auto& proof = item.second.page_display_proof;
        if (proof && proof->lease.handoff_pending() && proof->canvas == &canvas &&
            (proof->context != canvas.gpu_paint_gl_context_identity() ||
             proof->complete_scene_frame_serial == 0u ||
             proof->complete_scene_frame_serial != canvas.gpu_paint_scene_frame_serial()))
            return false;
    }
    return true;
}

void gpu_paint_record_compact_scene_publication(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object, const ModelVolume& volume, uint64_t mesh_hash,
    const GpuPaintCanonicalPageBaseline& value,
    const SurfacePaintSparseStructuralIdentity& store_identity, uint64_t annotation_token)
try {
    if (!value.valid() || !value.semantic_identity.valid() || mesh_hash == 0u ||
        annotation_token == 0u || value.default_state != SurfacePaintState::Unpainted ||
        value.root_count != volume.mesh().facets_count() || !canvas.make_current_for_postinit()) return;
    auto& state = scene_overlay_state();
    reset_project_cache(state, model.id().id, &canvas);
    drain_retiring_compact_handoffs(state, &canvas);
    SceneCompactProof proof;
    proof.project = model.id().id; proof.object = object.id().id; proof.volume = volume.id().id;
    proof.mesh_hash = mesh_hash; proof.annotation_token = annotation_token;
    proof.revision = value.revision; proof.store_identity = store_identity;
    proof.page_identity = value.semantic_identity; proof.roots = value.root_count;
    proof.default_state = value.default_state; proof.geometry = volume.mesh_ptr();
    proof.canvas = &canvas; proof.context = canvas.gpu_paint_gl_context_identity();
    const auto promote_page_proof = [&](const std::shared_ptr<ScenePageDisplayProof>& page_proof) {
        if (!page_proof || page_proof->mesh_hash != mesh_hash ||
            !page_display_proof_matches(*page_proof,
                canvas, model, object, volume, false) ||
            !same_page_value(page_proof->lease.baseline(), value))
            return false;
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
        key.project_identity = model.id().id; key.object_id = object.id().id;
        key.volume_id = volume.id().id; key.mesh_hash = mesh_hash;
        GpuPaintAuthorityProjectReport report;
        const auto status = page_proof->lease.promote(
            gpu_paint_authority_project_registry(key.annotation_target), key, value,
            volume.surface_paint_annotation(SurfacePaintAnnotationTarget::MmuSegmentation).timestamp(),
            annotation_token, store_identity, report);
        if (status != GpuPaintAuthorityProjectStatus::Ready) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_overlay result=page_publication_promotion_rejected"
                    << " volume_id=" << volume.id().id
                    << " commit_revision=" << value.revision.commit_revision
                    << " project_status=" << unsigned(status)
                    << " core_status=" << surface_paint_authority_obligation_status_name(report.core_status)
                    << " cpu_full_materialization=0 authority_mutated=0";
            });
            return false;
        }
        page_proof->complete_scene_frame_serial = 0u;
        return true;
    };
    const auto entry = state.entries.find(volume.id().id);
    if (entry != state.entries.end() && promote_page_proof(entry->second.page_display_proof)) {
        entry->second.staged_identity = store_identity;
        entry->second.staged_source = SceneOverlayAuthoritySource::PageHandoff;
        entry->second.last_rendered_publication_pending = false;
        entry->second.last_rendered_commit_revision =
            std::numeric_limits<uint64_t>::max();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_overlay result=page_publication_promoted"
                << " volume_id=" << volume.id().id
                << " commit_revision=" << value.revision.commit_revision
                << " annotation_token=" << annotation_token
                << " page_display_proof_retained=1 registry_page_lease=1"
                << " allocation_bytes=0 upload_bytes=0 complete_frame_ack=0";
        });
    }
    if (state.publication_proofs.size() >= kSceneOverlayMaximumCachedVolumes &&
        state.publication_proofs.find(volume.id().id) == state.publication_proofs.end()) return;
    const auto handoff = state.handoffs.find(volume.id().id);
    if (handoff != state.handoffs.end() && promote_page_proof(handoff->second.page_display_proof))
        handoff->second.proof = proof;
    state.publication_proofs[volume.id().id] = std::move(proof);
} catch (...) {
    // This optional scalar receipt must never reject an already completed
    // compatibility publication when a small map allocation fails.
}

bool gpu_paint_transfer_compact_to_scene(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object, const ModelVolume& volume, uint64_t mesh_hash,
    const SurfacePaintRevision& revision, const SurfacePaintSparseStructuralIdentity& identity,
    uint64_t annotation_token, GpuPaintMeshResources& resources)
try {
    if (!canvas.make_current_for_postinit() || !canvas.gpu_paint_gl_context_identity()) return false;
    auto& state = scene_overlay_state();
    const auto previous = state.handoffs.find(volume.id().id);
    GpuPaintCompactSceneHandoffScope requested;
    requested.key.project_identity = model.id().id; requested.key.object_id = object.id().id;
    requested.key.volume_id = volume.id().id; requested.key.mesh_hash = mesh_hash;
    requested.revision = revision; requested.store_identity = identity;
    requested.annotation_token = annotation_token; requested.geometry = volume.mesh_ptr();
    requested.canvas = &canvas; requested.context = canvas.gpu_paint_gl_context_identity();
    // A native Page close has already moved the only display/source owners.
    // Its second Store-close callback must prove and retain that target before
    // looking for a publication memo or touching the now-empty source.
    if (previous != state.handoffs.end()) {
        auto& existing = previous->second;
        const auto& proof = existing.page_display_proof;
        const bool native_scope_matches = proof && proof->canvas == &canvas &&
            proof->context == canvas.gpu_paint_gl_context_identity() && proof->mesh_hash == mesh_hash &&
            gpu_paint_scene_geometry_owner_matches(proof->geometry, volume.mesh_ptr());
        if (native_scope_matches && gpu_paint_native_scene_handoff_reusable(
                compact_handoff_scope(existing.proof), requested, proof->lease,
                gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation),
                model, object, volume, !existing.entering, !existing.retiring,
                compact_handoff_payload_complete(existing, proof->lease.baseline(), proof->lease.owner()))) {
            if (!existing.retained_page_reported) {
                existing.retained_page_reported = true;
                log_compact_transfer("existing_page_handoff_retained", existing);
            }
            return true;
        }
    }
    const auto found = state.publication_proofs.find(volume.id().id);
    if (found == state.publication_proofs.end() || !resources.paged_store_residency ||
        !compact_proof_matches(found->second, canvas, model, object, volume, mesh_hash, revision, identity) ||
        !gpu_paint_scene_geometry_owner_matches(found->second.geometry, volume.mesh_ptr()) ||
        found->second.annotation_token != annotation_token)
        return false;
    const auto value = resources.paged_store_residency->page_baseline();
    if (!value.valid() || value.revision != found->second.revision ||
        value.semantic_identity != found->second.page_identity ||
        value.default_state != found->second.default_state || value.root_count != found->second.roots)
        return false;
    if (state.handoffs.size() >= kSceneOverlayMaximumCachedVolumes && previous == state.handoffs.end())
        return false;
    // Retirement is allowed only in the old names' proven current context.
    // Unlike retire_compact_handoff(), rejection here leaves every old field,
    // including its canvas and non-retiring qualification, untouched.
    if (previous != state.handoffs.end() &&
        (previous->second.proof.canvas != &canvas ||
         previous->second.proof.context != canvas.gpu_paint_gl_context_identity()))
        return false;
    SceneCompactHandoff handoff;
    handoff.proof = found->second;
    if (previous != state.handoffs.end()) {
        const auto& proof = previous->second.page_display_proof;
        if (proof && !previous->second.entering && !previous->second.retiring &&
            proof->canvas == &canvas && proof->context == canvas.gpu_paint_gl_context_identity() &&
            proof->mesh_hash == mesh_hash &&
            gpu_paint_scene_geometry_owner_matches(proof->geometry, volume.mesh_ptr()) &&
            proof->lease.route() == GpuPaintPageDisplayLeaseRoute::PublishedPage &&
            proof->lease.published_identity() == identity &&
            proof->lease.published_annotation_token() == annotation_token &&
            same_page_value(proof->lease.baseline(), value) &&
            page_display_proof_matches(*proof, canvas, model, object, volume))
            handoff.page_display_proof = proof;
    }
    // Allocate the map node before consuming any source owner. Existing slots
    // need no allocation. After prepare succeeds, the no-throw swap retains the
    // old owner privately until its destructor runs in this current context.
    auto slot = previous;
    bool inserted = false;
    if (slot == state.handoffs.end()) {
        const auto result = state.handoffs.try_emplace(volume.id().id);
        slot = result.first; inserted = result.second;
    }
    if (!gpu_paint_prepare_and_swap_compact_scene_handoff(slot->second, handoff,
            [&](SceneCompactHandoff& prepared) noexcept {
                if (!gpu_paint_take_compact_display(resources, value, prepared.transfer)) return false;
                prepared.bytes = prepared.transfer.display.retained_bytes;
                return true;
            })) {
        if (inserted) state.handoffs.erase(slot);
        return false;
    }
    log_compact_transfer("staged", slot->second);
    state.publication_proofs.erase(found);
    return true;
} catch (...) {
    // All fallible admission/allocation precedes source consumption and the
    // no-throw swap. The retained old handoff remains intact on preparation failure.
    return false;
}

void gpu_paint_begin_compact_entry_transfer(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object)
{
    if (!canvas.make_current_for_postinit()) return;
    SceneOverlayState* optional_state = nullptr;
    try {
        auto& state = scene_overlay_state();
        optional_state = &state;
        reset_project_cache(state, model.id().id, &canvas);
        clear_compact_handoffs(state, &canvas);
        state.publication_proofs.clear();
        for (const auto* volume : object.volumes) {
            if (!volume || !volume->is_model_part()) continue;
            if (state.handoffs.find(volume->id().id) != state.handoffs.end()) continue;
            auto found = state.entries.find(volume->id().id);
            if (found == state.entries.end()) continue;
            auto& entry = found->second;
            if (entry.key.project_identity != model.id().id || entry.key.object_id != object.id().id ||
                entry.geometry.lock() != volume->mesh_ptr() || !entry.staged ||
                state.capability_canvas != &canvas || entry.context != canvas.gpu_paint_gl_context_identity() ||
                !entry.resources.paged_store_residency ||
                state.handoffs.size() >= kSceneOverlayMaximumCachedVolumes) continue;
            const auto value = entry.resources.paged_store_residency->page_baseline();
            SceneCompactHandoff handoff;
            auto& proof = handoff.proof;
            proof.project = model.id().id; proof.object = object.id().id; proof.volume = volume->id().id;
            proof.mesh_hash = entry.key.mesh_hash; proof.revision = entry.staged_revision;
            proof.store_identity = entry.staged_identity; proof.page_identity = value.semantic_identity;
            proof.roots = value.root_count; proof.default_state = value.default_state;
            proof.geometry = volume->mesh_ptr(); proof.canvas = &canvas;
            proof.context = canvas.gpu_paint_gl_context_identity(); handoff.entering = true;
            handoff.page_display_proof = entry.page_display_proof;
            if (handoff.page_display_proof)
                proof.annotation_token = handoff.page_display_proof->lease.published_annotation_token();
            if (value.revision != proof.revision ||
                (value.page_authority && (!handoff.page_display_proof ||
                 !page_display_proof_matches(*handoff.page_display_proof, canvas, model, object, *volume))) ||
                !gpu_paint_take_compact_display(entry.resources, value, handoff.transfer)) continue;
            handoff.bytes = handoff.transfer.display.retained_bytes;
            state.handoffs.emplace(volume->id().id, std::move(handoff));
            log_compact_transfer("staged", state.handoffs.at(volume->id().id));
        }
        // The active painter's first frame also retires scene entries. Detach
        // complete compact ownership before that path can delete it.
        clear_scene_overlay_entries(state);
    } catch (...) {
        // Entry remains legal if this optional ownership move cannot allocate
        // its bounded bookkeeping. Never strand a second active display owner.
        if (optional_state) clear_compact_handoffs(*optional_state, &canvas);
    }
}

bool gpu_paint_compact_entry_transfer_pending(const GLCanvas3D& canvas) noexcept
{
    const auto* state = scene_overlay_state_storage();
    if (!state) return false;
    for (const auto& item : state->handoffs) {
        const auto& handoff = item.second;
        if (handoff.entering && !handoff.retiring && handoff.proof.canvas == &canvas &&
            compact_transfer_has_owner(handoff.transfer))
            return true;
    }
    return false;
}

// A published checkpoint may move this shared owner's history cursor while
// the Scene derivative still holds its preceding immutable Page. Such a
// derivative must retire instead of replacing the newly restored Painter Page.
static bool compact_entry_page_is_current(
    const std::shared_ptr<GpuPaintPagedStoreResidency>& residency) noexcept
{
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    if (!owner || owner->page_authority_circuit_broken()) return false;
    const auto current = owner->current_page_baseline();
    const auto installed = residency->page_baseline();
    return current.valid() && installed.valid() &&
        current.revision == installed.revision &&
        current.semantic_identity == installed.semantic_identity &&
        current.root_count == installed.root_count &&
        current.default_state == installed.default_state &&
        current.receipt == installed.receipt && current.archive == installed.archive &&
        current.canonical_source == installed.canonical_source &&
        current.page_authority == installed.page_authority &&
        current.compatibility_identity_available == installed.compatibility_identity_available &&
        (!current.compatibility_identity_available ||
         current.compatibility_identity == installed.compatibility_identity);
}

bool gpu_paint_compact_entry_transfer_matches(const GLCanvas3D& canvas,
    const Model& model, const ModelObject& object, const ModelVolume& volume,
    uint64_t mesh_hash) noexcept
{
    const auto* state = scene_overlay_state_storage();
    if (!state || mesh_hash == 0u) return false;
    const auto found = state->handoffs.find(volume.id().id);
    if (found == state->handoffs.end()) return false;
    const auto& handoff = found->second;
    if (!handoff.entering || handoff.retiring || handoff.proof.canvas != &canvas ||
        handoff.proof.context == nullptr ||
        handoff.proof.context != canvas.gpu_paint_gl_context_identity() ||
        handoff.proof.project != model.id().id ||
        handoff.proof.object != object.id().id ||
        handoff.proof.volume != volume.id().id ||
        handoff.proof.mesh_hash != mesh_hash ||
        handoff.proof.geometry.lock() != volume.mesh_ptr() ||
        !compact_transfer_has_owner(handoff.transfer) ||
        !handoff.transfer.valid() ||
        !handoff.transfer.source_valid() ||
        !handoff.transfer.page_residency ||
        !compact_entry_page_is_current(handoff.transfer.page_residency) ||
        (handoff.page_display_proof && !page_display_proof_matches(
            *handoff.page_display_proof, canvas, model, object, volume)) ||
        (!handoff.transfer.has_compact_display() && !handoff.page_display_proof))
        return false;

    // A rejected Page owner must fall back to the ordinary admission path. A
    // Pending owner remains useful: the caller will keep the entry barrier and
    // consume it on a later GUI tick without creating a second residency.
    return handoff.transfer.page_residency->status() !=
        GpuPaintPagedStoreResidencyStatus::Rejected;
}

bool gpu_paint_consume_compact_entry_transfer(GLCanvas3D& canvas, const Model& model,
    const ModelObject& object, const ModelVolume& volume, uint64_t mesh_hash,
    const SurfacePaintSparseStructuralIdentity& identity, GpuPaintMeshResources& resources,
    bool* pending)
{
    if (pending != nullptr) *pending = false;
    auto& state = scene_overlay_state();
    const auto found = state.handoffs.find(volume.id().id);
    if (found == state.handoffs.end() || !found->second.entering)
        return false;
    auto& handoff = found->second;
    // The freshly rebuilt painter commonly owns a disposable Store-derived
    // residency (often still Pending, and usually at revision 1).  That
    // residency is not the authority when a scene->painter handoff is present:
    // the handoff carries the exact Ready Page owner and its history.  Prove
    // the handoff tuple against itself first, then replace the disposable
    // residency before adopting the compact display.  Comparing against the
    // temporary target revision would reject every reopen after the first
    // committed stroke and retire the only historical display owner.
    const auto page_residency = handoff.transfer.page_residency;
    const bool proof_matches = !handoff.retiring &&
        compact_proof_matches(handoff.proof, canvas, model, object, volume,
            mesh_hash, handoff.proof.revision, handoff.proof.store_identity) &&
        (!handoff.page_display_proof || page_display_proof_matches(
            *handoff.page_display_proof, canvas, model, object, volume)) &&
        (handoff.transfer.has_compact_display() || handoff.page_display_proof);
    const auto page_status = page_residency ? page_residency->poll() :
        GpuPaintPagedStoreResidencyStatus::Empty;
    if (page_status == GpuPaintPagedStoreResidencyStatus::Pending) {
        if (pending != nullptr) *pending = true;
        return false;
    }
    const auto page_value = page_residency ? page_residency->page_baseline() :
        GpuPaintCanonicalPageBaseline {};
    const bool page_matches = page_residency &&
        compact_entry_page_is_current(page_residency) &&
        page_status == GpuPaintPagedStoreResidencyStatus::Ready &&
        page_value.valid() && page_value.revision == handoff.proof.revision &&
        page_value.semantic_identity == handoff.proof.page_identity &&
        page_value.root_count == handoff.proof.roots &&
        page_value.default_state == handoff.proof.default_state;
    bool adopted = false;
    if (proof_matches && page_matches) {
        // A target residency with a different tuple is only a disposable
        // bootstrap candidate. Its owner thread is this GUI/GL thread, so its
        // destructor can cancel the pending worker and release its GL names
        // before the handoff owner is installed.
        auto previous_residency = resources.paged_store_residency;
        if (previous_residency != page_residency)
            resources.paged_store_residency.reset();
        if (previous_residency != page_residency &&
            !gpu_paint_adopt_paged_residency(resources, handoff.transfer)) {
            resources.paged_store_residency = std::move(previous_residency);
            if (pending != nullptr) *pending = true;
            return false;
        }
        adopted = !handoff.transfer.has_compact_display() ||
            gpu_paint_adopt_compact_display(resources, handoff.transfer);
        if (!adopted && previous_residency != page_residency) {
            handoff.transfer.page_residency = std::move(resources.paged_store_residency);
            resources.paged_store_residency = std::move(previous_residency);
            if (pending != nullptr) *pending = true;
            return false;
        }
    }
    log_compact_transfer(adopted ? "adopted" : "rejected", handoff);
    if (retire_compact_handoff(handoff, &canvas)) state.handoffs.erase(found);
    return adopted;
}

void gpu_paint_finish_compact_transfer(GLCanvas3D& canvas, bool entering)
{
    // Retirement preserves the charged owner when its context is temporarily
    // unavailable. Clearing the canvas proof prevents reuse after UI teardown.
    auto* existing = scene_overlay_state_storage();
    if (!existing) return;
    auto& state = *existing;
    drain_retiring_compact_handoffs(state, &canvas);
    for (auto it = state.handoffs.begin(); it != state.handoffs.end();) {
        if (it->second.entering == entering && it->second.proof.canvas == &canvas) {
            if (retire_compact_handoff(it->second, &canvas)) {
                log_compact_transfer("retired_unused", it->second);
                it = state.handoffs.erase(it);
            } else ++it;
        } else ++it;
    }
    if (!entering) state.publication_proofs.clear();
}

bool gpu_paint_release_scene_overlay_for_cpu(GLCanvas3D& canvas)
{
    auto* state = scene_overlay_state_storage();
    if (!state) return true;
    const auto* context = canvas.gpu_paint_gl_context_identity();
    if (!context || !canvas.make_current_for_postinit()) return false;
    for (const auto& item : state->entries)
        if (item.second.context && item.second.context != context) return false;
    for (const auto& item : state->handoffs)
        if (compact_transfer_has_owner(item.second.transfer) && item.second.proof.context != context) return false;
    clear_compact_handoffs(*state, &canvas);
    clear_scene_overlay_entries(*state);
    state->publication_proofs.clear();
    state->acceleration.reset();
    state->capability_canvas = nullptr;
    state->cpu_display_warning_reported = false;
    return state->handoffs.empty();
}

bool gpu_paint_admit_scene_legacy_expansion(uint64_t project_identity, const ModelVolume& volume)
{
    if (gpu_paint_acceleration_enabled() || !gpu_paint_scene_acceleration_enabled(project_identity))
        return true;
    // Compact display may decline an image (for example a transparent palette).
    // Never turn that decline into the unbudgeted expansion the switch avoided.
    const auto device = gpu_paint_query_memory_budget(0u);
    const auto admission = gpu_paint_admit_cpu_mode(surface_paint_query_host_memory(),
        surface_paint_host_memory().stats(), volume.mesh().facets_count(),
        volume.mesh().its.vertices.size(), volume.mmu_segmentation_facets.get_data().bitstream.size() / 4u,
        device.telemetry.gpu_available_valid ? device.gpu_limit_bytes : UINT64_MAX);
    if (admission.admitted) return true;
    auto& state = scene_overlay_state();
    if (!state.cpu_display_warning_reported) {
        state.cpu_display_warning_reported = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=cpu_scene_expansion_admission result=rejected volume_id=" << volume.id().id
                << " reason=" << admission.reason << " host_peak_bound=" << admission.host_bytes
                << " host_headroom=" << admission.host_headroom << " gpu_bound=" << admission.gpu_bytes;
        });
        try {
            BOOST_LOG_TRIVIAL(warning) << "phase=cpu_scene_expansion_admission result=rejected volume_id=" << volume.id().id
                << " reason=" << admission.reason << " host_peak_bound=" << admission.host_bytes
                << " host_headroom=" << admission.host_headroom << " gpu_bound=" << admission.gpu_bytes
                << " gpu_observed=" << device.telemetry.gpu_available_valid << " gpu_headroom=" << device.gpu_limit_bytes;
        } catch (...) {} // Diagnostics must not block the base-color fallback.
    }
    return false;
}

void gpu_paint_release_scene_overlay_cache_for_painter()
{
    SceneOverlayState& state = scene_overlay_state();
    const size_t released_entries = state.entries.size();
    clear_scene_overlay_entries(state);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_scene_overlay_cache_release"
            << " reason=painter_open released_entries=" << released_entries;
    });
}

namespace {

bool render_cold_legacy_scene(SceneOverlayState& state, SceneOverlayEntry& entry,
    const GpuPaintSceneAnnotationVerificationKey& key, const GLVolume& gl_volume,
    ModelObject& object, ModelVolume& volume, GLCanvas3D& canvas, Plater& plater,
    const Transform3d& view, const Transform3d& projection,
    const std::array<float, 2>& z_range, const std::array<double, 4>& clipping,
    bool* pending, bool* retain_legacy, GpuPaintTestBodyRender* test_body)
{
    const auto* context = canvas.gpu_paint_gl_context_identity();
    if (!context || (entry.context && entry.context != context)) return false;
    if (!entry.cold_legacy_active || !entry.cold_legacy_key.same_annotation(key)) {
        release_entry_display(state, entry);
        entry.key = {};
        entry.cold_legacy_key = key;
        entry.cold_legacy_active = true;
        entry.context = context;
    }
    if (entry.cold_legacy_failed) return false;
    auto fail = [&](const char* reason) {
        state.renderer.release_mesh_resources(entry.resources);
        entry.cold_legacy_failed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_scene_cold_legacy result=exact_legacy_fallback"
                << " volume_id=" << volume.id().id << " annotation_timestamp=" << key.annotation_timestamp
                << " reason=" << reason << " automatic_retry=0 authority_mutated=0";
        });
        return false;
    };
    try {
        std::vector<ColorRGBA> palette = get_extruders_colors();
        const int requested = volume.extruder_id() > 0 ? volume.extruder_id() - 1 : 0;
        const size_t base = requested >= 0 && size_t(requested) < palette.size() ? size_t(requested) : 0u;
        const ColorRGBA legacy_base = palette.empty() ? ColorRGBA(1.f, 1.f, 1.f, 1.f) : palette[base];
        // Private recipes retain higher runtime IDs but are not paint states.
        // Capture the base first, then keep the original material-ID prefix.
        palette.resize(std::min(palette.size(), size_t(kSurfacePaintMaterialCount)));
        // The renderer inserts one legacy/base entry below. Material N indexes
        // palette[N], so max_material + 1 is the exact required final count.
        // RGB changes cannot restart model-sized work for an unchanged deficit.
        if (entry.cold_legacy_required_palette_entries != 0u &&
            palette.size() + 1u < entry.cold_legacy_required_palette_entries)
            return false;
        entry.cold_legacy_required_palette_entries = 0u;
        if (palette.empty() || legacy_base.is_transparent() ||
            !std::all_of(palette.begin(), palette.end(), [](const ColorRGBA& c) { return !c.is_transparent(); })) {
            // Palette eligibility is transient. Retire the derived GPU owner
            // before exact legacy fallback, but let an opaque palette retry.
            release_entry_display(state, entry);
            entry.key = {};
            return false;
        }
        palette.insert(palette.begin(), legacy_base);
        auto* shader = wxGetApp().get_shader("gpu_paint_gouraud");
        auto* previous = wxGetApp().get_current_shader();
        if (!shader || !previous || shader->get_uniform_location("gpu_paint_legacy_compact_baseline") < 0)
            return fail("shader_unsupported");
        const auto& annotation = volume.mmu_segmentation_facets.get_data();
        auto wait_for_palette = [&](uint32_t required_entries) {
            // Retire every heavy owner while preserving only its exact Model
            // key, context and required count. A larger palette or a changed
            // annotation/mesh owner may recover without a permanent blacklist.
            state.renderer.release_mesh_resources(entry.resources);
            entry.cold_legacy_required_palette_entries = required_entries;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_cold_legacy result=palette_wait"
                    << " volume_id=" << volume.id().id
                    << " annotation_timestamp=" << key.annotation_timestamp
                    << " required_palette_entries=" << required_entries
                    << " palette_entries=" << palette.size()
                    << " derived_resources_retired=1"
                    << " retry=palette_count_or_annotation_change authority_mutated=0";
            });
            return false;
        };
        if (!entry.resources.initialized) {
            if (!gpu_paint_indexed_source_fits(volume, 0u)) return fail("source_budget_rejected");
            int mesh_idx = -1;
            for (int index = 0; index <= gl_volume.volume_idx(); ++index)
                if (object.volumes[size_t(index)] && object.volumes[size_t(index)]->is_model_part()) ++mesh_idx;
            state.renderer.init_committed_scene_indexed_resources(entry.resources, mesh_idx,
                volume.mesh(), 0u, 0u);
            if (!entry.resources.initialized) return fail("source_upload_rejected");
        }
        const auto cpu_candidate = entry.resources.legacy_compact_projection;
        if (cpu_candidate && cpu_candidate->ready.load(std::memory_order_acquire) &&
            !cpu_candidate->failed.load(std::memory_order_acquire) &&
            cpu_candidate->max_material >= palette.size())
            return wait_for_palette(cpu_candidate->max_material + 1u);
        const auto prepared = state.renderer.prepare_legacy_compact_baseline(entry.resources, annotation);
        // UI capture is synchronous; recheck the exact owner before even a
        // provisional frame may claim it is preparing this Model value.
        if (volume.mmu_segmentation_facets.id().id != key.annotation_id ||
            volume.mmu_segmentation_facets.timestamp() != key.annotation_timestamp ||
            !gpu_paint_scene_geometry_owner_matches(key.geometry, volume.mesh_ptr()))
            return fail("annotation_owner_changed");
        if (prepared == GpuPaintSceneCompactStatus::Unsupported) {
            const auto candidate = entry.resources.legacy_compact_projection;
            return fail(candidate ? candidate->failure_reason : "capture_or_source_unsupported");
        }
        if (prepared == GpuPaintSceneCompactStatus::Pending) {
            if (pending) *pending = true;
            if (retain_legacy) *retain_legacy = gpu_paint_scene_legacy_cache_current(
                !gl_volume.mmuseg_models.empty(), gl_volume.mmuseg_ts, key.annotation_timestamp,
                gl_volume.mmuseg_geometry, volume.mesh_ptr());
            request_scene_overlay_retry(plater);
            return false;
        }
        if (entry.resources.legacy_compact_projection->max_material >= palette.size())
            return wait_for_palette(entry.resources.legacy_compact_projection->max_material + 1u);
        const bool drawn = state.renderer.render_legacy_compact_view(entry.resources, palette,
            gl_volume.world_matrix(), view, projection, z_range, clipping, gl_volume.is_left_handed());
        if (!drawn) return fail("exact_draw_rejected");
        if (test_body) {
            // Only scalars from the successful compact consumer; no GLModel/Page claim.
            const auto geometry = key.geometry.lock();
            test_body->route = "legacy_cold_compact";
            test_body->cold_legacy = true;
            test_body->complete = test_body->full_range = test_body->initialized = true;
            test_body->submitted_indices = entry.resources.index_count;
            test_body->draw_calls = 1u;
            test_body->legacy_cache_timestamp = gl_volume.mmuseg_ts;
            test_body->cold = {{key.project_id, key.object_id, key.volume_id,
                key.annotation_id, key.annotation_timestamp, reinterpret_cast<uintptr_t>(geometry.get()),
                reinterpret_cast<uintptr_t>(entry.resources.legacy_compact_projection.get()),
                entry.resources.source_facet_count}};
        }
        if (entry.resources.legacy_compact_projection->draw_count == 1u)
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_cold_legacy result=rendered"
                    << " volume_id=" << volume.id().id << " annotation_id=" << key.annotation_id
                    << " annotation_timestamp=" << key.annotation_timestamp
                    << " source_facets=" << volume.mesh().facets_count()
                    << " source_body_only=0 complete_exact_draw=1 cpu_full_materialization=0"
                    << " authority_mutated=0 palette_contract=legacy_base_plus_materials";
            });
        return true;
    } catch (...) { return fail("allocation_failed"); }
}

} // namespace

bool gpu_paint_indexed_source_fits(const ModelVolume& volume, uint64_t reserved_gpu_bytes)
{
    const uint64_t source_bytes = uint64_t(volume.mesh().its.vertices.size()) * 12u +
        uint64_t(volume.mesh().facets_count()) * 24u;
    const auto ledger = surface_paint_host_memory().stats();
    const auto host = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), ledger.used_bytes);
    const auto device = gpu_paint_query_memory_budget(0u);
    const uint64_t ceiling = std::min(host.limit_bytes, ledger.limit_bytes);
    const uint64_t room = ceiling > ledger.used_bytes ? ceiling - ledger.used_bytes : 0u;
    // Pure admission only. The initializer's tracked vectors pay their
    // own actual allocations; do not acquire the same bytes twice.
    const uint64_t host_source_bound = gpu_paint_memory_add(
        uint64_t(volume.mesh().facets_count()) * 12u,
        kGpuPaintSourceVisibilityBudget + 4096u);
    return host_source_bound <= room && host_source_bound <= device.host_limit_bytes &&
        gpu_paint_memory_add(source_bytes, reserved_gpu_bytes) <= device.gpu_limit_bytes;
}

bool gpu_paint_thumbnail_legacy_allowed(const GLVolume& gl_volume, const ModelVolume& volume)
{
    const auto mesh = volume.mesh_ptr();
    const auto& annotation = volume.mmu_segmentation_facets;
    const auto& data = annotation.get_data();
    return gpu_paint_scene_legacy_cache_current(
        !gl_volume.mmuseg_models.empty(), gl_volume.mmuseg_ts, annotation.timestamp(),
        gl_volume.mmuseg_geometry, mesh) ||
        (mesh && gpu_paint_thumbnail_legacy_work_plan(mesh->its.indices.size(),
            mesh->its.vertices.size(), data.bitstream.size(), data.triangles_to_split.size()).eligible);
}

bool GpuPaintSceneThumbnailOptions::apply_to(GLShaderProgram& shader) const
{
    if (shader.get_uniform_location("gpu_paint_thumbnail_mode") < 0)
        return false;
    if (custom_gcode && layer_colors && !custom_gcode->gcodes.empty()) {
        if (shader.get_uniform_location("layersCount") < 0 || shader.get_uniform_location("specificColorLayers") < 0)
            return false;
        GLVolumeCollection::apply_custom_gcode(&shader, *custom_gcode, *layer_colors);
    } else {
        // Programs are reused across plates, including ones without layer changes.
        shader.set_uniform("layersCount", 0);
    }
    shader.set_uniform("gpu_paint_thumbnail_mode", ban_light ? 2 : 1);
    return true;
}

bool gpu_paint_scene_thumbnail_native_required(const Slic3r::GLVolume& gl_volume) noexcept
{
    try {
        auto* plater = wxGetApp().plater();
        if (!plater || gl_volume.object_idx() < 0 || gl_volume.volume_idx() < 0) return false;
        const auto& model = plater->model();
        if (size_t(gl_volume.object_idx()) >= model.objects.size()) return false;
        const auto* object = model.objects[gl_volume.object_idx()];
        if (!object || size_t(gl_volume.volume_idx()) >= object->volumes.size()) return false;
        const auto* volume = object->volumes[gl_volume.volume_idx()];
        if (!volume || volume->mmu_segmentation_facets.empty()) return false;
        // Active saves prepare their own material projection, independently
        // of the ordinary scene's MMU registry and the current brush type.
        if (plater->gpu_paint_project_save().exporting()) return true;
        const auto& registry = gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation);
        if (registry.project_identity() != model.id().id) return false;
        if (!registry.on_owner_thread()) return true;
        const auto ids = registry.authority_volume_ids();
        return std::binary_search(ids.begin(), ids.end(), volume->id().id);
    } catch (...) { return true; } // Unknown admission cannot launch a large rebuild.
}

bool gpu_paint_render_committed_scene_overlay(
    const Slic3r::GLVolume&      gl_volume,
    const Transform3d&           view_matrix,
    const Transform3d&           projection_matrix,
    const std::array<float, 2>&  z_range,
    const std::array<double, 4>& clipping_plane,
    bool complete_value_only,
    bool* complete_value_pending,
    bool* retain_current_legacy_cache,
    const GpuPaintSceneThumbnailOptions* thumbnail,
    GpuPaintTestBodyRender* test_body)
{
    if (complete_value_pending != nullptr)
        *complete_value_pending = false;
    if (retain_current_legacy_cache != nullptr)
        *retain_current_legacy_cache = false;
    bool page_handoff_frame_required = false;
    bool page_handoff_frame_complete = false;
    struct PageFrameGuard {
        bool& required;
        bool& complete;
        bool* pending;
        ~PageFrameGuard() {
            if (pending && required && !complete) *pending = true;
        }
    } page_frame_guard {page_handoff_frame_required, page_handoff_frame_complete,
        complete_value_pending};
    try {
        if (!gl_volume.is_active || gl_volume.picking || !gl_volume.printable ||
            gl_volume.is_modifier || gl_volume.is_wipe_tower ||
            gl_volume.force_native_color || gl_volume.force_neutral_color ||
            gl_volume.object_idx() < 0 || gl_volume.volume_idx() < 0)
            return false;

        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            return false;
        // An offscreen caller must identify the canvas that made its context
        // current. A guessed ordinary canvas cannot authorize a thumbnail.
        if (thumbnail && !thumbnail->canvas) return false;
        if (thumbnail && plater->gpu_paint_project_save().exporting())
            return plater->gpu_paint_project_save().render(gl_volume, view_matrix,
                projection_matrix, z_range, clipping_plane, *thumbnail);
        GLCanvas3D* canvas = thumbnail ? thumbnail->canvas : plater->get_current_canvas3D();
        GLGizmoPainterBase* dormant_paint_renderer = nullptr;
        const SurfacePaintAnnotationTarget annotation_target =
            SurfacePaintAnnotationTarget::MmuSegmentation;
        if (canvas != nullptr) {
            GLGizmosManager& gizmos = canvas->get_gizmos_manager();
            GLGizmoBase* current_gizmo = gizmos.get_current();
            GLGizmoPainterBase* current_painter =
                dynamic_cast<GLGizmoPainterBase*>(current_gizmo);
            if (current_painter && current_painter->get_state() == GLGizmoBase::On &&
                current_painter->gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation) {
                // An unrelated thumbnail cannot retire or borrow the active painter.
                if (thumbnail) return false;
                // The active painter owns the complete hierarchy renderer.
                // Drop all ordinary-scene derived resources immediately so a
                // reload fallback cache can never compete with the interactive
                // path for the large model's root/page residency. Type alone
                // is insufficient: during the Off transition the manager may
                // still report MmuSegmentation as current for one ordinary
                // frame. Suppressing that frame made a freshly committed
                // project Store disappear until another repaint/re-entry.
                auto& active_state = scene_overlay_state();
                drain_retiring_compact_handoffs(active_state, canvas);
                if (gpu_paint_acceleration_enabled())
                    clear_scene_overlay_entries(active_state);
                return false;
            }
            // The ordinary scene renders MMU material colors regardless of
            // which painter gizmo was most recently active. Only the MMU
            // painter can supply a proof for this annotation target.
            dormant_paint_renderer = dynamic_cast<GLGizmoPainterBase*>(
                gizmos.get_gizmo(GLGizmosManager::EType::MmuSegmentation));
        }

        Model& model = plater->model();
        if (static_cast<size_t>(gl_volume.object_idx()) >=
                model.objects.size())
            return false;
        ModelObject* object = model.objects[gl_volume.object_idx()];
        if (object == nullptr ||
            static_cast<size_t>(gl_volume.volume_idx()) >=
                object->volumes.size())
            return false;
        ModelVolume* volume = object->volumes[gl_volume.volume_idx()];
        if (volume == nullptr || !volume->is_model_part())
            return false;
        const size_t facet_count = volume->mesh().facets_count();
        if (facet_count == 0u ||
            facet_count >
                static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
            return false;

        SceneOverlayState& state = scene_overlay_state();
        if (thumbnail) {
            const auto* context = canvas->gpu_paint_gl_context_identity();
            if (!context) return false;
            const auto matches_scope = [&](const auto& proof) {
                return gpu_paint_thumbnail_scene_scope_matches(canvas, context,
                    proof.canvas, proof.context);
            };
            // Offscreen rejection must precede capability-canvas changes,
            // retirement, eviction and geometry-ID cleanup. Another canvas may
            // inspect this volume, but cannot retire its existing Scene owner.
            const auto retained = state.entries.find(volume->id().id);
            if (retained != state.entries.end() &&
                ((retained->second.context && retained->second.context != context) ||
                 (retained->second.page_display_proof &&
                  (!matches_scope(*retained->second.page_display_proof) ||
                   !page_display_proof_matches(*retained->second.page_display_proof,
                       *canvas, model, *object, *volume)))))
                return false;
            const auto handoff = state.handoffs.find(volume->id().id);
            if (handoff != state.handoffs.end()) {
                const auto& retained_handoff = handoff->second;
                if (retained_handoff.retiring) {
                    // retire_compact_handoff deliberately cleared its canvas.
                    // Matching context permits the original drain, never draw.
                    if (!gpu_paint_thumbnail_scene_context_matches(context,
                            retained_handoff.proof.context)) return false;
                } else if (!matches_scope(retained_handoff.proof) ||
                    (retained_handoff.page_display_proof &&
                     (!matches_scope(*retained_handoff.page_display_proof) ||
                      !page_display_proof_matches(*retained_handoff.page_display_proof,
                          *canvas, model, *object, *volume))))
                    return false;
            }
        }
        drain_retiring_compact_handoffs(state, canvas);
        if (state.capability_canvas != canvas) {
            state.acceleration.reset();
            state.capability_canvas = canvas;
        }
        if (!gpu_paint_scene_acceleration_enabled(model.id().id) || !state.acceleration.device_supported())
            return false;
        reset_project_cache(state, model.id().id, canvas);
        const uint64_t scene_frame = canvas ? canvas->gpu_paint_scene_frame_serial() : 0u;
        // A native handoff owns unpublished paint and takes priority over an
        // optional display derivative. Its own admission remains bounded.
        const auto staged_handoff = state.handoffs.find(volume->id().id);
        const bool native_priority = staged_handoff != state.handoffs.end() &&
            !staged_handoff->second.retiring && !staged_handoff->second.entering &&
            staged_handoff->second.page_display_proof != nullptr;
        const bool cache_admitted = reserve_scene_overlay_entry(state, volume->id().id,
            native_priority ? 0u : scene_frame);
        SceneOverlayEntry uncached_entry;
        SceneOverlayEntry& entry = cache_admitted ?
            state.entries.try_emplace(volume->id().id).first->second : uncached_entry;
        entry.last_used_serial = ++state.use_serial;
        entry.last_scene_frame_serial = scene_frame;

        const size_t source_geometry_id = gl_volume.geometry_id.first;
        if ((entry.key.volume_id != kSurfacePaintAuthorityInvalidVolumeId &&
             entry.key.volume_id != 0u &&
             (entry.key.object_id != object->id().id ||
              entry.key.annotation_target != annotation_target ||
              entry.source_geometry_id != source_geometry_id))) {
            release_entry_display(state, entry);
            entry.key = GpuPaintAuthorityModelVolumeKey {};
        }
        entry.source_geometry_id = source_geometry_id;
        entry.geometry = volume->mesh_ptr();

        const FacetsAnnotation& live_annotation =
            volume->surface_paint_annotation(annotation_target);
        GpuPaintSceneAnnotationVerificationKey verification_key;
        verification_key.project_id = model.id().id;
        verification_key.object_id = object->id().id;
        verification_key.volume_id = volume->id().id;
        verification_key.annotation_id = live_annotation.id().id;
        verification_key.annotation_timestamp = live_annotation.timestamp();
        verification_key.geometry = volume->mesh_ptr();
        auto& annotation_verification = state.annotation_verifications[volume->id().id];
        if (annotation_verification &&
            !annotation_verification->key().same_annotation(verification_key))
            annotation_verification.reset();

        GpuPaintAuthorityProjectRegistry& registry =
            gpu_paint_authority_project_registry(annotation_target);
        GpuPaintAuthorityProjectReport report;
        GpuPaintAuthorityModelVolumeKey leased_key;
        leased_key.annotation_target = annotation_target;
        GpuPaintSparseHierarchyStoreOwner leased_store;
        SceneOverlayAuthoritySource authority_source =
            SceneOverlayAuthoritySource::ProjectRegistry;
        auto native_handoff = state.handoffs.find(volume->id().id);
        std::shared_ptr<ScenePageDisplayProof> page_display_proof = entry.page_display_proof;
        if (!page_display_proof && native_handoff != state.handoffs.end() &&
            !native_handoff->second.retiring && !native_handoff->second.entering)
            page_display_proof = native_handoff->second.page_display_proof;
        if (page_display_proof && (!canvas || !page_display_proof_matches(
                *page_display_proof, *canvas, model, *object, *volume))) {
            // Full proof failure is also read-only for offscreen callers; the
            // ordinary Scene owns stale-entry retirement in its normal pass.
            if (thumbnail) return false;
            if (native_handoff != state.handoffs.end() &&
                native_handoff->second.page_display_proof &&
                retire_compact_handoff(native_handoff->second, canvas)) {
                state.handoffs.erase(native_handoff);
                native_handoff = state.handoffs.end();
            }
            release_entry_display(state, entry);
            page_display_proof.reset();
        }
        const auto page_route = page_display_proof ? page_display_proof->lease.route() :
            GpuPaintPageDisplayLeaseRoute::None;
        const bool page_native_value = page_route != GpuPaintPageDisplayLeaseRoute::None;
        if (page_native_value) {
            page_handoff_frame_required = complete_value_only;
            authority_source = SceneOverlayAuthoritySource::PageHandoff;
            leased_key.project_identity = page_display_proof->project;
            leased_key.object_id = page_display_proof->object;
            leased_key.volume_id = page_display_proof->volume;
            leased_key.mesh_hash = page_display_proof->mesh_hash;
            report.core_status = page_route == GpuPaintPageDisplayLeaseRoute::PublishedPage ?
                SurfacePaintAuthorityObligationStatus::Ready :
                SurfacePaintAuthorityObligationStatus::PublicationRequired;
        }
        uint64_t live_annotation_token = dormant_paint_renderer != nullptr ?
            dormant_paint_renderer->gpu_paint_scene_published_annotation_token(
                *volume) : 0u;
        const auto cached_proof = annotation_verification;
        if (live_annotation_token == 0u && cached_proof &&
            cached_proof->key().same_annotation(verification_key))
            live_annotation_token = cached_proof->matched_token();
        auto acquire_lease = [&]() {
            return registry.lease_canonical_store_for_scene_render(
                model.id().id, object->id().id, volume->id().id,
                static_cast<uint32_t>(facet_count),
                leased_key, leased_store, report, true,
                live_annotation_token);
        };
        GpuPaintAuthorityProjectStatus lease_status = page_native_value ?
            GpuPaintAuthorityProjectStatus::Ready : acquire_lease();
        verification_key.published_token = report.published_annotation_token;
        if (!page_native_value && annotation_verification &&
            !annotation_verification->key().matches(verification_key))
            annotation_verification.reset();
        // Published Store identity is project-owned, while a Model snapshot
        // can replace the annotation and advance only its timestamp. Do not
        // assume that the old painter's proof remains valid; hash a copy of
        // the live serialized value once, on a worker, and compare with the
        // registry publication token. While waiting, use an existing current
        // Legacy cache or source geometry, without expanding new triangles.
        if (complete_value_only &&
            lease_status != GpuPaintAuthorityProjectStatus::Ready &&
            report.published_annotation_token != 0u &&
            (report.core_status ==
                 SurfacePaintAuthorityObligationStatus::NotApplicable ||
             report.core_status ==
                 SurfacePaintAuthorityObligationStatus::AnnotationMismatch)) {
            const FacetsAnnotation& annotation = live_annotation;
            const uint64_t annotation_timestamp = annotation.timestamp();
            auto verification = annotation_verification;
            if (!verification || !verification->key().matches(verification_key)) {
                auto data = annotation.get_data();
                verification = std::make_shared<SceneAnnotationVerification>(verification_key);
                annotation_verification = verification;
                std::thread worker;
                bool worker_started = false;
                try {
                    worker = std::thread([verification, data = std::move(data)]() mutable {
                        uint64_t token = 0u;
                        bool valid = false;
                        try { valid = gpu_paint_authority_annotation_token(data, token); }
                        catch (...) {}
                        verification->complete(valid, token);
                    });
                    worker_started = true;
                    worker.detach();
                } catch (...) {
                    // Only failed detach can require a join. Ordinary scene
                    // verification never waits for the worker on the GUI thread.
                    if (worker.joinable()) worker.join();
                    if (verification->result() == GpuPaintSceneAnnotationVerification::Result::Pending)
                        verification->complete(false, 0u);
                }
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scene_annotation_verify"
                        << " result=" << (worker_started ? "started" : "worker_start_failed")
                        << " volume_id=" << volume->id().id
                        << " annotation_timestamp=" << annotation_timestamp
                        << " published_token="
                        << report.published_annotation_token;
                });
            }
            const auto verification_result = verification->result();
            if (verification_result == GpuPaintSceneAnnotationVerification::Result::Pending) {
                request_scene_overlay_retry(*plater);
                if (complete_value_pending != nullptr)
                    *complete_value_pending = true;
                if (retain_current_legacy_cache != nullptr)
                    *retain_current_legacy_cache = gpu_paint_scene_legacy_cache_current(
                        !gl_volume.mmuseg_models.empty(), gl_volume.mmuseg_ts,
                        annotation_timestamp, gl_volume.mmuseg_geometry, volume->mesh_ptr());
                return false;
            }
            if (verification_result == GpuPaintSceneAnnotationVerification::Result::Matched &&
                verification->key().matches(verification_key)) {
                live_annotation_token = verification->matched_token();
                lease_status = acquire_lease();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_scene_annotation_verify"
                        << " result="
                        << (lease_status ==
                                GpuPaintAuthorityProjectStatus::Ready ?
                            "matched" : "lease_rejected")
                        << " volume_id=" << volume->id().id
                        << " annotation_timestamp="
                        << verification->key().annotation_timestamp;
                });
            } else {
                // A mismatch (or failed proof) cannot authorize replacement.
                // Keep this terminal result for the current key and leave the
                // exact legacy renderer in charge.
                log_failure_once(
                    entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                    SurfacePaintAuthorityObligationStatus::AnnotationMismatch,
                    volume->id().id, 0u,
                    "live_annotation_token_mismatch");
                if (!verification->result_reported) {
                    verification->result_reported = true;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_scene_annotation_verify result="
                            << (verification_result == GpuPaintSceneAnnotationVerification::Result::Mismatched ?
                                "mismatched" : "invalid")
                            << " volume_id=" << volume->id().id
                            << " annotation_timestamp=" << annotation_timestamp
                            << " computed_token=" << verification->computed_token()
                            << " published_token=" << report.published_annotation_token
                            << " memo_retained=1 legacy_baseline_preserved=1 authority_mutated=0";
                    });
                }
                release_entry_display(state, entry);
                return false;
            }
        }
        if (lease_status != GpuPaintAuthorityProjectStatus::Ready) {
            // Cold imported Model paint has no runtime authority to lease. It
            // may use a display-only exact derivative, never demote an existing
            // Page/Store obligation or replace a handoff whose proof is pending.
            const bool cold_legacy = !page_native_value && !page_display_proof &&
                native_handoff == state.handoffs.end() &&
                lease_status == GpuPaintAuthorityProjectStatus::NotApplicable &&
                report.core_status == SurfacePaintAuthorityObligationStatus::NotApplicable &&
                report.published_annotation_token == 0u && !live_annotation.empty();
            if (cold_legacy) {
                if (thumbnail) return false; // Offscreen route requires a current exact GPU lease.
                // GLVolume calls again for inherited overlays after its source
                // pass. That second call must not cancel the cold exact cache.
                if (!complete_value_only || !canvas || !cache_admitted) return false;
                return render_cold_legacy_scene(state, entry, verification_key, gl_volume,
                    *object, *volume, *canvas, *plater, view_matrix, projection_matrix,
                    z_range, clipping_plane, complete_value_pending, retain_current_legacy_cache, test_body);
            }
            if (lease_status != GpuPaintAuthorityProjectStatus::NotApplicable) {
                log_failure_once(
                    entry, lease_status, report.core_status,
                    volume->id().id,
                    entry.staged ?
                        entry.staged_revision.commit_revision : 0u,
                    "registry_scene_lease_rejected");
            }
            // Stale/removed authority must never keep a model-sized derived GL
            // image alive. Releasing this cache is not an authority mutation;
            // the ordinary legacy baseline remains the complete visible path.
            // The second inherited-overlay call must preserve a verification
            // memo from the complete-value call. Its key is rechecked above.
            release_entry_display(state, entry);
            entry.key = GpuPaintAuthorityModelVolumeKey {};
            return false;
        }

        if (!cache_admitted) {
            // Only a fully published value may fall back to ordinary Model
            // rendering. Cache pressure must never acknowledge pending paint.
            if (report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired) {
                if (complete_value_pending) *complete_value_pending = true;
                request_scene_overlay_retry(*plater);
            }
            return false;
        }
        if (entry.cold_legacy_active) release_entry_display(state, entry);

        const bool inherited_value = !page_native_value && leased_store.store.hierarchy().default_state() ==
            SurfacePaintState::Inherited;
        if (inherited_value && (complete_value_only || report.core_status !=
                SurfacePaintAuthorityObligationStatus::PublicationRequired))
            return false;
        const SurfacePaintRevision revision = page_native_value ?
            page_display_proof->lease.baseline().revision : leased_store.store.revision();
        const SurfacePaintSparseStructuralIdentity identity =
            page_native_value ? page_display_proof->lease.published_identity() : leased_store.store.identity();
        const bool resource_identity_changed =
            !entry.resources.initialized ||
            entry.key.project_identity != leased_key.project_identity ||
            entry.key.object_id != leased_key.object_id ||
            entry.key.volume_id != leased_key.volume_id ||
            entry.key.mesh_hash != leased_key.mesh_hash ||
            entry.staged_source != authority_source ||
            entry.resources.source_facet_count != facet_count ||
            entry.resources.lightweight_overlay == inherited_value ||
            entry.resources.mesh_revision != revision.mesh_revision ||
            entry.resources.domain_revision != revision.domain_revision;

        bool indexed_source_handoff_adopted = false;
        int mesh_idx = -1;
        for (int volume_idx = 0; volume_idx <= gl_volume.volume_idx();
             ++volume_idx) {
            if (object->volumes[volume_idx] != nullptr &&
                object->volumes[volume_idx]->is_model_part())
                ++mesh_idx;
        }
        if (resource_identity_changed) {
            auto handoff_it = state.handoffs.find(volume->id().id);
            if (!inherited_value && !entry.resources.initialized &&
                handoff_it != state.handoffs.end()) {
                auto& handoff = handoff_it->second;
                const bool matching = !handoff.entering && !handoff.retiring &&
                    canvas != nullptr &&
                    compact_proof_matches(handoff.proof, *canvas, model, *object,
                        *volume, leased_key.mesh_hash, revision, identity) &&
                    (page_native_value ? handoff.page_display_proof == page_display_proof :
                        live_annotation_token == handoff.proof.annotation_token) &&
                    handoff.transfer.source_valid() &&
                    handoff.transfer.page_residency != nullptr;
                if (matching) {
                    const bool source_adopted =
                        gpu_paint_adopt_indexed_source(entry.resources,
                            handoff.transfer);
                    const bool page_adopted = source_adopted &&
                        gpu_paint_adopt_paged_residency(entry.resources,
                            handoff.transfer);
                    const bool display_adopted = page_adopted &&
                        (!handoff.transfer.has_compact_display() ||
                         gpu_paint_adopt_compact_display(entry.resources,
                            handoff.transfer));
                    if (display_adopted) {
                        indexed_source_handoff_adopted = true;
                        entry.staged_revision = revision;
                        entry.staged_identity = identity;
                        entry.staged_source = authority_source;
                        entry.staged = true;
                        entry.scene_hierarchy_owned = true;
                        entry.explicit_root_hash =
                            static_cast<uint64_t>(facet_count);
                        entry.explicit_root_count = facet_count;
                        entry.last_failure_signature = 0u;
                        entry.residency_retry_count = 0u;
                        entry.last_rendered_commit_revision =
                            std::numeric_limits<uint64_t>::max();
                        entry.context =
                            canvas->gpu_paint_gl_context_identity();
                        entry.page_display_proof = handoff.page_display_proof;
                        log_compact_transfer(page_native_value ? "page_native_adopted" :
                            "indexed_source_adopted", handoff);
                        if (retire_compact_handoff(handoff, canvas))
                            state.handoffs.erase(handoff_it);
                    } else if (source_adopted) {
                        // The three owners are adopted as one proof. If a
                        // later proof fails, drop the partial target owner
                        // before falling back to the complete initializer.
                        state.renderer.release_mesh_resources(entry.resources);
                    }
                }
            }
            if (!indexed_source_handoff_adopted) {
                if (inherited_value)
                    state.renderer.init_committed_scene_overlay_resources(
                        entry.resources, mesh_idx, facet_count,
                        revision.mesh_revision, revision.domain_revision);
                else
                    state.renderer.init_committed_scene_indexed_resources(
                        entry.resources, mesh_idx, volume->mesh(),
                        revision.mesh_revision, revision.domain_revision);
                entry.staged = false;
                entry.scene_hierarchy_owned = false;
                entry.explicit_root_hash = 0u;
                entry.explicit_root_count = 0u;
                entry.last_rendered_commit_revision =
                    std::numeric_limits<uint64_t>::max();
                entry.context = canvas ? canvas->gpu_paint_gl_context_identity() : nullptr;
            }
        }
        entry.key = leased_key;

        GpuPaintPersistentHierarchyGlView borrowed_hierarchy_view;
        // Complete replacement needs its own Page owner: passing a dormant
        // painter view to render_mesh marks it as a live working preview and
        // disables the compact tree even if scene preflight was Ready.
        const bool borrowed_hierarchy = inherited_value &&
            authority_source ==
                SceneOverlayAuthoritySource::ProjectRegistry &&
            dormant_paint_renderer != nullptr &&
            dormant_paint_renderer->
                borrow_gpu_paint_committed_scene_hierarchy_view(
                    volume->id().id, leased_key.mesh_hash, facet_count,
                    revision, identity, borrowed_hierarchy_view);
        if (borrowed_hierarchy && entry.scene_hierarchy_owned) {
            // The painter retained the exact full hierarchy after closing. Its
            // call-scoped view is safe to borrow on this same GUI/GL thread, so
            // retire the redundant scene-owned root table and page image while
            // keeping the small explicit-root geometry cache intact.
            gpu_paint_persistent_hierarchy_release(
                entry.resources.persistent_hierarchy);
            entry.scene_hierarchy_owned = false;
        }

        const bool store_changed = !entry.staged ||
            entry.staged_source != authority_source ||
            entry.staged_revision != revision ||
            entry.staged_identity != identity;
        const bool scene_hierarchy_stage_required =
            !borrowed_hierarchy &&
            (store_changed || !entry.scene_hierarchy_owned);
        if (page_native_value && (store_changed || scene_hierarchy_stage_required)) {
            // The native proof never manufactures a Store from preceding
            // annotations. If its move could not be adopted, retain the frame
            // barrier and let the close coordinator choose its safe fallback.
            request_scene_overlay_retry(*plater);
            return false;
        }
        if (store_changed || scene_hierarchy_stage_required) {
            // Complete Stores use the canonical receipt directly for Page
            // staging, and their geometry is the whole source mesh. Copying
            // every logical node here only spikes memory on painter exit.
            // Inherited overlays alone need the explicit-root snapshot.
            const bool snapshot_required = inherited_value;
            SurfacePaintHierarchySnapshot snapshot;
            if (snapshot_required)
                snapshot = leased_store.store.hierarchy().snapshot_assuming_canonical();
            else
                snapshot.default_state = leased_store.store.hierarchy().default_state();
            // A complete value must repaint implicit/default roots as well:
            // old legacy colors may otherwise survive an erase or replacement.
            const auto root_signature = inherited_value ? explicit_root_signature(snapshot) :
                std::make_pair(uint64_t(facet_count), facet_count);
            if ((snapshot_required && identity.explicit_node_count != snapshot.nodes.size()) ||
                (identity.explicit_node_count != 0u &&
                 root_signature.second == 0u)) {
                log_failure_once(
                    entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                    SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch,
                    volume->id().id, revision.commit_revision,
                    "invalid_explicit_root_snapshot");
                return false;
            }
            if (inherited_value && store_changed &&
                (resource_identity_changed ||
                 entry.explicit_root_hash != root_signature.first ||
                 entry.explicit_root_count != root_signature.second ||
                 (root_signature.second != 0u &&
                  (entry.resources.vertex_vbo == 0u ||
                   entry.resources.index_ibo == 0u)))) {
                if (!state.renderer.upload_committed_scene_overlay_geometry(
                        entry.resources, volume->mesh(), snapshot)) {
                    log_failure_once(
                        entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                        SurfacePaintAuthorityObligationStatus::AllocationFailure,
                        volume->id().id, revision.commit_revision,
                        "explicit_root_geometry_upload_failed");
                    return false;
                }
            }

            if (store_changed) {
                entry.staged_revision = revision;
                entry.staged_identity = identity;
                entry.staged_source = authority_source;
                entry.explicit_root_hash = root_signature.first;
                entry.explicit_root_count = root_signature.second;
                entry.staged = true;
                entry.last_failure_signature = 0u;
                entry.residency_retry_count = 0u;
            }

            if (scene_hierarchy_stage_required) {
                if (entry.residency_retry_count >= 8u)
                    return false;
                // This fallback is needed after reload or when the painter's
                // retained Phase-0 owner has been rebuilt. It consumes the
                // shallow registry lease and canonical structural snapshot;
                // neither the source annotation nor Store authority is touched.
                entry.scene_hierarchy_owned = false;
                GpuPaintStrokeMeshResources stage_source;
                stage_source.mesh_idx = mesh_idx;
                stage_source.mesh_revision = revision.mesh_revision;
                stage_source.domain_revision = revision.domain_revision;
                stage_source.source_facet_count = facet_count;
                stage_source.sparse_hierarchy_store = std::move(leased_store);
                if (!state.pipeline.stage_persistent_hierarchy_preview(
                        entry.resources, stage_source,
                        revision.commit_revision,
                        snapshot_required ? &snapshot : nullptr,
                        !inherited_value)) {
                    log_failure_once(
                        entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                        SurfacePaintAuthorityObligationStatus::AllocationFailure,
                        volume->id().id, revision.commit_revision,
                        "hierarchy_residency_stage_failed");
                    ++entry.residency_retry_count;
                    if (entry.residency_retry_count < 8u) {
                        request_scene_overlay_retry(*plater);
                        if (complete_value_pending != nullptr && complete_value_only)
                            *complete_value_pending = true;
                    }
                    return false;
                }
                entry.scene_hierarchy_owned = true;
                request_scene_overlay_retry(*plater);
            }
        }
        if (entry.explicit_root_count == 0u)
            return false;

        std::vector<ColorRGBA> palette = get_extruders_colors();
        int base_extruder_index = volume->extruder_id() > 0 ?
            volume->extruder_id() - 1 : 0;
        if (base_extruder_index < 0 ||
            static_cast<size_t>(base_extruder_index) >= palette.size())
            base_extruder_index = 0;
        if (!palette.empty()) {
            // TriangleSelectorPatch deliberately reserves palette[0] for the
            // volume's legacy/unpainted extruder and maps MaterialN directly to
            // palette[N]. Keep the ordinary-scene overlay byte-for-byte on the
            // same contract. Passing get_extruders_colors() directly shifted
            // every structural material down one slot (Material2/blue selected
            // palette[2]/orange after leaving the gizmo).
            const ColorRGBA legacy_base_color =
                palette[static_cast<size_t>(base_extruder_index)];
            // Keep only GPU material states, after resolving the base from the
            // complete runtime palette. Never compact intermediate IDs.
            palette.resize(std::min(palette.size(), size_t(kSurfacePaintMaterialCount)));
            palette.insert(palette.begin(), legacy_base_color);
            if (thumbnail) for (size_t material = 0u; material < palette.size(); ++material) {
                const size_t extruder = material ? material - 1u : size_t(base_extruder_index);
                palette[material].a(thumbnail->ban_light ? float(255u - std::min(size_t(255u), extruder)) / 255.0f : 1.0f);
                if (gl_volume.preserve_mmuseg_colors) palette[material].a(gl_volume.render_color.a());
            }
        }
        bool compact_expected = false;
        if (!inherited_value) {
            // A moved complete tree waits only for the new Page metadata and
            // semantic proof. Do not start a duplicate tree or raw fallback
            // while this exact same-context handoff is pending.
            const auto transfer = state.handoffs.find(volume->id().id);
            if (transfer != state.handoffs.end() && !transfer->second.entering) {
                auto& handoff = transfer->second;
                const bool matching = !handoff.retiring && canvas && compact_proof_matches(handoff.proof,
                    *canvas, model, *object, *volume, leased_key.mesh_hash, revision, identity) &&
                    (page_native_value ? handoff.page_display_proof == page_display_proof :
                        live_annotation_token == handoff.proof.annotation_token);
                const auto status = handoff.transfer.page_residency ?
                    handoff.transfer.page_residency->poll() :
                    (entry.resources.paged_store_residency ?
                        entry.resources.paged_store_residency->poll() :
                        GpuPaintPagedStoreResidencyStatus::Empty);
                if (matching && status == GpuPaintPagedStoreResidencyStatus::Pending) {
                    request_scene_overlay_retry(*plater);
                    if (complete_value_pending) *complete_value_pending = true;
                    return false;
                }
                const bool page_adopted = matching &&
                    status == GpuPaintPagedStoreResidencyStatus::Ready &&
                    (entry.resources.paged_store_residency != nullptr ||
                     gpu_paint_adopt_paged_residency(entry.resources,
                         handoff.transfer));
                const bool adopted = page_adopted &&
                    (!handoff.transfer.has_compact_display() ||
                     gpu_paint_adopt_compact_display(entry.resources,
                        handoff.transfer));
                log_compact_transfer(adopted ? "adopted" : "rejected", handoff);
                if (retire_compact_handoff(handoff, canvas)) state.handoffs.erase(transfer);
            }
            // The exact indexed scene image consists of source triangles,
            // root labels, and a fully uploaded compact Mixed-root tree. Do
            // not enter render_mesh while that tree is pending: its Page
            // fallback would stream the entire 8M-facet archive on each
            // camera frame, competing with the painter's reentry budget.
            const char* compact_reason = nullptr;
            const GpuPaintSceneCompactStatus compact =
                state.renderer.prepare_committed_scene_compact_display(
                    entry.resources, palette, false, &compact_reason);
            if (compact == GpuPaintSceneCompactStatus::Pending) {
                request_scene_overlay_retry(*plater);
                if (complete_value_pending != nullptr)
                    *complete_value_pending = true;
                return false;
            }
            compact_expected =
                compact == GpuPaintSceneCompactStatus::Ready &&
                entry.resources.paged_store_residency &&
                entry.resources.paged_store_residency->view()
                    .cow_parent_root_override_count != 0u;
            if (compact == GpuPaintSceneCompactStatus::Unsupported) {
                // An older driver or a genuine capacity limit can still use
                // the exact indexed Page path. It may be slower, but it does
                // not allocate an 80M-triangle legacy scene cache.
                if (entry.compact_fallback_revision != revision.commit_revision ||
                    entry.compact_fallback_reason != compact_reason) {
                    entry.compact_fallback_revision = revision.commit_revision;
                    entry.compact_fallback_reason = compact_reason;
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_scene_compact result=indexed_page_fallback"
                            << " volume_id=" << volume->id().id
                            << " commit_revision=" << revision.commit_revision
                            << " reason=" << (compact_reason ? compact_reason : "unknown")
                            << " exact_page_fallback=1";
                    });
                }
            }
        }

        GLShaderProgram* previous_shader = wxGetApp().get_current_shader();
        GLShaderProgram* overlay_shader = wxGetApp().get_shader("gpu_paint_gouraud");
        if (previous_shader == nullptr || overlay_shader == nullptr)
            return false;
        if (previous_shader != overlay_shader)
            previous_shader->stop_using();
        overlay_shader->start_using();
        struct ShaderRestoreGuard {
            GLShaderProgram* previous = nullptr;
            GLShaderProgram* overlay = nullptr;
            ~ShaderRestoreGuard()
            {
                if (overlay != nullptr)
                    overlay->stop_using();
                if (previous != nullptr)
                    previous->start_using();
            }
        } shader_restore {previous_shader, overlay_shader};
        struct ThumbnailStyleGuard {
            GLShaderProgram* overlay = nullptr;
            GLShaderProgram* body = nullptr;
            bool enabled = false;
            ~ThumbnailStyleGuard() {
                if (!enabled) return;
                for (auto* program : {overlay, body}) if (program) {
                    program->start_using();
                    program->set_uniform("gpu_paint_thumbnail_mode", 0);
                }
                if (overlay) overlay->start_using();
            }
        } thumbnail_style {overlay_shader, wxGetApp().get_shader("gpu_paint_source_body"), thumbnail != nullptr};
        if (thumbnail) {
            if (!thumbnail_style.body) return false;
            for (auto* program : {thumbnail_style.overlay, thumbnail_style.body}) {
                program->start_using();
                if (!thumbnail->apply_to(*program)) return false;
            }
            overlay_shader->start_using();
        }
        const uint64_t thumbnail_frame_before = canvas ? canvas->gpu_paint_scene_frame_serial() : 0u;
        const uint64_t thumbnail_complete_before = entry.page_display_proof ?
            entry.page_display_proof->complete_scene_frame_serial : 0u;

        const Transform3d world_matrix = thumbnail && thumbnail->assembly_world_matrix
            ? *thumbnail->assembly_world_matrix : gl_volume.world_matrix();
        overlay_shader->set_uniform("view_model_matrix",
                                    view_matrix * world_matrix);
        overlay_shader->set_uniform("projection_matrix", projection_matrix);
        overlay_shader->set_uniform("volume_world_matrix", world_matrix);
        const Matrix3d view_normal_matrix =
            view_matrix.matrix().block(0, 0, 3, 3) *
            world_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        overlay_shader->set_uniform("view_normal_matrix", view_normal_matrix);
        overlay_shader->set_uniform(
            "slope.volume_world_normal_matrix",
            static_cast<Matrix3f>(world_matrix.matrix()
                .block(0, 0, 3, 3).inverse().transpose().cast<float>()));
        overlay_shader->set_uniform("slope.actived", false);
        // The dedicated program is shared with the gizmo, but its transient
        // height guides must not leak into ordinary scene rendering.
        overlay_shader->set_uniform("gpu_height_preview_enabled", false);
        overlay_shader->set_uniform("slope.normal_z", -1.0f);
        overlay_shader->set_uniform("z_range", z_range);
        const std::array<float, 4> clipping_plane_f {{
            static_cast<float>(clipping_plane[0]),
            static_cast<float>(clipping_plane[1]),
            static_cast<float>(clipping_plane[2]),
            static_cast<float>(clipping_plane[3])
        }};
        overlay_shader->set_uniform("clipping_plane", clipping_plane_f);
        overlay_shader->set_uniform("uniform_color", gl_volume.render_color);

        const GpuPaintPersistentHierarchyGlView* hierarchy_view_override =
            borrowed_hierarchy ? &borrowed_hierarchy_view : nullptr;
        const GpuPaintIndexedBodyGuides indexed_body_guides {
            z_range, false, -1.0f,
            world_matrix.linear().inverse().transpose().cast<float>(),
            false
        };
        struct SceneFaceGuard {
            GLint front = GL_CCW;
            GLint cull = GL_BACK;
            explicit SceneFaceGuard(bool left_handed) {
                ::Slic3r::GUI::paint_compute::GetIntegerv(GL_FRONT_FACE, &front);
                ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CULL_FACE_MODE, &cull);
                if (left_handed) ::glFrontFace(GL_CW);
                ::glCullFace(GL_BACK);
            }
            ~SceneFaceGuard() {
                ::glFrontFace(GLenum(front));
                ::glCullFace(GLenum(cull));
            }
        } face_guard(world_matrix.linear().determinant() < 0.0);
        // A complete replacement cannot inherit the overlay assumption that
        // the legacy pass has already supplied depth. Isolate depth state just
        // like the painter's source-mesh path, including early-return cleanup.
        struct SceneDepthGuard {
            GLboolean enabled = GL_FALSE;
            GLboolean write = GL_FALSE;
            GLint function = GL_LESS;
            bool active = false;
            explicit SceneDepthGuard(bool complete) : active(complete) {
                if (!active) return;
                enabled = ::glIsEnabled(GL_DEPTH_TEST);
                ::glGetBooleanv(GL_DEPTH_WRITEMASK, &write);
                ::Slic3r::GUI::paint_compute::GetIntegerv(GL_DEPTH_FUNC, &function);
                ::glEnable(GL_DEPTH_TEST);
                ::glDepthMask(GL_TRUE);
                ::glDepthFunc(GL_LESS);
            }
            ~SceneDepthGuard() {
                if (!active) return;
                ::glDepthMask(write);
                ::glDepthFunc(function);
                if (!enabled) ::glDisable(GL_DEPTH_TEST);
            }
        } depth_guard(complete_value_only);
        struct OffscreenCacheScope {
            GpuPaintMeshResources& resources; bool previous;
            ~OffscreenCacheScope() { resources.canonical_frame_cache_scope_isolated = previous; }
        } offscreen_cache_scope {entry.resources, entry.resources.canonical_frame_cache_scope_isolated};
        if (thumbnail) entry.resources.canonical_frame_cache_scope_isolated = false;
        GpuPaintRenderBinding render_binding;
        const int actual_instance=gl_volume.instance_idx();
        if (Test::enable_test && !thumbnail && complete_value_only && page_native_value && canvas && page_display_proof &&
            actual_instance>=0 && size_t(actual_instance)<object->instances.size() && object->instances[actual_instance]) {
            render_binding.canvas=uint64_t(reinterpret_cast<uintptr_t>(canvas));
            render_binding.context=uint64_t(reinterpret_cast<uintptr_t>(canvas->gpu_paint_gl_context_identity()));
            render_binding.project=model.id().id; render_binding.object=object->id().id;
            render_binding.volume=volume->id().id; render_binding.geometry_id=gl_volume.geometry_id.first;
            render_binding.geometry_owner=uint64_t(reinterpret_cast<uintptr_t>(volume->mesh_ptr().get()));
            render_binding.facets=volume->mesh().facets_count(); render_binding.vertices=volume->mesh().its.vertices.size();
            render_binding.instance=actual_instance; render_binding.instance_id=object->instances[actual_instance]->id().id;
            render_binding.annotation_id=live_annotation.id().id;
            render_binding.live_annotation_timestamp=live_annotation.timestamp();
            render_binding.published_annotation_timestamp=page_display_proof->lease.published_annotation_timestamp();
            render_binding.page=gpu_paint_render_page_scalars(page_display_proof->lease.baseline(),
                page_display_proof->mesh_hash,page_display_proof->lease.published_annotation_token());
            render_binding.page_route=page_route==GpuPaintPageDisplayLeaseRoute::PublishedPage ?
                GpuPaintRenderPageRoute::Published : GpuPaintRenderPageRoute::Pending;
            // The selected local proof passed the target/geometry/annotation lease gate above.
            render_binding.lease_current=page_display_proof->lease.current_value_matches() &&
                (page_route==GpuPaintPageDisplayLeaseRoute::PendingPage ||
                 live_annotation.timestamp()==page_display_proof->lease.published_annotation_timestamp());
        }
        const bool rendered = !palette.empty() && state.renderer.render_mesh(
            entry.resources, palette, world_matrix, view_matrix,
            projection_matrix, clipping_plane_f, false,
            RenderBackend::SparsePreview,
            PaintProfiling::gpu_paint_sparse_preview_display_aa_enabled(),
            false, 0u, hierarchy_view_override, false, 0u, inherited_value,
            nullptr, false, false, nullptr, false,
            inherited_value ? nullptr : &indexed_body_guides, false,
            render_binding.valid() ? &render_binding : nullptr, test_body ? &test_body->n1_render : nullptr);

        if (rendered && compact_expected &&
            !entry.resources.last_render_compact_display) {
            log_failure_once(
                entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch,
                volume->id().id, revision.commit_revision,
                "scene_compact_preflight_draw_mismatch");
            if (page_native_value) {
                request_scene_overlay_retry(*plater);
                return false;
            }
        }
        if (!rendered) {
            log_failure_once(
                entry, GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch,
                volume->id().id, revision.commit_revision,
                "hierarchy_residency_not_ready");
            // Publication fences are polled without waiting. A handful of
            // extra frames is sufficient for normal residency promotion;
            // bounding retries prevents a persistent driver/query fault from
            // turning the otherwise idle scene into a redraw loop.
            const bool paged_pending = entry.resources.paged_store_residency &&
                entry.resources.paged_store_residency->status() ==
                    GpuPaintPagedStoreResidencyStatus::Pending;
            if (paged_pending || entry.residency_retry_count < 8u) {
                // A live CPU index/fence is progress, not a failed retry. Large
                // immutable snapshots may need more than eight display frames.
                if (!paged_pending) ++entry.residency_retry_count;
                request_scene_overlay_retry(*plater);
                if (complete_value_pending != nullptr && complete_value_only)
                    *complete_value_pending = true;
            }
            return false;
        }
        // A successful draw may still be the temporary uniform source body.
        // It owns depth, but cannot certify that the scene's paint is visible.
        if (complete_value_only && entry.resources.last_render_provisional) {
            if (complete_value_pending != nullptr) *complete_value_pending = true;
            request_scene_overlay_retry(*plater);
            return thumbnail == nullptr;
        }
        page_handoff_frame_complete = page_native_value && complete_value_only &&
            !entry.resources.last_render_provisional;
        if (!thumbnail && page_handoff_frame_complete && entry.page_display_proof && canvas)
            entry.page_display_proof->complete_scene_frame_serial = canvas->gpu_paint_scene_frame_serial();
        if (test_body && !thumbnail && rendered && !page_handoff_frame_complete) {
            test_body->route = "inherited_overlay_unavailable"; test_body->complete = false;
        }
        if (test_body && !thumbnail && page_handoff_frame_complete && page_display_proof) {
            const auto& value = page_display_proof->lease.baseline();
            const auto& semantic = value.semantic_identity;
            test_body->route = "page_complete";
            test_body->complete = test_body->full_range = test_body->initialized = true;
            test_body->accepted_page = true;
            test_body->n1_binding = render_binding;
            test_body->compact_display = entry.resources.last_render_compact_display;
            test_body->page_route = page_route == GpuPaintPageDisplayLeaseRoute::PublishedPage ?
                "published_page" : "pending_page";
            test_body->page = {{value.revision.mesh_revision, value.revision.domain_revision,
                value.revision.commit_revision, value.revision.stroke_id, value.root_count,
                uint64_t(value.default_state), semantic.version, semantic.root_count,
                semantic.chunk_roots, semantic.visible_hash, semantic.structure_hash,
                semantic.logical_node_count, page_display_proof->mesh_hash,
                page_display_proof->lease.published_annotation_token(), 0u, value.version}};
        }
        entry.last_failure_signature = 0u;
        entry.residency_retry_count = 0u;
        const bool publication_pending = report.core_status ==
            SurfacePaintAuthorityObligationStatus::PublicationRequired;
        if (!thumbnail && (entry.last_rendered_commit_revision != revision.commit_revision ||
            entry.last_rendered_publication_pending != publication_pending)) {
            entry.last_rendered_commit_revision = revision.commit_revision;
            entry.last_rendered_publication_pending = publication_pending;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_scene_overlay"
                    << " result=rendered"
                    << " volume_id=" << volume->id().id
                    << " mesh_idx=" << mesh_idx
                    << " source_facets=" << facet_count
                    << " commit_revision=" << revision.commit_revision
                    << " visible_hash=" << identity.visible_hash
                    << " explicit_nodes=" << identity.explicit_node_count
                    << " explicit_root_count=" << entry.explicit_root_count
                    << " complete_depth_isolated=" << PaintProfiling::bool_flag(depth_guard.active)
                    << " incoming_depth_test=" << unsigned(depth_guard.enabled)
                    << " incoming_depth_write=" << unsigned(depth_guard.write)
                    << " incoming_depth_func=" << depth_guard.function
                    << " scene_z_min=" << z_range[0] << " scene_z_max=" << z_range[1]
                    << " scene_clip_z=" << clipping_plane[2] << " scene_clip_w=" << clipping_plane[3]
                    << " compact_display=" << PaintProfiling::bool_flag(entry.resources.last_render_compact_display)
                    << " page_authority_display=" << PaintProfiling::bool_flag(page_native_value)
                    << " page_published_display=" << PaintProfiling::bool_flag(
                           page_route == GpuPaintPageDisplayLeaseRoute::PublishedPage)
                    << " scene_frame_serial=" << (canvas ? canvas->gpu_paint_scene_frame_serial() : 0u)
                    << " page_frame_draw_verified=" << PaintProfiling::bool_flag(page_handoff_frame_complete)
                    << " legacy_geometry_bypassed=" << PaintProfiling::bool_flag(complete_value_only)
                    << " publication_pending=" << PaintProfiling::bool_flag(report.core_status ==
                           SurfacePaintAuthorityObligationStatus::PublicationRequired)
                    << " replacement_mode="
                    << (inherited_value ? "inherited_overlay" : "complete_value")
                    << " borrowed_committed_cow="
                    << PaintProfiling::bool_flag(
                           borrowed_hierarchy && borrowed_hierarchy_view.cow_override)
                    << " palette_contract=legacy_base_plus_materials"
                    << " base_extruder_index=" << base_extruder_index
                    << " palette_entries=" << palette.size()
                    << " hierarchy_residency="
                    << (borrowed_hierarchy ?
                        "borrowed_painter" : "scene_cache")
                    << " authority_source="
                    << scene_overlay_authority_source_name(authority_source)
                    << " duplicate_root_table_avoided="
                    << PaintProfiling::bool_flag(borrowed_hierarchy)
                    << " source_body_indexed="
                    << PaintProfiling::bool_flag(
                           entry.resources.lightweight_overlay)
                    << " archive_only_scene_roots="
                    << PaintProfiling::bool_flag(
                           entry.resources.scene_archive_only_roots)
                    << " compact_display_active="
                    << PaintProfiling::bool_flag(
                           entry.resources.last_render_compact_display)
                    << " overlay_vertex_bytes="
                    << entry.resources.overlay_vertex_bytes
                    << " legacy_baseline_preserved="
                    << PaintProfiling::bool_flag(inherited_value)
                    << " cpu_full_materialization=0"
                    << " authority_mutated=0";
            });
        }
        if (thumbnail) {
            if (inherited_value || (complete_value_pending && *complete_value_pending) ||
                entry.resources.last_render_provisional) return false;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_thumbnail_native result=ready"
                    << " mode=" << (thumbnail->ban_light ? "ban_light" : "lit")
                    << " volume_id=" << volume->id().id << " source_facets=" << facet_count
                    << " commit_revision=" << revision.commit_revision
                    << " annotation_timestamp=" << live_annotation.timestamp()
                    << " annotation_token=" << (entry.page_display_proof ?
                        entry.page_display_proof->lease.published_annotation_token() : live_annotation_token)
                    << " canvas=" << reinterpret_cast<uintptr_t>(canvas)
                    << " context=" << reinterpret_cast<uintptr_t>(canvas ? canvas->gpu_paint_gl_context_identity() : nullptr)
                    << " scene_frame_serial_before=" << thumbnail_frame_before
                    << " scene_frame_serial_after=" << (canvas ? canvas->gpu_paint_scene_frame_serial() : 0u)
                    << " complete_scene_frame_serial_before=" << thumbnail_complete_before
                    << " complete_scene_frame_serial_after=" << (entry.page_display_proof ? entry.page_display_proof->complete_scene_frame_serial : 0u)
                    << " source_body_indexed=" << bool(entry.resources.lightweight_overlay)
                    << " compact_display=" << bool(entry.resources.last_render_compact_display)
                    << " native_required=1 complete=1 pending=0 provisional=0 offscreen=1 scene_ack_written=0 cpu_full_materialization=0";
            });
        }
        return !inherited_value;
    } catch (...) {
        // Scene rendering is a derived consumer. Any allocation/GL setup error
        // simply leaves the ordinary legacy baseline in place; authority and
        // model annotation are deliberately outside this function's reach.
    }
    return false;
}

} // namespace Slic3r::GUI
