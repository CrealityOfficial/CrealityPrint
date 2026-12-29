#ifndef slic3r_GUI_GpuPaintPageDisplayLeaseState_hpp_
#define slic3r_GUI_GpuPaintPageDisplayLeaseState_hpp_

#include "../Authority/AuthorityProjectRegistry.hpp"

#include <cstdint>
#include <memory>
#include <utility>

namespace Slic3r::GUI {

enum class GpuPaintPageDisplayLeaseRoute : uint8_t {
    None = 0,
    PendingPage,
    PublishedPage
};

// CPU-only lifecycle of the Page already owned by a scene display. Geometry,
// canvas/context and actual complete-frame evidence remain renderer gates.
// Publication changes the annotation fence, never the Page owner or its route
// into a CPU Store. The renderer and regression tests use this same transition.
class GpuPaintPageDisplayLeaseState {
public:
    static bool same_baseline(const GpuPaintCanonicalPageBaseline& left,
        const GpuPaintCanonicalPageBaseline& right) noexcept
    {
        return left.valid() && right.valid() && left.version == right.version &&
            left.revision == right.revision && left.semantic_identity == right.semantic_identity &&
            left.compatibility_identity_available == right.compatibility_identity_available &&
            (!left.compatibility_identity_available || left.compatibility_identity == right.compatibility_identity) &&
            left.receipt == right.receipt && left.archive == right.archive &&
            left.canonical_source == right.canonical_source && left.root_count == right.root_count &&
            left.default_state == right.default_state && left.page_authority == right.page_authority;
    }

    bool bind_pending(const GpuPaintAuthorityModelVolumeKey& key,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
        const GpuPaintCanonicalPageBaseline& baseline,
        uint64_t preceding_annotation_timestamp) noexcept
    {
        if (!scope_valid(key) || !owner || !owner->page_authority_active() ||
            !baseline.page_authority || preceding_annotation_timestamp == 0u ||
            !same_baseline(baseline, owner->current_page_baseline()))
            return false;
        m_key = key;
        m_owner = owner;
        m_baseline = baseline;
        m_preceding_annotation_timestamp = preceding_annotation_timestamp;
        m_published_annotation_timestamp = 0u;
        m_published_annotation_token = 0u;
        m_published_identity = {};
        return true;
    }

    GpuPaintPageDisplayLeaseRoute route() const noexcept
    {
        if (!m_owner)
            return GpuPaintPageDisplayLeaseRoute::None;
        return m_published_annotation_token != 0u ?
            GpuPaintPageDisplayLeaseRoute::PublishedPage : GpuPaintPageDisplayLeaseRoute::PendingPage;
    }
    bool handoff_pending() const noexcept
    {
        return route() == GpuPaintPageDisplayLeaseRoute::PendingPage;
    }
    bool current_value_matches() const noexcept
    {
        return m_owner && m_owner->page_authority_active() &&
            same_baseline(m_baseline, m_owner->current_page_baseline());
    }

    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner() const noexcept { return m_owner; }
    const GpuPaintCanonicalPageBaseline& baseline() const noexcept { return m_baseline; }
    const GpuPaintAuthorityModelVolumeKey& key() const noexcept { return m_key; }
    const SurfacePaintSparseStructuralIdentity& published_identity() const noexcept { return m_published_identity; }
    uint64_t published_annotation_timestamp() const noexcept { return m_published_annotation_timestamp; }
    uint64_t published_annotation_token() const noexcept { return m_published_annotation_token; }

    GpuPaintAuthorityProjectStatus promote(const GpuPaintAuthorityProjectRegistry& registry,
        const GpuPaintAuthorityModelVolumeKey& key,
        const GpuPaintCanonicalPageBaseline& expected_baseline,
        uint64_t published_annotation_timestamp, uint64_t annotation_token,
        const SurfacePaintSparseStructuralIdentity& identity,
        GpuPaintAuthorityProjectReport& out_report)
    {
        if (!registry.on_owner_thread())
            return finish(key, GpuPaintAuthorityProjectStatus::WrongThread,
                SurfacePaintAuthorityObligationStatus::InvalidInput, out_report);
        if (!m_owner || !same_key(key, m_key) || published_annotation_timestamp == 0u ||
            annotation_token == 0u || !same_baseline(expected_baseline, m_baseline))
            return finish(key, GpuPaintAuthorityProjectStatus::InvalidInput,
                SurfacePaintAuthorityObligationStatus::InvalidInput, out_report);
        GpuPaintAuthorityCompatibilityReceipt receipt;
        const auto status = registry.lease_canonical_page_for_scene_render(
            key, m_owner, m_baseline, annotation_token, receipt, out_report);
        if (status != GpuPaintAuthorityProjectStatus::Ready)
            return status;
        if (receipt.store_identity != identity)
            return finish(key, GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch, out_report);
        // All failure paths precede these scalar assignments. Keep the exact
        // owner and baseline that own the already adopted Page/GL display.
        m_published_annotation_timestamp = published_annotation_timestamp;
        m_published_annotation_token = annotation_token;
        m_published_identity = identity;
        return status;
    }

    // A Pending Page is fenced against changes to its preceding annotation;
    // a Published Page additionally needs the exact current registry receipt.
    // Outputs remain untouched on rejection and on the PendingPage route.
    GpuPaintAuthorityProjectStatus lease_current(const GpuPaintAuthorityProjectRegistry& registry,
        const GpuPaintAuthorityModelVolumeKey& key, uint64_t live_annotation_timestamp,
        GpuPaintAuthorityCompatibilityReceipt& out_receipt,
        GpuPaintAuthorityProjectReport& out_report) const
    {
        if (!registry.on_owner_thread())
            return finish(key, GpuPaintAuthorityProjectStatus::WrongThread,
                SurfacePaintAuthorityObligationStatus::InvalidInput, out_report);
        if (!m_owner || !same_key(key, m_key))
            return finish(key, GpuPaintAuthorityProjectStatus::InvalidInput,
                SurfacePaintAuthorityObligationStatus::InvalidInput, out_report);
        const uint64_t expected_timestamp = handoff_pending() ?
            m_preceding_annotation_timestamp : m_published_annotation_timestamp;
        if (live_annotation_timestamp == 0u || live_annotation_timestamp != expected_timestamp)
            return finish(key, GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::AnnotationMismatch, out_report);
        if (handoff_pending()) {
            if (!current_value_matches())
                return finish(key, GpuPaintAuthorityProjectStatus::CoreRejected,
                    SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch, out_report);
            return finish(key, GpuPaintAuthorityProjectStatus::Ready,
                SurfacePaintAuthorityObligationStatus::PublicationRequired, out_report);
        }
        GpuPaintAuthorityCompatibilityReceipt receipt;
        const auto status = registry.lease_canonical_page_for_scene_render(
            key, m_owner, m_baseline, m_published_annotation_token, receipt, out_report);
        if (status != GpuPaintAuthorityProjectStatus::Ready)
            return status;
        if (receipt.store_identity != m_published_identity)
            return finish(key, GpuPaintAuthorityProjectStatus::CoreRejected,
                SurfacePaintAuthorityObligationStatus::StoreIdentityMismatch, out_report);
        out_receipt = std::move(receipt);
        return status;
    }

private:
    static bool scope_valid(const GpuPaintAuthorityModelVolumeKey& key) noexcept
    {
        return key.bridge_version == kGpuPaintAuthorityProjectRegistryVersion &&
            surface_paint_annotation_target_valid(key.annotation_target) &&
            key.project_identity != kGpuPaintAuthorityInvalidProjectIdentity &&
            key.object_id != kGpuPaintAuthorityInvalidObjectId &&
            key.volume_id != kSurfacePaintAuthorityInvalidVolumeId && key.mesh_hash != 0u;
    }
    static bool same_key(const GpuPaintAuthorityModelVolumeKey& left,
        const GpuPaintAuthorityModelVolumeKey& right) noexcept
    {
        return left.bridge_version == right.bridge_version &&
            left.annotation_target == right.annotation_target &&
            left.project_identity == right.project_identity && left.object_id == right.object_id &&
            left.volume_id == right.volume_id && left.mesh_hash == right.mesh_hash;
    }
    static GpuPaintAuthorityProjectStatus finish(const GpuPaintAuthorityModelVolumeKey& key,
        GpuPaintAuthorityProjectStatus status, SurfacePaintAuthorityObligationStatus core,
        GpuPaintAuthorityProjectReport& report)
    {
        report = {};
        report.project_identity = key.project_identity;
        report.first_failed_object_id = key.object_id;
        report.first_failed_volume_id = key.volume_id;
        report.status = status;
        report.core_status = core;
        return status;
    }

    GpuPaintAuthorityModelVolumeKey m_key;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> m_owner;
    GpuPaintCanonicalPageBaseline m_baseline;
    uint64_t m_preceding_annotation_timestamp = 0u;
    uint64_t m_published_annotation_timestamp = 0u;
    uint64_t m_published_annotation_token = 0u;
    SurfacePaintSparseStructuralIdentity m_published_identity;
};

} // namespace Slic3r::GUI

#endif
