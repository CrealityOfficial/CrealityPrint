#include "slic3r/GUI/GpuSurfacePaint/Integration/PageHistoryNavigationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include <array>

// Exercise the production application-history admission before moving the
// real retained Page cursor. Snapshot selection and directed proofs use the
// same policies as Plater; this headless fixture does not create a Plater UI.
static void reset_application_history_case(bool cold_predecessor)
{
    Fixture f;
    TriangleSelector::TriangleSplittingData painted;
    uint64_t token = 0u;
    {
        GpuPaintHierarchyCompatibilityCandidate oracle;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
            f.mesh, f.request(), oracle, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "application ClearAll predecessor oracle");
        painted = oracle.selector_data();
        token = oracle.annotation_token();
    }
    const auto model_before = f.volume->mmu_segmentation_facets.get_data();
    const uint64_t volume_id = f.volume->id().id;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = f.model.id().id;
    key.object_id = f.model.objects.front()->id().id;
    key.volume_id = volume_id;
    key.mesh_hash = f.mesh_hash;
    require(registry.reset_project(key.project_identity, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "application ClearAll project");

    if (cold_predecessor) {
        const std::weak_ptr<const GpuPaintCanonicalStoreValue> raw_value = f.page_owner->current();
        const std::weak_ptr<const GpuPaintWorkingPageArchive> raw_archive = f.baseline.archive;
        f.baseline = {};
        GpuPaintCanonicalStoreColdHistoryReport report;
        auto completed = std::make_shared<std::promise<void>>();
        auto completion = completed->get_future();
        auto preparation = f.page_owner->prepare_cold_history(report,
            [completed] { completed->set_value(); });
        require(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
            f.page_owner->poll_cold_history(preparation, report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
            "application ClearAll exact cold predecessor prepare");
        {
            GpuPaintCanonicalStorePublicationToken transaction;
            require(f.page_owner->adopt_cold_history(preparation, transaction, report) &&
                f.page_owner->commit_page_publication(transaction),
                "application ClearAll exact cold predecessor adoption");
        }
        const auto retiring = preparation->retirement_slot();
        preparation.reset();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!retiring.expired() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        require(retiring.expired() && raw_value.expired() && raw_archive.expired(),
            "application ClearAll history proof must not pin the retired raw predecessor");
        f.baseline = f.page_owner->current_page_baseline();
        require(f.baseline.archive && !f.baseline.archive->cold_blocks.empty(),
            "application ClearAll predecessor must really be cold");
    }

    const std::weak_ptr<const GpuPaintCanonicalStoreValue> predecessor = f.page_owner->current();
    auto revision = f.baseline.revision;
    ++revision.commit_revision;
    ++revision.stroke_id;
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision,
        f.baseline.semantic_identity, *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
        "application ClearAll real reset receipt");
    const auto retention = f.page_owner->preflight_page_publication(receipt, revision,
        receipt->page_semantic_identity());
    require(retention.valid && retention.predecessor_available && retention.predecessor_fits_budget,
        "application ClearAll must retain its exact predecessor within budget");
    GpuPaintCanonicalStorePublicationToken transaction;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(f.page_owner->publish_terminal_page_transaction(receipt, revision,
        receipt->page_semantic_identity(), 8u, retention, transaction, history_report) ==
        GpuPaintCanonicalStoreShadowStatus::Published && f.page_owner->commit_page_publication(transaction),
        "application ClearAll actual atomic publication");
    f.baseline = f.page_owner->current_page_baseline();
    const auto cleared = f.page_owner->current();
    require(f.baseline.page_authority && !cleared->cpu_backed() &&
        f.volume->mmu_segmentation_facets.get_data() == model_before &&
        !gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, token),
        "ClearAll must remain unpublished to Model before the local history exception is considered");

    const auto snapshot = [&](size_t time, UndoRedo::SnapshotType type, bool topmost = false) {
        UndoRedo::SnapshotData data;
        data.snapshot_type = type;
        return UndoRedo::Snapshot(topmost ? "@@@ Topmost @@@" : "Reset selection",
            time, f.model.id().id, data);
    };
    std::vector<UndoRedo::Snapshot> snapshots{
        snapshot(0u, UndoRedo::SnapshotType::EnteringGizmo),
        snapshot(1u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(2u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(3u, UndoRedo::SnapshotType::Selection, true)};
    // The real Stack keeps the active synthetic topmost uncaptured until Undo.
    // Its source model_id may be zero; only the destination must be captured.
    snapshots.back().model_id = 0u;
    const auto positions = [&] {
        return std::vector<GpuPaintApplicationHistoryPosition>{{volume_id,
            f.page_owner->history_cursor(), f.page_owner->history_size(), f.page_owner->history_horizon()}};
    };
    std::map<size_t, uint64_t> transitions{{2u, volume_id}};
    const GpuPaintApplicationHistoryProofs old_proofs{{2u, {1u, volume_id}}};
    const auto plan = gpu_paint_plan_application_history_retention(snapshots, 3u,
        2u, true, transitions, positions(), old_proofs, volume_id);
    transitions.emplace(3u, volume_id);
    require(plan.aligned && plan.proofs.at(3u).predecessor == 2u &&
        plan.targets == std::vector<size_t>({2u, 1u}),
        "ClearAll TakeSnapshot retention must preserve the actual directed application Undo edge");

    // This fact remains true for save/slice. The admission helper authorizes
    // only this history route; it cannot clear the consumer publication barrier.
    const bool local_consumer_publication_barrier = true;
    const auto facts_for = [&](size_t active, size_t target,
        const std::vector<UndoRedo::Snapshot>& observed,
        const GpuPaintApplicationHistoryProofs& proofs,
        const std::map<size_t, uint64_t>& mapped) {
        GpuPaintPageHistoryNavigationAdmission facts;
        facts.painter_on = true;
        facts.same_project = key.project_identity == f.model.id().id;
        facts.local_unpublished_page = local_consumer_publication_barrier;
        facts.coordinator_not_required = true;
        facts.accepted_input_idle = true;
        facts.finalization_idle = true;
        facts.history_idle = true;
        facts.no_close_request = true;
        facts.no_conversion = true;
        facts.no_scene_handoff = true;
        const auto baseline = f.page_owner->current_page_baseline();
        facts.exact_page_context = baseline.valid() && f.page_owner->initialized() &&
            !f.page_owner->page_authority_circuit_broken() && f.page_owner->current()->page_backed() &&
            baseline.revision.mesh_revision == 1u && baseline.revision.domain_revision == 1u &&
            baseline.root_count == f.mesh.facets_count();
        facts.exact_page_transition = gpu_paint_history_target_available(observed, active, target) &&
            gpu_paint_history_target_is_exact(proofs, mapped, positions(), active, target);
        facts.within_application_boundary =
            !gpu_paint_history_crosses_application_boundary(observed, active, target);
        return facts;
    };
    const auto undo_target = UndoRedo::previous_undo_snapshot(snapshots, 3u);
    require(undo_target != snapshots.end() && undo_target->timestamp == 2u &&
        snapshots.back().model_id == 0u && undo_target->model_id != 0u &&
        gpu_paint_history_target_available(snapshots, 3u, undo_target->timestamp),
        "an uncaptured synthetic source must permit Undo to the captured ClearAll predecessor");
    const auto undo_facts = facts_for(3u, undo_target->timestamp, snapshots, plan.proofs, transitions);
    require(gpu_paint_unpublished_page_history_navigation_allowed(undo_facts) &&
        local_consumer_publication_barrier &&
        !gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, token),
        "exact application Undo must bypass only the local history barrier while save/slice stay unpublished");
    using Flag = bool GpuPaintPageHistoryNavigationAdmission::*;
    const std::array<Flag, 13u> gates{{
        &GpuPaintPageHistoryNavigationAdmission::painter_on,
        &GpuPaintPageHistoryNavigationAdmission::same_project,
        &GpuPaintPageHistoryNavigationAdmission::local_unpublished_page,
        &GpuPaintPageHistoryNavigationAdmission::coordinator_not_required,
        &GpuPaintPageHistoryNavigationAdmission::accepted_input_idle,
        &GpuPaintPageHistoryNavigationAdmission::finalization_idle,
        &GpuPaintPageHistoryNavigationAdmission::history_idle,
        &GpuPaintPageHistoryNavigationAdmission::no_close_request,
        &GpuPaintPageHistoryNavigationAdmission::no_conversion,
        &GpuPaintPageHistoryNavigationAdmission::no_scene_handoff,
        &GpuPaintPageHistoryNavigationAdmission::exact_page_context,
        &GpuPaintPageHistoryNavigationAdmission::exact_page_transition,
        &GpuPaintPageHistoryNavigationAdmission::within_application_boundary}};
    for (const auto gate : gates) {
        auto blocked = undo_facts;
        blocked.*gate = false;
        require(!gpu_paint_unpublished_page_history_navigation_allowed(blocked),
            "history exception must reject each busy/scope/producer/frame-route gate independently");
    }
    auto wrong_proofs = plan.proofs;
    wrong_proofs.at(3u).predecessor = 1u;
    require(!gpu_paint_unpublished_page_history_navigation_allowed(
        facts_for(3u, 2u, snapshots, wrong_proofs, transitions)) &&
        !gpu_paint_unpublished_page_history_navigation_allowed(
        facts_for(3u, 1u, snapshots, plan.proofs, transitions)),
        "unrelated and multi-step application targets must not inherit the ClearAll exception");
    auto boundary = snapshots;
    boundary[2].snapshot_data.snapshot_type = UndoRedo::SnapshotType::LeavingGizmoWithAction;
    require(!gpu_paint_unpublished_page_history_navigation_allowed(
        facts_for(3u, 2u, boundary, plan.proofs, transitions)),
        "a real Leaving boundary must use the existing fully published application route");
    auto missing = snapshots;
    missing[2].model_id = 0u;
    require(!gpu_paint_unpublished_page_history_navigation_allowed(
        facts_for(3u, 2u, missing, plan.proofs, transitions)),
        "an uncaptured application destination cannot be replaced by a retained Page alone");

    GpuPaintCanonicalStoreHistoryPreflight undo;
    GpuPaintCanonicalPageBaseline target;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, history_report) ==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched && f.page_owner->current() == predecessor.lock(),
        "the admitted application Undo must recover the actual retained ClearAll predecessor");
    f.baseline = f.page_owner->current_page_baseline();
    require(!cold_predecessor || (f.baseline.archive && !f.baseline.archive->cold_blocks.empty()),
        "application Undo after cold migration must recover the proved cold value");
    {
        GpuPaintHierarchyCompatibilityCandidate recovered;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
            f.mesh, f.request(), recovered, report) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
            recovered.selector_data() == painted && !f.page_owner->current()->cpu_backed(),
            "admitted application Undo must recover exact colors without a full Store");
    }
    require(UndoRedo::next_redo_snapshot(snapshots, 2u) == snapshots.end() &&
        !gpu_paint_unpublished_page_history_navigation_allowed(
            facts_for(2u, 3u, snapshots, plan.proofs, transitions)),
        "an uncaptured synthetic destination must not be offered as Redo");
    // Stack::undo captures its former synthetic source before loading target.
    // This fixture models that scalar capture, without constructing Plater.
    snapshots.back().model_id = f.model.id().id;
    const auto redo_target = UndoRedo::next_redo_snapshot(snapshots, 2u);
    require(redo_target != snapshots.end() && redo_target->timestamp == 3u &&
        gpu_paint_unpublished_page_history_navigation_allowed(
            facts_for(2u, redo_target->timestamp, snapshots, plan.proofs, transitions)),
        "the exact application Redo must remain admitted after the real owner Undo");
    GpuPaintCanonicalStoreHistoryPreflight redo;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, history_report) ==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched && f.page_owner->current() == cleared &&
        f.volume->mmu_segmentation_facets.get_data() == model_before && local_consumer_publication_barrier &&
        !gpu_paint_page_close_publication_current(registry, key, f.page_owner,
            f.page_owner->current_page_baseline(), token),
        "application Undo/Redo must preserve the separate exact Model publication obligation");
    std::cout << "ClearAll application-history admission passed: cold=" << cold_predecessor
        << " exact_undo_redo=1 gates=13 model_publication_unchanged=1 no_full_store=1\n";
}

static void reset_application_history_test()
{
    reset_application_history_case(false);
    reset_application_history_case(true);
}
