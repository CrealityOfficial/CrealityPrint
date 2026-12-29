#ifndef slic3r_GUI_GpuPaintPageCompatibilityHandoffPolicy_hpp_
#define slic3r_GUI_GpuPaintPageCompatibilityHandoffPolicy_hpp_

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

namespace Slic3r::GUI {

enum class GpuPaintProjectPageState : uint8_t { NotRequired = 0, Pending, Ready, Failed, Superseded };

// All four annotations share the packed selector encoding. Inherited Pages
// still need composition with the volume's legacy annotation.
inline bool gpu_paint_page_final_eligible(const GpuPaintCanonicalPageBaseline& page) noexcept
{
    return page.valid() && page.page_authority && page.receipt &&
           page.default_state != SurfacePaintState::Inherited;
}

inline bool gpu_paint_page_final_projection_fallback(GpuPaintPageMaterializationFailure failure) noexcept
{
    using Failure = GpuPaintPageMaterializationFailure;
    return failure == Failure::RootScratchLimit || failure == Failure::HostMemory ||
           failure == Failure::Allocation;
}

// A transient observation, never a new authority receipt or a retained model mirror.
struct GpuPaintPageCompatibilityApplicationScope {
    GpuPaintAuthorityModelVolumeKey key;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    std::shared_ptr<const TriangleMesh> mesh;
    uint64_t annotation_timestamp = 0u;
    size_t snapshot_time = 0u;
};

inline bool gpu_paint_same_compatibility_page_baseline(
    const GpuPaintCanonicalPageBaseline& a, const GpuPaintCanonicalPageBaseline& b) noexcept
{
    return a.valid() && b.valid() && a.version == b.version && a.revision == b.revision &&
        a.semantic_identity == b.semantic_identity &&
        a.compatibility_identity_available == b.compatibility_identity_available &&
        (!a.compatibility_identity_available || a.compatibility_identity == b.compatibility_identity) &&
        a.cpu_store_fallback_available == b.cpu_store_fallback_available &&
        a.archive == b.archive && a.receipt == b.receipt && a.canonical_source == b.canonical_source &&
        a.root_count == b.root_count && a.default_state == b.default_state &&
        a.page_authority == b.page_authority;
}

// Storage-only migration is accepted solely through the owner's verified
// receipt/origin rebind. Semantic scalars alone never identify the same value.
inline bool gpu_paint_compatibility_page_value_matches(
    const GpuPaintCanonicalPageBaseline& retained,
    const GpuPaintCanonicalPageBaseline& current,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner) noexcept
{
    if (gpu_paint_same_compatibility_page_baseline(retained, current)) return true;
    return owner && gpu_paint_same_compatibility_page_baseline(
        owner->rebound_cold_page_baseline(retained), current);
}

inline bool gpu_paint_page_compatibility_scope_is_current(
    const GpuPaintPageCompatibilityApplicationScope& scope, const Model& model,
    size_t current_snapshot_time, bool require_page_authority = true) noexcept
{
    if (scope.key.bridge_version != kGpuPaintAuthorityProjectRegistryVersion ||
        scope.key.project_identity != model.id().id ||
        scope.key.object_id == kGpuPaintAuthorityInvalidObjectId ||
        scope.key.volume_id == kSurfacePaintAuthorityInvalidVolumeId ||
        scope.key.mesh_hash == 0u || !surface_paint_annotation_target_valid(scope.key.annotation_target) ||
        scope.snapshot_time != current_snapshot_time || scope.annotation_timestamp == 0u ||
        !scope.mesh || !scope.owner || scope.owner->page_authority_circuit_broken() ||
        (require_page_authority && (!scope.owner->page_authority_active() || !scope.baseline.page_authority)) ||
        !gpu_paint_same_compatibility_page_baseline(scope.baseline, scope.owner->current_page_baseline()) ||
        scope.baseline.root_count != scope.mesh->facets_count())
        return false;
    for (const ModelObject* object : model.objects) {
        if (!object || object->id().id != scope.key.object_id) continue;
        for (const ModelVolume* volume : object->volumes) {
            if (volume && volume->id().id == scope.key.volume_id)
                return volume->is_model_part() && volume->mesh_ptr() == scope.mesh &&
                    !volume->mesh_ptr().owner_before(scope.mesh) &&
                    !scope.mesh.owner_before(volume->mesh_ptr()) &&
                    volume->surface_paint_annotation(scope.key.annotation_target).timestamp() == scope.annotation_timestamp;
        }
        return false;
    }
    return false;
}

enum class GpuPaintPageCompatibilityHandoffKind : uint8_t {
    Rejected = 0, Register, KeepExisting, RearmFailed
};

namespace page_compatibility_detail {

inline bool terminal_scope_is_current(
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope& previous,
    GpuPaintProjectPageState previous_state, const Model& live_model,
    size_t live_snapshot_time) noexcept
{
    if ((previous_state != GpuPaintProjectPageState::Failed &&
         previous_state != GpuPaintProjectPageState::Superseded) ||
        !previous.baseline.valid() || !previous.baseline.page_authority ||
        !gpu_paint_page_compatibility_scope_is_current(requested, live_model, live_snapshot_time))
        return false;
    const auto& a = previous.key;
    const auto& b = requested.key;
    return a.bridge_version == b.bridge_version &&
        a.project_identity == b.project_identity && a.object_id == b.object_id &&
        a.volume_id == b.volume_id && a.annotation_target == b.annotation_target &&
        a.mesh_hash == b.mesh_hash && previous.owner == requested.owner &&
        !previous.owner.owner_before(requested.owner) && !requested.owner.owner_before(previous.owner) &&
        previous.mesh == requested.mesh && !previous.mesh.owner_before(requested.mesh) &&
        !requested.mesh.owner_before(previous.mesh);
}

} // namespace page_compatibility_detail

// This only admits preparation for a different current Page. The caller must
// prove the Store projection by its shared CPU owner or sealed Page witness;
// the old coordinator obligation remains retained and still blocks consumers.
inline bool gpu_paint_page_compatibility_superseded_preparation_allowed(
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope& previous,
    GpuPaintProjectPageState previous_state, const Model& live_model,
    size_t live_snapshot_time, bool store_projection_proven) noexcept
{
    return store_projection_proven && page_compatibility_detail::terminal_scope_is_current(
        requested, previous, previous_state, live_model, live_snapshot_time) &&
        !gpu_paint_compatibility_page_value_matches(previous.baseline, requested.baseline, requested.owner);
}

// Preparation or an observed candidate never discharges an obligation. The
// proof here must come from completed Bridge/Registry publication and a fresh
// PublishedRegistry lease for the live Model token and this exact Page owner.
// A same-value durable reentry can satisfy the retained terminal obligation.
inline bool gpu_paint_page_compatibility_terminal_retirement_allowed(
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope& previous,
    GpuPaintProjectPageState previous_state, const Model& live_model,
    size_t live_snapshot_time, bool current_publication_proven) noexcept
{
    return current_publication_proven && page_compatibility_detail::terminal_scope_is_current(
        requested, previous, previous_state, live_model, live_snapshot_time);
}

struct GpuPaintPageCompatibilityHandoffDecision {
    GpuPaintPageCompatibilityHandoffKind kind = GpuPaintPageCompatibilityHandoffKind::Rejected;
    bool invalidate_actions = false;
};

// Only an explicit handoff calls this policy. A timer/poll never refreshes a
// failed application's epoch. Publication still independently checks the epoch,
// exact Page, mesh, annotation and the complete presented Scene frame.
inline GpuPaintPageCompatibilityHandoffDecision gpu_paint_page_compatibility_handoff_decision(
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope* previous,
    GpuPaintProjectPageState previous_state, const Model& live_model,
    size_t live_snapshot_time) noexcept
{
    if (!gpu_paint_page_compatibility_scope_is_current(requested, live_model, live_snapshot_time))
        return {};
    if (!previous) return {GpuPaintPageCompatibilityHandoffKind::Register, true};
    const auto& a = previous->key;
    const auto& b = requested.key;
    if (previous->mesh == requested.mesh && a.mesh_hash != b.mesh_hash) return {};
    const bool same_value = a.bridge_version == b.bridge_version &&
        a.project_identity == b.project_identity && a.object_id == b.object_id &&
        a.volume_id == b.volume_id && a.annotation_target == b.annotation_target && a.mesh_hash == b.mesh_hash &&
        previous->owner == requested.owner && previous->mesh == requested.mesh &&
        gpu_paint_compatibility_page_value_matches(previous->baseline, requested.baseline, requested.owner);
    if (!same_value) return {GpuPaintPageCompatibilityHandoffKind::Register, true};
    // A new observed annotation is an external mutation, not permission to
    // overwrite it with a retained Page from the failed close.
    if (previous->annotation_timestamp != requested.annotation_timestamp) return {};
    if (previous_state == GpuPaintProjectPageState::Pending || previous_state == GpuPaintProjectPageState::Ready) {
        // A ready candidate is privately bound to its exact physical receipt.
        // A verified cold representation needs a fresh entry/candidate instead
        // of retaining the preceding tuple and later failing publication.
        if (!gpu_paint_same_compatibility_page_baseline(previous->baseline, requested.baseline))
            return {GpuPaintPageCompatibilityHandoffKind::Register, true};
        return {GpuPaintPageCompatibilityHandoffKind::KeepExisting,
            previous->snapshot_time != requested.snapshot_time};
    }
    if (previous_state == GpuPaintProjectPageState::Failed)
        return {GpuPaintPageCompatibilityHandoffKind::RearmFailed, true};
    return {};
}

// This is a transfer back to the existing active-painter close barrier, never
// permission for an idle project poll or an Off gizmo to forget a Page value.
inline bool gpu_paint_page_compatibility_local_close_takeover_allowed(
    const GpuPaintPageCompatibilityApplicationScope& requested,
    const GpuPaintPageCompatibilityApplicationScope* previous,
    GpuPaintProjectPageState previous_state, const Model& live_model,
    size_t live_snapshot_time, bool local_painter_on,
    uint64_t selected_object_id) noexcept
{
    if (!local_painter_on || selected_object_id != requested.key.object_id ||
        !gpu_paint_page_compatibility_scope_is_current(requested, live_model, live_snapshot_time, previous != nullptr))
        return false;
    // With no project obligation, an exact retained implicit-default or Store
    // origin remains a legitimate local-close source after Undo. It cannot
    // discharge an existing Failed Page entry or grant native Page authority.
    if (!previous) return previous_state == GpuPaintProjectPageState::NotRequired;
    return previous_state == GpuPaintProjectPageState::Failed &&
        gpu_paint_page_compatibility_handoff_decision(requested, previous,
            previous_state, live_model, live_snapshot_time).kind ==
                GpuPaintPageCompatibilityHandoffKind::RearmFailed;
}

} // namespace Slic3r::GUI
#endif
