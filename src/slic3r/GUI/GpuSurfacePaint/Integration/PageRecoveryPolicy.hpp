#ifndef slic3r_GUI_GpuPaintPageRecoveryPolicy_hpp_
#define slic3r_GUI_GpuPaintPageRecoveryPolicy_hpp_

#include "StrokeQueue.hpp"

namespace Slic3r::GUI {

// A private Clear facade is never installed until its exact predecessor and
// the owning transaction have been checked again. The caller supplies only
// observed metadata; no fence is waited and no authority is changed here.
struct GpuPaintClearAllPrivateResidencyWait {
    GpuPaintCanonicalPageBaseline staged;
    bool prepared_or_pending = false;
    bool same_current_owner = false;
};

inline bool gpu_paint_recovery_page_baseline_exact_match(
    const GpuPaintCanonicalPageBaseline& left,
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

// This exempts only a healthy display of the exact retained Clear predecessor,
// during a real private residency preparation or the original cold-history wait.
// It grants neither a complete-frame ACK nor permission to publish the Clear.
inline bool gpu_paint_clear_all_recovery_wait_valid(
    const GpuPaintStrokeQueue& queue, int mesh_idx,
    const GpuPaintCanonicalPageBaseline& installed,
    const GpuPaintCanonicalPageBaseline& current,
    uint64_t mesh_revision, uint64_t domain_revision, uint32_t facet_count,
    bool recovery_succeeded, bool residency_ready, bool page_authority_active, bool lookup_fault,
    bool circuit_broken,
    const GpuPaintClearAllPrivateResidencyWait& preparation = {}) noexcept
{
    if (queue.failed || queue.pending.empty() || !queue.pending.front() ||
        !recovery_succeeded || !residency_ready || !page_authority_active || lookup_fault || circuit_broken ||
        !installed.valid() || !current.valid())
        return false;
    const auto& stroke = *queue.pending.front();
    const auto& receipt = stroke.clear_all_receipt;
    // Merely having queued Clear input is insufficient. Ordinary metadata
    // preparation must be the exact candidate constructed from this head's
    // immutable receipt and must share the still-current predecessor owner.
    const bool private_preparation = receipt && receipt->valid() &&
        preparation.prepared_or_pending && preparation.same_current_owner &&
        gpu_paint_recovery_page_baseline_exact_match(preparation.staged,
            GpuPaintCanonicalPageBaseline::from_receipt(receipt, receipt->revision()));
    return stroke.operation == GpuPaintOperationKind::ClearAll &&
        stroke.sealed && (stroke.clear_all_cold_waiting || private_preparation) &&
        !stroke.authority_committed && !stroke.cpu_only &&
        queue.capturing == 0u && (queue.executing == 0u || queue.executing == stroke.id) &&
        stroke.mesh_idx == mesh_idx && stroke.mesh_revision == mesh_revision &&
        receipt && receipt->valid() &&
        receipt->authority_operation() == GpuPaintCanonicalPageAuthorityOperation::ClearAll &&
        gpu_paint_recovery_page_baseline_exact_match(installed, current) &&
        current.revision.mesh_revision == mesh_revision &&
        current.revision.domain_revision == domain_revision &&
        current.root_count == facet_count &&
        receipt->revision().mesh_revision == mesh_revision &&
        receipt->revision().domain_revision == domain_revision &&
        receipt->base_commit_revision() == current.revision.commit_revision &&
        receipt->predecessor_page_semantic_identity() == current.semantic_identity;
}

struct GpuPaintRegionPrivateResidencyWait {
    GpuPaintCanonicalPageBaseline staged;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> prepared_receipt;
    bool prepared_or_pending = false;
    bool same_current_owner = false;
};

// Bind a private Fill candidate to its executing input and exact retained Page.
// The caller must also prove an exact recovery draw, healthy ready residency,
// and Draining finalization without history navigation. This grants no ACK or
// publication; the displayed predecessor remains provisional until commit.
inline bool gpu_paint_region_recovery_wait_valid(
    const GpuPaintStrokeQueue& queue, const GpuPaintStrokeSession& session,
    uint64_t finalization_stroke_id,
    const GpuPaintCanonicalPageBaseline& installed,
    const GpuPaintCanonicalPageBaseline& current,
    const GpuPaintRegionPrivateResidencyWait& preparation) noexcept
{
    if (queue.failed || queue.capturing != 0u || queue.pending.empty() || !queue.pending.front() ||
        !session.active || !session.stroke_id || session.base_commit_revision == UINT64_MAX ||
        session.working_operation != GpuPaintWorkingOperation::RegionCells ||
        !session.persistent_hierarchy_page_native_fast_path || session.persistent_hierarchy_working_failed ||
        !preparation.prepared_or_pending || !preparation.same_current_owner)
        return false;
    const auto& stroke = *queue.pending.front();
    const auto& receipt = preparation.prepared_receipt;
    const SurfacePaintRevision target{session.mesh_revision, session.domain_revision,
        session.base_commit_revision + 1u, session.stroke_id};
    return stroke.operation == GpuPaintOperationKind::Fill &&
        stroke.sealed && stroke.region_progress_enabled && stroke.region_members &&
        !stroke.cpu_only && !stroke.authority_committed && queue.executing == stroke.id &&
        stroke.preview_owner_stroke_id == session.stroke_id && finalization_stroke_id == session.stroke_id &&
        stroke.mesh_idx == session.mesh_idx && stroke.mesh_revision == session.mesh_revision &&
        current.revision.mesh_revision == session.mesh_revision &&
        current.revision.domain_revision == session.domain_revision &&
        current.revision.commit_revision == session.base_commit_revision &&
        gpu_paint_recovery_page_baseline_exact_match(installed, current) &&
        gpu_paint_recovery_page_baseline_exact_match(current, session.authority_page_baseline) &&
        receipt && receipt->valid() && receipt->revision() == target &&
        receipt->authority_operation() == GpuPaintCanonicalPageAuthorityOperation::RegionCells &&
        receipt->base_commit_revision() == session.base_commit_revision &&
        receipt->predecessor_page_semantic_identity() == current.semantic_identity &&
        gpu_paint_recovery_page_baseline_exact_match(preparation.staged,
            GpuPaintCanonicalPageBaseline::from_receipt(receipt, target));
}

} // namespace Slic3r::GUI

#endif
