#pragma once

#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "PageCompatibilityHandoffPolicy.hpp"

#include <utility>

namespace Slic3r::GUI {

// A display lease alone does not prove that save/slice can consume its value.
// Reuse only the exact current Published registry proof. StoreProjection keeps
// CPU authority; accepting it never grants Page authority. The caller also
// fences the live mesh identity and annotation timestamp.
inline bool gpu_paint_page_close_publication_current(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    uint64_t current_annotation_token,
    GpuPaintAuthorityCompatibilityReceipt* out_receipt = nullptr)
{
    if (!owner || !baseline.valid() || current_annotation_token == 0u)
        return false;
    if (!baseline.page_authority) {
        GpuPaintAuthorityProjectReport report;
        if (registry.verify_published_store_projection(key, owner, baseline,
                current_annotation_token, report) != GpuPaintAuthorityProjectStatus::Ready)
            return false;
        if (out_receipt != nullptr) {
            // Scene handoff needs the full topology-bound receipt. A legacy
            // import seal suffices only for unchanged local close/reset.
            GpuPaintAuthorityCompatibilityReceipt receipt;
            if (registry.compatibility_history_receipt(key,
                    GpuPaintAuthorityCompatibilityHistoryPosition::Current,
                    receipt, report) != GpuPaintAuthorityProjectStatus::Ready)
                return false;
            *out_receipt = std::move(receipt);
        }
        return true;
    }
    GpuPaintAuthorityCompatibilityReceipt receipt;
    GpuPaintAuthorityProjectReport report;
    // Packed publication has no derived CPU Store. Prove the exact registered
    // owner (including its control block), branch and durable barrier instead.
    std::shared_ptr<GpuPaintCanonicalStoreOwner> registered_owner;
    GpuPaintCanonicalPageBaseline registered;
    if (owner->page_authority_circuit_broken() ||
        registry.lease_canonical_page_for_painter(key, baseline.root_count, baseline.revision.mesh_revision,
            baseline.revision.domain_revision, current_annotation_token, registered_owner, registered,
            receipt, report) != GpuPaintAuthorityProjectStatus::Ready ||
        registered_owner != owner || registered_owner.owner_before(owner) || owner.owner_before(registered_owner) ||
        !gpu_paint_same_compatibility_page_baseline(registered, baseline) ||
        receipt.source_revision != baseline.revision || receipt.annotation_token != current_annotation_token ||
        (baseline.compatibility_identity_available && receipt.store_identity != baseline.compatibility_identity) ||
        receipt.barrier.volume_id != key.volume_id || receipt.barrier.facet_count != baseline.root_count ||
        receipt.barrier.mesh_revision != baseline.revision.mesh_revision ||
        receipt.barrier.domain_revision != baseline.revision.domain_revision ||
        receipt.barrier.commit_revision != baseline.revision.commit_revision ||
        receipt.barrier.store_logical_hash != receipt.store_identity.visible_hash)
        return false;
    if (out_receipt != nullptr) *out_receipt = std::move(receipt);
    return true;
}

// A durable re-entry intentionally leaves the local compatibility owner
// empty. Consumers may reuse the actual Published barrier only when their
// derived Store has exact immutable Page/Store provenance. The caller also
// fences the live Model geometry and annotation timestamp/token and rejects
// active/pending edits before calling. Failure never changes out_barrier.
inline bool gpu_paint_published_page_consumer_barrier(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintSparseHierarchyStoreOwner& projected_store,
    uint64_t current_annotation_token,
    SurfacePaintCompatibilityBarrierToken& out_barrier,
    const GpuPaintPageStoreProjectionWitness* projection_witness = nullptr) noexcept
{
    try {
        if (!registry.on_owner_thread() || !owner || owner->page_authority_circuit_broken() ||
            !baseline.valid() || current_annotation_token == 0u ||
            projected_store.bridge_version != kGpuPaintSparseHierarchyStoreBridgeVersion ||
            !projected_store.initialized || projected_store.facet_count != baseline.root_count ||
            projected_store.store.revision() != baseline.revision ||
            projected_store.store.hierarchy().default_state() != baseline.default_state)
            return false;
        const auto value = owner->current();
        if (!gpu_paint_same_compatibility_page_baseline(owner->current_page_baseline(), baseline) ||
            !value || !value->valid() || !value->matches(baseline.revision, baseline.semantic_identity))
            return false;
        const auto hierarchy = projected_store.store.hierarchy_shared();
        const auto page_hierarchy = value->cpu_hierarchy_owner();
        const bool shared_projection = page_hierarchy && page_hierarchy == hierarchy &&
            !page_hierarchy.owner_before(hierarchy) && !hierarchy.owner_before(page_hierarchy);
        if (!shared_projection && !(projection_witness && projection_witness->matches(
                baseline.receipt, baseline.revision, projected_store.store)))
            return false;
        const auto identity = projected_store.store.identity();
        if (baseline.compatibility_identity_available && baseline.compatibility_identity != identity)
            return false;
        SurfacePaintCompatibilityBarrierToken barrier;
        if (baseline.page_authority) {
            GpuPaintAuthorityCompatibilityReceipt receipt;
            if (!gpu_paint_page_close_publication_current(registry, key, owner, baseline,
                    current_annotation_token, &receipt) || receipt.store_identity != identity)
                return false;
            barrier = receipt.barrier;
        } else {
            // This keeps StoreProjection authority, including exact import
            // seals with no topology history receipt. Core admission proves
            // the existing versioned barrier; no Page upgrade is performed.
            GpuPaintAuthorityProjectReport report;
            if (registry.verify_published_store_projection(key, owner, baseline,
                    current_annotation_token, report) != GpuPaintAuthorityProjectStatus::Ready ||
                report.published_annotation_token != current_annotation_token)
                return false;
            barrier = report.published_barrier;
        }
        if (barrier.volume_id != key.volume_id || barrier.mesh_revision != baseline.revision.mesh_revision ||
            barrier.domain_revision != baseline.revision.domain_revision ||
            barrier.commit_revision != baseline.revision.commit_revision ||
            barrier.store_logical_hash != identity.visible_hash || barrier.facet_count != baseline.root_count)
            return false;
        out_barrier = barrier;
        return true;
    } catch (...) { return false; }
}

} // namespace Slic3r::GUI
