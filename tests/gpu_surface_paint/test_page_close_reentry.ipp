#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"

// Simulate the durable Store -> lazy Page display route used on real reentry.
// Identity equality alone is insufficient: the projection must retain the exact
// immutable hierarchy owner that the Published registry currently owns.
static void published_store_projection_close_reentry_test()
{
    Fixture f;
    GpuPaintPageMaterializationReport materialization;
    SurfacePaintSparseStructuralStore materialized;
    require(f.baseline.receipt->materialize_store(1024u, materialized, &f.cancelled,
        1024u, &materialization, true, nullptr, false), "Store reentry real Page-to-Store fixture");
    GpuPaintSparseHierarchyStoreOwner durable;
    durable.initialized = true; durable.facet_count = f.baseline.root_count;
    durable.last_stroke_id = f.baseline.revision.stroke_id; durable.store = std::move(materialized);
    const auto store_receipt = durable.store.snapshot_receipt();
    const auto make_projection = [&](const SurfacePaintSparseStructuralSnapshotReceipt& input) {
        const auto archive = CanonicalPageSource::create(input, durable.facet_count);
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive && GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, input,
            durable.store.revision(), input.identity(), durable.facet_count, input.snapshot().default_state,
            *receipt), "Store reentry exact projection receipt");
        auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
        GpuPaintCanonicalStoreShadowReport shadow;
        require(owner->seed_store_projection(receipt, durable.store.revision(), input.identity(),
            input.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "Store reentry exact immutable projection owner");
        return owner;
    };
    auto projection_owner = make_projection(store_receipt);
    const auto projection = projection_owner->current_page_baseline();
    require(projection.valid() && !projection.page_authority && projection.cpu_store_fallback_available &&
        projection_owner->current()->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
        projection.receipt->store_receipt().hierarchy_shared() == durable.store.hierarchy_shared(),
        "a StoreProjection must retain its real Store proof without gaining Page authority");
    auto request = f.request(); request.store_identity = durable.store.identity();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, durable.store, f.mesh,
        request, candidate, compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "Store reentry real compatibility candidate");
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id;
    claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id; claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id; claim.authority.mesh_hash = claim.key.mesh_hash;
    claim.authority.store_revision = durable.store.revision(); claim.authority.store_identity = durable.store.identity();
    const auto token = candidate.annotation_token();
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    require(registry.reset_project(claim.key.project_identity, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, projection, token) &&
        registry.claim_canonical_store(claim, durable, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, projection, token),
        "unclaimed and claim-only Store projections must retain the close obligation");
    const auto publication = publication_for(claim, candidate);
    require(registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, durable.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, compatibility_report) ==
            GpuPaintHierarchyCompatibilityStatus::Published, "Store reentry actual Model publication");
    const auto retained_value = projection_owner->current();
    const auto retained_hierarchy = durable.store.hierarchy_shared();
    GpuPaintAuthorityCompatibilityReceipt reused;
    {
        SurfacePaintHostMemoryScope no_projection_budget(0u);
        for (unsigned repeat = 0u; repeat < 64u; ++repeat)
            require(gpu_paint_page_close_publication_current(registry, claim.key, projection_owner,
                projection, token, &reused), "exact Published Store display must skip repeat conversion on reentry");
        require(no_projection_budget.valid && no_projection_budget.peak_bytes == 0u &&
            no_projection_budget.used_bytes == 0u && no_projection_budget.rejected_bytes == 0u,
            "Published Store proof must not allocate a Store, snapshot, or host scratch");
    }
    require(reused.annotation_token == token && reused.store_identity == durable.store.identity() &&
        projection_owner->current() == retained_value && durable.store.hierarchy_shared() == retained_hierarchy &&
        !projection_owner->current_page_baseline().page_authority && projection_owner->history_size() == 0u,
        "reuse must preserve the exact Store owners and their original authority/history classification");
    auto wrong_key = claim.key; ++wrong_key.mesh_hash;
    require(!gpu_paint_page_close_publication_current(registry, wrong_key, projection_owner, projection, token),
        "changed geometry must reject Published Store display reuse");
    wrong_key = claim.key; ++wrong_key.project_identity;
    require(!gpu_paint_page_close_publication_current(registry, wrong_key, projection_owner, projection, token) &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, projection, token ^ 1u),
        "project and annotation drift must not borrow a Published Store proof");
    auto stale = projection; ++stale.revision.commit_revision;
    require(!gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, stale, token),
        "another Store revision must not reuse a Published projection");
    stale = projection; ++stale.revision.domain_revision;
    require(!gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, stale, token),
        "domain changes must reject Published projection reuse");
    require(std::async(std::launch::async, [&] {
        return !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, projection, token);
    }).get(), "Store projection close proof is owner-thread only");

    SurfacePaintSparseStructuralSnapshotReceipt independent;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(store_receipt.snapshot(), independent) &&
        independent.identity() == store_receipt.identity() &&
        independent.hierarchy_shared() != retained_hierarchy, "same-value independent Store fixture");
    auto independent_owner = make_projection(independent);
    require(!gpu_paint_page_close_publication_current(registry, claim.key, independent_owner,
        independent_owner->current_page_baseline(), token),
        "equal hashes without the retained immutable Store owner must not establish publication");
    auto changed_snapshot = store_receipt.snapshot();
    std::vector<SurfacePaintHierarchyNodeSnapshot> changed_nodes(
        changed_snapshot.nodes.begin(), changed_snapshot.nodes.end());
    for (auto& node : changed_nodes) {
        if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            node.state = SurfacePaintState::Material2; break;
        }
    }
    changed_snapshot.nodes.assign(changed_nodes.begin(), changed_nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt changed;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(changed_snapshot, changed) &&
        changed.identity() != store_receipt.identity(), "same-count changed state fixture");
    auto changed_owner = make_projection(changed);
    require(!gpu_paint_page_close_publication_current(registry, claim.key, changed_owner,
        changed_owner->current_page_baseline(), token), "same-count changed state must not reuse publication");

    // Initial import has its own exact barrier and intentionally no topology
    // history receipt. Local unchanged close still succeeds; Scene proof does not.
    GpuPaintAuthorityReloadImportRequest import_request;
    import_request.volume_id = claim.key.volume_id; import_request.facet_count = durable.facet_count;
    import_request.new_epoch_revision = durable.store.revision(); import_request.structural_node_budget = 1024u;
    GpuPaintSparseHierarchyStoreOwner imported;
    GpuPaintAuthorityReloadImportReport imported_report;
    require(gpu_paint_import_authority_store_from_annotation(f.volume->mmu_segmentation_facets.get_data(),
        import_request, imported, imported_report) == GpuPaintAuthorityReloadImportStatus::Imported &&
        imported.store.identity() == durable.store.identity(), "Store reentry real exact legacy import");
    GpuPaintAuthorityProjectRegistry import_registry;
    require(import_registry.reset_project(claim.key.project_identity, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        import_registry.claim_canonical_store(claim, durable, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
        "Store reentry imported registry claim");
    GpuPaintAuthorityProjectPublication imported_publication;
    imported_publication.key = claim.key; imported_publication.authority.claim = claim.authority;
    imported_publication.authority.barrier = imported_report.exact_import_barrier;
    imported_publication.authority.annotation_token = imported_report.annotation_token;
    require(import_registry.publish(imported_publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_page_close_publication_current(import_registry, claim.key, projection_owner, projection, token) &&
        !gpu_paint_page_close_publication_current(import_registry, claim.key, projection_owner, projection, token, &reused),
        "exact legacy-import Store proof permits unchanged local close but must not fabricate a topology receipt");

    // A real ClearAll changes the owner to Page authority; the older Store
    // publication cannot discharge it. Undo returns exactly to the Store origin.
    auto cleared_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    auto next = projection.revision; ++next.commit_revision; ++next.stroke_id;
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(next, projection.semantic_identity, *cleared_receipt) ==
        GpuPaintTerminalPageCandidateStatus::Prepared, "Store reentry real ClearAll");
    GpuPaintCanonicalStoreShadowReport shadow;
    auto retention = projection_owner->preflight_page_publication(cleared_receipt, next,
        cleared_receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(projection_owner->publish_terminal_page_transaction(cleared_receipt, next,
        cleared_receipt->page_semantic_identity(), 8u, retention, transaction, shadow) ==
        GpuPaintCanonicalStoreShadowStatus::Published && projection_owner->commit_page_publication(transaction) &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner, projection, token) &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner,
            projection_owner->current_page_baseline(), token), "ClearAll must keep the new value's publication obligation");
    GpuPaintCanonicalStoreHistoryPreflight undo, redo;
    GpuPaintCanonicalPageBaseline target;
    require(projection_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        projection_owner->commit_history_transition(undo, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        gpu_paint_page_close_publication_current(registry, claim.key, projection_owner,
            projection_owner->current_page_baseline(), token), "Undo to the exact Published Store origin may reuse its proof");
    require(projection_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        projection_owner->commit_history_transition(redo, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        !gpu_paint_page_close_publication_current(registry, claim.key, projection_owner,
            projection_owner->current_page_baseline(), token), "Redo to the unpublished ClearAll must require publication again");
    std::cout << "Published StoreProjection reuse passed: checks=64 host_scratch_bytes=0"
        << " authority_preserved=1 clear_all_undo_redo=1 legacy_import=1" << std::endl;
}

static void page_close_reentry_test()
{
    published_store_projection_close_reentry_test();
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
        GpuPaintAuthorityProjectStatus::Applied, "reentry project");
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
        f.mesh, f.request(), candidate, compatibility_report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared, "reentry candidate");
    claim.authority.store_identity = candidate.store_identity();
    const auto token = candidate.annotation_token();
    const auto publication = publication_for(claim, candidate);
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
        f.baseline, token), "unclaimed Page reentry must require publication even without a new stroke");
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "reentry claim");
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
        f.baseline, token), "claim-only Page is still unpublished and must not skip the close barrier");
    require(registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline,
            f.mesh, f.volume->mmu_segmentation_facets, compatibility_report) ==
        GpuPaintHierarchyCompatibilityStatus::Published, "reentry actual annotation publication");
    GpuPaintAuthorityCompatibilityReceipt receipt;
    for (unsigned repeat = 0u; repeat < 32u; ++repeat)
        require(gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
            f.baseline, token, &receipt) && receipt.store_identity == claim.authority.store_identity &&
            !f.page_owner->current()->cpu_backed(),
            "already published exact Page must close without repeating conversion or building a CPU Store");
    require(receipt.barrier == publication.authority.barrier &&
        receipt.barrier.store_logical_hash == receipt.store_identity.visible_hash,
        "in-painter save must use the published barrier without a projection Store");
    const auto unrelated = std::shared_ptr<GpuPaintCanonicalStoreOwner>(
        f.page_owner.get(), [](GpuPaintCanonicalStoreOwner*) {});
    require(!gpu_paint_page_close_publication_current(registry, claim.key, unrelated,
            f.baseline, token, &receipt) && receipt.barrier == publication.authority.barrier,
        "an unrelated control block cannot authorize a save, or change the last good receipt");
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
        f.baseline, token ^ 1u), "changed annotation token cannot reuse a published Page close proof");
    auto stale = f.baseline;
    ++stale.revision.commit_revision;
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner, stale, token),
        "a preceding Page cannot discharge a different commit's close obligation");
    stale = f.baseline;
    stale.semantic_identity.structure_hash ^= 1u;
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner, stale, token),
        "semantic branch mismatch cannot discharge publication");
    auto wrong_key = claim.key;
    ++wrong_key.project_identity;
    require(!gpu_paint_page_close_publication_current(registry, wrong_key, f.page_owner, f.baseline, token),
        "a different project cannot borrow published close proof");
    require(!gpu_paint_page_close_publication_current(registry, claim.key,
        std::make_shared<GpuPaintCanonicalStoreOwner>(), f.baseline, token),
        "a different Page owner cannot borrow published close proof");
    require(std::async(std::launch::async, [&] {
        return !gpu_paint_page_close_publication_current(registry, claim.key,
            f.page_owner, f.baseline, token);
    }).get(), "close publication proof must reject a foreign thread");

    GpuPaintCanonicalStoreHistoryPreflight undo, redo;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, history_report) ==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "reentry Undo");
    require(!gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
        f.baseline, token) && !gpu_paint_page_close_publication_current(registry, claim.key,
        f.page_owner, f.page_owner->current_page_baseline(), token),
        "Undo must invalidate the previous Published Page close proof");
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, history_report) ==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner,
            f.page_owner->current_page_baseline(), token), "exact Redo may recover the existing publication proof");
    undo = {};
    redo = {};
    target = {};
    stale = {};
    receipt = {};
    const std::weak_ptr<const GpuPaintCanonicalStoreValue> raw_value = f.page_owner->current();
    const std::weak_ptr<const GpuPaintWorkingPageArchive> raw_archive = f.baseline.archive;
    f.baseline = {};
    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    auto completed = std::make_shared<std::promise<void>>();
    auto completion = completed->get_future();
    auto preparation = f.page_owner->prepare_cold_history(cold_report, [completed] { completed->set_value(); });
    require(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
        f.page_owner->poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
        "reentry cold migration prepare");
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        require(f.page_owner->adopt_cold_history(preparation, transaction, cold_report) &&
            f.page_owner->commit_page_publication(transaction), "reentry cold migration commit");
    }
    const auto retiring = preparation->retirement_slot();
    preparation.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!retiring.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(retiring.expired() && raw_value.expired() && raw_archive.expired(),
        "close proof must not pin the original raw Page after cold migration");
    const auto cold = f.page_owner->current_page_baseline();
    require(cold.archive && !cold.archive->cold_blocks.empty() &&
        gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner, cold, token) &&
        !f.page_owner->current()->cpu_backed(),
        "cold migration must preserve directly reusable publication and avoid full Store conversion on reentry");
}
