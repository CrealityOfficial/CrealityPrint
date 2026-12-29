#ifndef slic3r_GUI_GpuPaintCompactSceneHandoffPolicy_hpp_
#define slic3r_GUI_GpuPaintCompactSceneHandoffPolicy_hpp_

#include "PageDisplayLeaseState.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

#include <algorithm>
#include <memory>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {

inline bool gpu_paint_scene_geometry_owner_matches(
    const std::weak_ptr<const TriangleMesh>& retained,
    const std::shared_ptr<const TriangleMesh>& current) noexcept
{
    const auto geometry = retained.lock();
    return geometry && current && geometry == current &&
        !geometry.owner_before(current) && !current.owner_before(geometry);
}

// A transient same-context observation. It owns no GL names or Page payload.
struct GpuPaintCompactSceneHandoffScope {
    GpuPaintAuthorityModelVolumeKey key;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity store_identity;
    uint64_t annotation_token = 0u;
    std::weak_ptr<const TriangleMesh> geometry;
    const void* canvas = nullptr;
    const void* context = nullptr;
};

// A repeated Store close must retain an already-staged exact native Page.
// Source buffers may already have moved, so qualification comes from the
// retained Page lease and a fresh exact Published Registry/Model receipt.
// transfer_complete observes only the retained GL/display completeness; it
// never substitutes for the immutable source and publication proof below.
inline bool gpu_paint_native_scene_handoff_reusable(
    const GpuPaintCompactSceneHandoffScope& existing,
    const GpuPaintCompactSceneHandoffScope& requested,
    const GpuPaintPageDisplayLeaseState& lease,
    const GpuPaintAuthorityProjectRegistry& registry,
    const Model& model, const ModelObject& object, const ModelVolume& volume,
    bool outgoing, bool not_retiring, bool transfer_complete) noexcept
{
    try {
        const auto same_key = [](const auto& a, const auto& b) {
            return a.bridge_version == b.bridge_version && a.project_identity == b.project_identity &&
                a.object_id == b.object_id && a.volume_id == b.volume_id &&
                a.annotation_target == b.annotation_target && a.mesh_hash == b.mesh_hash;
        };
        const auto& key = requested.key;
        const auto geometry = volume.mesh_ptr();
        if (!outgoing || !not_retiring || !transfer_complete || !registry.on_owner_thread() ||
            key.bridge_version != kGpuPaintAuthorityProjectRegistryVersion ||
            key.annotation_target != SurfacePaintAnnotationTarget::MmuSegmentation ||
            key.project_identity != model.id().id || key.object_id != object.id().id ||
            key.volume_id != volume.id().id || key.mesh_hash == 0u || !volume.is_model_part() ||
            std::find(model.objects.begin(), model.objects.end(), &object) == model.objects.end() ||
            std::find(object.volumes.begin(), object.volumes.end(), &volume) == object.volumes.end() ||
            !same_key(existing.key, key) || !same_key(lease.key(), key) ||
            !requested.canvas || requested.canvas != existing.canvas ||
            !requested.context || requested.context != existing.context ||
            !gpu_paint_scene_geometry_owner_matches(existing.geometry, geometry) ||
            !gpu_paint_scene_geometry_owner_matches(requested.geometry, geometry) ||
            requested.revision != existing.revision || requested.store_identity != existing.store_identity ||
            requested.annotation_token == 0u || requested.annotation_token != existing.annotation_token ||
            lease.route() != GpuPaintPageDisplayLeaseRoute::PublishedPage || !lease.current_value_matches() ||
            lease.baseline().revision != requested.revision || !lease.baseline().page_authority ||
            lease.baseline().root_count != volume.mesh().facets_count() ||
            lease.baseline().default_state != SurfacePaintState::Unpainted ||
            lease.published_identity() != requested.store_identity ||
            lease.published_annotation_token() != requested.annotation_token)
            return false;
        GpuPaintAuthorityCompatibilityReceipt receipt;
        GpuPaintAuthorityProjectReport report;
        const uint64_t timestamp = volume.surface_paint_annotation(key.annotation_target).timestamp();
        return lease.lease_current(registry, key, timestamp, receipt, report) == GpuPaintAuthorityProjectStatus::Ready &&
            receipt.source_revision == requested.revision && receipt.store_identity == requested.store_identity &&
            receipt.annotation_token == requested.annotation_token && timestamp != 0u &&
            timestamp == volume.surface_paint_annotation(key.annotation_target).timestamp();
    } catch (...) { return false; }
}

// Context/source admission and any map allocation precede this operation.
// Prepare is failure-atomic for its source. Until it succeeds, the old owner is
// untouched. The no-throw swap installs the complete replacement and leaves the
// old names in the private owner for retirement in their original context.
template<class Owner, class Prepare>
bool gpu_paint_prepare_and_swap_compact_scene_handoff(
    Owner& existing, Owner& private_candidate, Prepare&& prepare)
    noexcept(noexcept(std::forward<Prepare>(prepare)(private_candidate)))
{
    static_assert(std::is_nothrow_swappable_v<Owner>, "Handoff publication must not throw");
    if (&existing == &private_candidate || !std::forward<Prepare>(prepare)(private_candidate)) return false;
    using std::swap;
    swap(existing, private_candidate);
    return true;
}

} // namespace Slic3r::GUI
#endif
