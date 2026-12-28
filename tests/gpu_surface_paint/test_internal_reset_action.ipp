#include "slic3r/GUI/GpuSurfacePaint/Integration/PainterDeferredAction.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include <vector>

// The same completion helper runs in real queue-drain, finalization and
// Page-close completion. This fixture supplies actual typed Page publication as its
// admission guard; it does not start Plater or claim that a GUI frame was drawn.
static void internal_reset_action_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id;
    claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id;
    claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id;
    claim.authority.mesh_hash = f.mesh_hash;
    claim.authority.store_revision = f.baseline.revision;
    require(registry.reset_project(claim.key.project_identity, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "internal reset project");
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
        f.mesh, f.request(), candidate, compatibility_report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared, "internal reset real Page preparation");
    claim.authority.store_identity = candidate.store_identity();
    const auto token = candidate.annotation_token();
    const auto publication = publication_for(claim, candidate);
    const auto painted = candidate.selector_data();
    require(!painted.bitstream.empty() && !f.page_owner->current()->cpu_backed(),
        "internal reset predecessor must contain real painted data without a CPU Store");
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate,
        registry_report) == GpuPaintAuthorityProjectStatus::Applied, "internal reset Page claim");

    const auto predecessor = f.page_owner->current();
    const auto annotation_before = f.volume->mmu_segmentation_facets.get_data();
    TriangleSelector::TriangleSplittingData undo_payload;
    bool scope_valid = true, painter_on = true, awaiting_scene = false;
    bool complete_frame_ack = false;
    unsigned resets = 0u, exit_requests = 0u, redraw_requests = 0u;
    std::vector<unsigned> order;
    auto action = GpuPaintDeferredPainterAction::internal_reset([&] {
        require(painter_on && !awaiting_scene &&
            f.volume->mmu_segmentation_facets.get_data() == painted,
            "pre-clear snapshot must read the exactly published predecessor while the painter stays On");
        // Capture the payload at the real callback's pre-clear snapshot boundary.
        // Application Undo storage itself is covered by the existing legacy suite.
        undo_payload = f.volume->mmu_segmentation_facets.get_data();
        order.push_back(2u);
        f.volume->mmu_segmentation_facets.set_serialized_prevalidated(
            TriangleSelector::TriangleSplittingData{}, true);
        ++resets;
        order.push_back(3u);
    });
    const auto queued_copy = action;
    require(action.purpose() == GpuPaintDeferredActionPurpose::InternalReset &&
        !action.requests_scene_handoff(), "internal reset purpose must survive callback copies");
    GpuPaintDeferredPainterActionCallbacks callbacks;
    callbacks.scope_valid = [&] {
        return scope_valid && painter_on &&
            gpu_paint_page_close_publication_current(registry, claim.key,
                f.page_owner, f.baseline, token);
    };
    callbacks.before_exit = [&] { ++exit_requests; awaiting_scene = true; painter_on = false; };
    callbacks.after_internal_reset = [&] {
        require(painter_on && !awaiting_scene && !complete_frame_ack,
            "internal reset completion must request a redraw without acknowledging a Scene frame");
        ++redraw_requests;
        order.push_back(4u);
    };
    require(!gpu_paint_complete_deferred_painter_action(action, callbacks) && bool(action) &&
        resets == 0u && exit_requests == 0u && redraw_requests == 0u &&
        f.volume->mmu_segmentation_facets.get_data() == annotation_before &&
        f.page_owner->current() == predecessor,
        "unpublished Page must retain the complete predecessor and an unclaimed reset continuation");

    require(registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline,
            f.mesh, f.volume->mmu_segmentation_facets, compatibility_report) ==
            GpuPaintHierarchyCompatibilityStatus::Published,
        "internal reset publication must finish before its Undo snapshot and clear");
    order.push_back(1u);
    require(gpu_paint_complete_deferred_painter_action(action, callbacks) &&
        painter_on && !awaiting_scene && !complete_frame_ack && exit_requests == 0u &&
        resets == 1u && redraw_requests == 1u && undo_payload == painted &&
        f.volume->mmu_segmentation_facets.get_data().bitstream.empty() &&
        order == std::vector<unsigned>({1u, 2u, 3u, 4u}),
        "publish -> pre-clear snapshot -> reset -> redraw must finish once without Scene/Leaving");
    require(!bool(action) && !bool(queued_copy), "callback copies must share the executed claim");
    queued_copy();
    require(!gpu_paint_complete_deferred_painter_action(queued_copy, callbacks) &&
        resets == 1u && redraw_requests == 1u && exit_requests == 0u,
        "reposted internal completion must not clear again or open an exit barrier");
    TriangleSelector restored(f.mesh);
    restored.deserialize(undo_payload, false);
    require(restored.serialize() == painted && !f.page_owner->current()->cpu_backed(),
        "pre-clear Undo payload must recover exact colors without expanding the Page into a Store");
}

static void internal_reset_action_scope_test()
{
    bool valid = false;
    unsigned actions = 0u, after = 0u, before = 0u;
    auto action = GpuPaintDeferredPainterAction::internal_reset([&] { ++actions; });
    auto repost = action;
    GpuPaintDeferredPainterActionCallbacks callbacks;
    callbacks.scope_valid = [&] { return valid; };
    callbacks.before_exit = [&] { ++before; };
    callbacks.after_internal_reset = [&] { ++after; };
    require(!gpu_paint_complete_deferred_painter_action(action, callbacks) && bool(action) &&
        actions == 0u && before == 0u && after == 0u,
        "invalid current project/history scope must not consume or execute an internal reset");
    valid = true;
    require(gpu_paint_complete_deferred_painter_action(repost, callbacks) &&
        !gpu_paint_complete_deferred_painter_action(action, callbacks) &&
        actions == 1u && after == 1u && before == 0u,
        "a retained exact request may complete once after its publication guard becomes ready");

    // A reset is allowed to clear the owning queue field from inside itself.
    // The production helper must keep its shared callback state alive throughout.
    GpuPaintDeferredPainterAction stored;
    stored = GpuPaintDeferredPainterAction::internal_reset([&] { stored = {}; ++actions; });
    require(gpu_paint_complete_deferred_painter_action(stored, callbacks) && !stored &&
        actions == 2u && after == 2u, "resetting the queue field destroyed a live completion callback");

    std::vector<unsigned> exit_order;
    bool scene_requested = false;
    auto exit = GpuPaintDeferredPainterAction::exit_painter([&] { exit_order.push_back(2u); });
    require(exit.requests_scene_handoff() && exit.purpose() == GpuPaintDeferredActionPurpose::ExitPainter,
        "ordinary close must retain its Scene handoff purpose");
    callbacks.before_exit = [&] { scene_requested = true; exit_order.push_back(1u); };
    callbacks.after_internal_reset = [&] { exit_order.push_back(3u); };
    require(gpu_paint_complete_deferred_painter_action(exit, callbacks) && scene_requested &&
        exit_order == std::vector<unsigned>({1u, 2u}) &&
        !gpu_paint_complete_deferred_painter_action(exit, callbacks),
        "ordinary close must retain Scene-before-continuation ordering and its once rule");
    auto stale_exit = GpuPaintDeferredPainterAction::exit_painter([&] { ++actions; });
    callbacks.before_exit = [&] { valid = false; };
    require(!gpu_paint_complete_deferred_painter_action(stale_exit, callbacks) &&
        actions == 2u && !bool(stale_exit),
        "synchronous focus/history mutation during Scene staging must reject the old exit continuation");
}

static void internal_clear_all_history_test()
{
    Fixture f;
    GpuPaintHierarchyCompatibilityCandidate before;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), before, compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "clear history predecessor oracle");
    const auto painted = before.selector_data();
    const auto predecessor = f.page_owner->current();
    auto revision = f.baseline.revision;
    ++revision.commit_revision;
    ++revision.stroke_id;
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision, f.baseline.semantic_identity,
        *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
        "ClearAll must prepare a real uniform reset receipt");
    auto retention = f.page_owner->preflight_page_publication(receipt, revision,
        receipt->page_semantic_identity());
    require(retention.valid && retention.predecessor_available && retention.predecessor_fits_budget,
        "ClearAll cannot discard its exact Undo predecessor");
    GpuPaintCanonicalStorePublicationToken transaction;
    GpuPaintCanonicalStoreShadowReport report;
    require(f.page_owner->publish_terminal_page_transaction(receipt, revision,
        receipt->page_semantic_identity(), 8u, retention, transaction, report) ==
            GpuPaintCanonicalStoreShadowStatus::Published &&
        f.page_owner->commit_page_publication(transaction), "ClearAll atomic history publication");
    const auto cleared = f.page_owner->current();
    f.baseline = f.page_owner->current_page_baseline();
    GpuPaintHierarchyCompatibilityCandidate empty;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), empty, compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        empty.selector_data().triangles_to_split.empty() && empty.selector_data().bitstream.empty() &&
        !cleared->cpu_backed() && !predecessor->cpu_backed(),
        "ClearAll output must be empty without materializing its painted predecessor into a Store");
    GpuPaintCanonicalStoreHistoryPreflight undo, redo;
    GpuPaintCanonicalPageBaseline target;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        f.page_owner->current() == predecessor, "ClearAll Undo must recover the exact retained Page value");
    f.baseline = f.page_owner->current_page_baseline();
    GpuPaintHierarchyCompatibilityCandidate restored;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), restored, compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        restored.selector_data() == painted && !f.page_owner->current()->cpu_backed(),
        "actual Page Undo must recover byte-exact painted output without a full Store");
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        f.page_owner->current() == cleared, "ClearAll Redo must recover the same uniform reset value");
}
