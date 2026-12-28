#include "CompatibilityPublication.hpp"

#include "libslic3r/ModelVolume.hpp"

#include <type_traits>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool make_compatibility_receipt(
    const GpuPaintHierarchyCompatibilityHistoryReceipt& source,
    const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintAuthorityClaim& claim, uint32_t expected_facet_count,
    const SurfacePaintCompatibilityBarrierToken& expected_barrier,
    uint64_t expected_annotation_token,
    GpuPaintAuthorityCompatibilityReceipt& out_receipt) noexcept
{
    const SurfacePaintCompatibilityBarrierToken& barrier = source.barrier;
    if (source.bridge_version !=
            kGpuPaintHierarchyCompatibilityBridgeVersion ||
        source.volume_id != key.volume_id || source.mesh_hash != key.mesh_hash ||
        source.revision != claim.store_revision ||
        source.store_identity != claim.store_identity ||
        source.annotation_token == 0u ||
        source.annotation_token != expected_annotation_token ||
        expected_facet_count == 0u || source.topology == nullptr ||
        source.canonical_topology == nullptr || source.topology_hash == 0u ||
        source.topology->topology_version !=
            kSurfacePaintCompatibilityTopologyVersion ||
        source.topology->facet_count != expected_facet_count ||
        source.topology->facet_edges.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        source.canonical_topology->facet_count != expected_facet_count ||
        source.canonical_topology->canonical.size() !=
            static_cast<size_t>(expected_facet_count) * 3u ||
        source.canonical_topology->hash != source.topology_hash ||
        source.selector_bit_count != barrier.selector_bit_count ||
        barrier != expected_barrier ||
        barrier.barrier_version != kSurfacePaintCompatibilityBarrierVersion ||
        barrier.volume_id != key.volume_id ||
        barrier.mesh_revision != source.revision.mesh_revision ||
        barrier.domain_revision != source.revision.domain_revision ||
        barrier.commit_revision != source.revision.commit_revision ||
        barrier.store_logical_hash != source.store_identity.visible_hash ||
        barrier.hierarchy_hash != source.store_identity.visible_hash ||
        barrier.materialization_plan_hash == 0u ||
        barrier.facet_count != expected_facet_count || barrier.input_hash == 0u)
        return false;

    GpuPaintAuthorityCompatibilityReceipt receipt;
    receipt.source_revision = source.revision;
    receipt.store_identity = source.store_identity;
    receipt.annotation_token = source.annotation_token;
    receipt.barrier = source.barrier;
    receipt.source_topology_hash = source.topology_hash;
    receipt.topology = source.topology;
    receipt.canonical_topology = source.canonical_topology;
    receipt.composed_projection = source.composed_projection;
    static_assert(std::is_nothrow_move_assignable<
                      GpuPaintAuthorityCompatibilityReceipt>::value,
                  "Compatibility receipt conversion must not throw");
    out_receipt = std::move(receipt);
    return true;
}

bool accepted(GpuPaintAuthorityProjectStatus status) noexcept
{
    return status == GpuPaintAuthorityProjectStatus::Applied ||
        status == GpuPaintAuthorityProjectStatus::NoChange;
}

GpuPaintAuthorityProjectClaim publication_claim(
    const GpuPaintCompatibilityPublicationDestination& destination,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity) noexcept
{
    GpuPaintAuthorityProjectClaim claim;
    claim.key = destination.key;
    claim.authority.volume_id = destination.key.volume_id;
    claim.authority.mesh_hash = destination.key.mesh_hash;
    claim.authority.store_revision = revision;
    claim.authority.store_identity = identity;
    return claim;
}

bool capture_publication(
    const GpuPaintAuthorityProjectClaim& claim, uint32_t facet_count,
    const GpuPaintHierarchyCompatibilityCandidate& candidate,
    GpuPaintAuthorityProjectPublication& publication,
    GpuPaintHierarchyCompatibilityHistoryReceipt& bridge_receipt) noexcept
{
    publication.key = claim.key;
    publication.authority.claim = claim.authority;
    publication.authority.barrier = candidate.barrier_token();
    publication.authority.annotation_token = candidate.annotation_token();
    GpuPaintAuthorityCompatibilityReceipt receipt;
    if (!gpu_paint_capture_hierarchy_compatibility_history_receipt(candidate, bridge_receipt) ||
        !make_compatibility_receipt(bridge_receipt, publication.key,
            publication.authority.claim, facet_count, publication.authority.barrier,
            publication.authority.annotation_token, receipt))
        return false;
    publication.compatibility_receipt = std::move(receipt);
    return true;
}

} // namespace

// The sole access to the private workspace. There is intentionally no public
// prepare/commit ticket: no caller can mutate live state between these steps.
struct GpuPaintCompatibilityPublicationAccess {
    using Attempt = GpuPaintCompatibilityPublicationAttempt;
    using Stage = GpuPaintCompatibilityPublicationStage;
    using Status = GpuPaintCompatibilityPublicationStatus;

    static bool clone(Attempt& attempt, const GpuPaintAuthorityProjectRegistry& registry)
    {
        attempt.stage = Stage::RegistryCopy;
        try {
            attempt.m_workspace = std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
        } catch (...) {
            return false;
        }
        return true;
    }

    static bool publish_registry(Attempt& attempt,
        const GpuPaintAuthorityProjectPublication& publication)
    {
        attempt.stage = Stage::RegistryPublication;
        attempt.registry_status = attempt.m_workspace->publish(publication, attempt.registry_report);
        attempt.registry_publication_ready = accepted(attempt.registry_status);
        return attempt.registry_publication_ready;
    }

    static void publish_annotation(Attempt& attempt,
        GpuPaintCompatibilityPublicationDestination& destination,
        GpuPaintHierarchyCompatibilityCandidate& candidate,
        const GpuPaintSparseHierarchyStoreOwner* store,
        const GpuPaintCanonicalPageBaseline* page)
    {
        attempt.stage = Stage::AnnotationPublication;
        attempt.compatibility_status = page != nullptr ?
            gpu_paint_publish_page_final_compatibility(destination.compatibility,
                candidate, *page, destination.mesh, destination.annotation,
                attempt.compatibility_report) :
            gpu_paint_publish_hierarchy_compatibility_candidate(destination.compatibility,
                candidate, store->store, destination.mesh, destination.annotation,
                nullptr, attempt.compatibility_report);
        if (attempt.compatibility_status != GpuPaintHierarchyCompatibilityStatus::Published)
            return;
        // No allocation, callback or additional failure point after the Bridge's
        // semantic write. Keep the swapped-out Registry until the adapter exits.
        static_assert(std::is_nothrow_swappable<GpuPaintAuthorityProjectRegistry>::value,
            "Joint publication tail must not allocate");
        destination.registry.swap(*attempt.m_workspace);
        attempt.status = Status::Published;
        attempt.stage = Stage::Complete;
    }

    static Attempt publish(GpuPaintCompatibilityPublicationDestination destination,
        const GpuPaintCompatibilityPainterStoreSource& source,
        GpuPaintHierarchyCompatibilityCandidate& candidate)
    {
        Attempt attempt;
        attempt.annotation_token = candidate.annotation_token();
        if (!source.store.initialized ||
            destination.registry.project_identity() != destination.key.project_identity)
            return attempt;
        const auto claim = publication_claim(destination, source.store.store.revision(),
            source.store.store.identity());
        if (!clone(attempt, destination.registry)) return attempt;
        attempt.stage = source.page ? Stage::PageProjectionClaim : Stage::RegistryClaim;
        if (source.page) {
            uint64_t live_token = 0u;
            const uint64_t timestamp = destination.annotation.timestamp();
            if (!source.page->residency_current ||
                !gpu_paint_authority_annotation_token(destination.annotation.get_data(), live_token) ||
                timestamp != destination.annotation.timestamp() ||
                timestamp != candidate.source_annotation_timestamp())
                return attempt;
            const auto& page = source.page->projection;
            attempt.claim_attempted = true;
            attempt.claim_status = attempt.m_workspace->claim_canonical_page_projection(
                claim, page.owner, page.baseline, source.store, candidate,
                live_token, attempt.registry_report, &page.witness);
        } else {
            attempt.claim_attempted = true;
            attempt.claim_status = attempt.m_workspace->claim_canonical_store(
                claim, source.store, attempt.registry_report);
        }
        if (!accepted(attempt.claim_status)) return attempt;
        {
            // Match the Painter path's original block lifetime: release these
            // topology references before entering annotation publication.
            attempt.stage = Stage::CompatibilityReceipt;
            GpuPaintAuthorityProjectPublication publication;
            GpuPaintHierarchyCompatibilityHistoryReceipt bridge_receipt;
            if (!capture_publication(claim, source.store.facet_count, candidate,
                    publication, bridge_receipt) || !publish_registry(attempt, publication))
                return attempt;
        }
        publish_annotation(attempt, destination, candidate, &source.store, nullptr);
        return attempt;
    }

    static bool capture_project(Attempt& attempt,
        const GpuPaintAuthorityProjectClaim& claim, uint32_t facet_count,
        const GpuPaintHierarchyCompatibilityCandidate& candidate)
    {
        attempt.stage = Stage::CompatibilityReceipt;
        auto& receipts = attempt.m_project_receipts.emplace();
        if (capture_publication(claim, facet_count, candidate,
                receipts.publication, receipts.bridge_receipt))
            return true;
        attempt.compatibility_status = GpuPaintHierarchyCompatibilityStatus::CandidateStale;
        attempt.compatibility_report.status = attempt.compatibility_status;
        attempt.compatibility_report.stale_reason =
            GpuPaintHierarchyCompatibilityStaleReason::PreparedReceiptMismatch;
        return false;
    }

    static bool project_page_current(
        GpuPaintCompatibilityPublicationDestination& destination,
        const GpuPaintHierarchyCompatibilityCandidate& candidate,
        size_t source_snapshot, size_t observed_snapshot, uint64_t& live_token)
    {
        return gpu_paint_authority_annotation_token(destination.annotation.get_data(), live_token) &&
            destination.annotation.timestamp() == candidate.source_annotation_timestamp() &&
            source_snapshot == observed_snapshot;
    }

    static Attempt publish(GpuPaintCompatibilityPublicationDestination destination,
        const GpuPaintCompatibilityProjectStoreSource& source,
        GpuPaintHierarchyCompatibilityCandidate& candidate)
    {
        Attempt attempt;
        attempt.annotation_token = candidate.annotation_token();
        const auto& revision = source.store.store.revision();
        const auto& identity = source.store.store.identity();
        const auto claim = publication_claim(destination, revision, identity);
        if (!source.page) {
            attempt.stage = Stage::RegistryLease;
            // This existing allocation belongs only to the plain Project Store
            // route; do not introduce a Store into Painter or PageFinal results.
            GpuPaintSparseHierarchyStoreOwner leased_store;
            const auto leased = destination.registry.lease_canonical_store_for_compatibility_publication(
                destination.key, source.store.facet_count, revision.mesh_revision,
                revision.domain_revision, leased_store, attempt.registry_report);
            if (leased == GpuPaintAuthorityProjectStatus::NotApplicable) {
                const bool exact = attempt.registry_report.published_barrier == candidate.barrier_token() &&
                    attempt.registry_report.published_annotation_token == candidate.annotation_token();
                attempt.stage = exact ? Stage::AlreadyPublished :
                    (attempt.registry_report.published_annotation_token == 0u ?
                        Stage::RegistryMissing : Stage::RegistryPublicationMismatch);
                if (exact) attempt.status = Status::AlreadyPublished;
                return attempt;
            }
            if (leased != GpuPaintAuthorityProjectStatus::Ready ||
                leased_store.store.revision() != revision || leased_store.store.identity() != identity)
                return attempt;
        }
        if (!capture_project(attempt, claim, source.store.facet_count, candidate) ||
            !clone(attempt, destination.registry)) return attempt;
        if (source.page) {
            attempt.stage = Stage::PageProjectionClaim;
            uint64_t live_token = 0u;
            if (!project_page_current(destination, candidate, source.page->source_snapshot_time,
                    source.page->observed_snapshot_time, live_token))
                return attempt;
            const auto& page = source.page->projection;
            attempt.claim_attempted = true;
            attempt.claim_status = attempt.m_workspace->claim_canonical_page_projection(
                claim, page.owner, page.baseline, source.store, candidate,
                live_token, attempt.registry_report, &page.witness);
            if (!accepted(attempt.claim_status)) return attempt;
        }
        if (!publish_registry(attempt, attempt.m_project_receipts->publication)) return attempt;
        publish_annotation(attempt, destination, candidate, &source.store, nullptr);
        return attempt;
    }

    static Attempt publish(GpuPaintCompatibilityPublicationDestination destination,
        const GpuPaintCompatibilityProjectPageFinalSource& source,
        GpuPaintHierarchyCompatibilityCandidate& candidate)
    {
        Attempt attempt;
        attempt.annotation_token = candidate.annotation_token();
        const auto claim = publication_claim(destination, source.baseline.revision,
            candidate.store_identity());
        if (!capture_project(attempt, claim, source.baseline.root_count, candidate) ||
            !clone(attempt, destination.registry)) return attempt;
        attempt.stage = Stage::PageProjectionClaim;
        uint64_t live_token = 0u;
        if (!project_page_current(destination, candidate, source.source_snapshot_time,
                source.observed_snapshot_time, live_token))
            return attempt;
        attempt.claim_attempted = true;
        attempt.claim_status = attempt.m_workspace->claim_canonical_page(claim,
            source.owner, source.baseline, candidate, attempt.registry_report, live_token);
        if (!accepted(attempt.claim_status) ||
            !publish_registry(attempt, attempt.m_project_receipts->publication)) return attempt;
        publish_annotation(attempt, destination, candidate, nullptr, &source.baseline);
        return attempt;
    }
};

const char* gpu_paint_compatibility_publication_stage_name(
    GpuPaintCompatibilityPublicationStage stage) noexcept
{
    using Stage = GpuPaintCompatibilityPublicationStage;
    switch (stage) {
    case Stage::Source: return "source";
    case Stage::RegistryLease: return "registry_lease";
    case Stage::AlreadyPublished: return "already_published";
    case Stage::RegistryMissing: return "registry_missing";
    case Stage::RegistryPublicationMismatch: return "registry_publication_mismatch";
    case Stage::CompatibilityReceipt: return "compatibility_receipt";
    case Stage::RegistryCopy: return "registry_copy";
    case Stage::PageProjectionClaim: return "page_projection_claim";
    case Stage::RegistryClaim: return "registry_claim";
    case Stage::RegistryPublication: return "registry_publication";
    case Stage::AnnotationPublication: return "annotation_publication";
    case Stage::Complete: return "complete";
    }
    return "source";
}

GpuPaintCompatibilityPublicationAttempt gpu_paint_publish_compatibility(
    GpuPaintCompatibilityPublicationDestination destination,
    const GpuPaintCompatibilityPublicationSource& source,
    GpuPaintHierarchyCompatibilityCandidate& candidate)
{
    static_assert(std::is_nothrow_move_constructible<GpuPaintCompatibilityPublicationAttempt>::value,
        "Publication result must cross the committed tail without allocation");
    return std::visit([&](const auto& route) {
        return GpuPaintCompatibilityPublicationAccess::publish(destination, route, candidate);
    }, source);
}

} // namespace Slic3r::GUI
