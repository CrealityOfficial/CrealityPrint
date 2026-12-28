#include "PublishedPageFixture.hpp"
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/LegacyEditPolicy.hpp"

static void publish_next_page(Fixture& f)
{
    const auto previous = f.baseline;
    const auto source = previous.archive->source_page_capacity;
    // New input pages follow the immutable predecessor address domain.
    const auto input_base = source + previous.archive->page_capacity();
    GpuPaintArchivePage page{};
    for (unsigned child = 0u; child < 4u; ++child) {
        page[child * 4u] = child == 0u ? 5u : child + 1u;
        page[child * 4u + 1u] = 1u; page[child * 4u + 2u] = UINT32_MAX;
    }
    page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
    const auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive,
        previous.root_count, source, {{input_base, {0u}, {{255u, 3u, input_base, 7u}}, {page}}});
    require(bool(archive), "new Page archive must append beyond the predecessor address domain");
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    const SurfacePaintRevision revision{1u, 1u, 12u, 11u};
    require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive, revision, previous.root_count, previous.default_state, previous.revision.commit_revision, 1u,
        previous.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "next Page receipt");
    GpuPaintCanonicalStoreShadowReport report;
    auto retention = f.page_owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(f.page_owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
        8u, retention, transaction, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
        f.page_owner->commit_page_publication(transaction), "publish next exact Page value");
    f.baseline = f.page_owner->current_page_baseline();
}


static void durable_reentry_consumer_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "consumer project");
    auto store = projection_for(f);
    const auto token = publish_projection(f, registry, store);
    auto prepared = candidate_for(f, store);
    const auto claim = claim_for(f, prepared);
    const auto annotation = f.volume->mmu_segmentation_facets.get_data();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto value = f.page_owner->current();
    const auto history_size = f.page_owner->history_size();
    const auto history_cursor = f.page_owner->history_cursor();
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key = claim.key; request.facet_count = store.facet_count;
    request.new_epoch_revision = f.baseline.revision; request.structural_node_budget = 1024u;
    request.compatibility_budget = SurfacePaintCompatibilityBudget::unlimited();
    GpuPaintAuthorityRuntimeRestoreCandidate restored;
    GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh,
        f.volume->mmu_segmentation_facets, request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
        report.published_registry_proof && restored.page_owner == f.page_owner &&
        !restored.compatibility.has_published_compatibility() && !restored.compatibility.requires_compatibility_publication(),
        "real durable Page reentry intentionally leaves the transient compatibility owner empty");
    SurfacePaintCompatibilityBarrierToken save, slice;
    {
        SurfacePaintHostMemoryScope no_materialization(0u);
        require(gpu_paint_published_page_consumer_barrier(registry, claim.key, restored.page_owner,
            restored.page_baseline, store, report.annotation_token, save) &&
            gpu_paint_published_page_consumer_barrier(registry, claim.key, restored.page_owner,
                restored.page_baseline, store, report.annotation_token, slice) && save == slice &&
            no_materialization.valid && no_materialization.used_bytes == 0u && no_materialization.peak_bytes == 0u,
            "save and slice must reuse the same real Published barrier without rebuilding a local publication");
    }
    GpuPaintAuthorityCompatibilityReceipt published;
    require(gpu_paint_page_close_publication_current(registry, claim.key, f.page_owner, f.baseline,
        token, &published) && save == published.barrier && save.volume_id == f.volume->id().id &&
        f.page_owner->current() == value && f.page_owner->history_size() == history_size &&
        f.page_owner->history_cursor() == history_cursor &&
        f.volume->mmu_segmentation_facets.timestamp() == timestamp && f.volume->mmu_segmentation_facets.get_data() == annotation &&
        !restored.compatibility.has_published_compatibility() && !restored.compatibility.requires_compatibility_publication(),
        "proof reuse must preserve Model/snapshot inputs, Page history, and the empty local derived owner");

    auto sentinel = save; sentinel.volume_id ^= 64u;
    const auto rejects = [&](const GpuPaintAuthorityProjectRegistry& observed_registry,
        const GpuPaintAuthorityModelVolumeKey& key, const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
        const GpuPaintCanonicalPageBaseline& baseline, const GpuPaintSparseHierarchyStoreOwner& candidate_store,
        uint64_t observed_token, const GpuPaintPageStoreProjectionWitness* witness = nullptr) {
        auto output = sentinel;
        return !gpu_paint_published_page_consumer_barrier(observed_registry, key, owner, baseline,
            candidate_store, observed_token, output, witness) && output == sentinel;
    };
    require(rejects(registry, claim.key, f.page_owner, f.baseline, store, token ^ 1u) &&
        rejects(registry, claim.key, f.page_owner, f.baseline, store, 0u),
        "wrong or missing live Model token must not reuse or modify the output barrier");
    auto wrong_key = claim.key; ++wrong_key.project_identity;
    require(rejects(registry, wrong_key, f.page_owner, f.baseline, store, token), "changed project");
    wrong_key = claim.key; ++wrong_key.mesh_hash;
    require(rejects(registry, wrong_key, f.page_owner, f.baseline, store, token), "changed mesh hash");
    wrong_key = claim.key; ++wrong_key.volume_id;
    require(rejects(registry, wrong_key, f.page_owner, f.baseline, store, token), "changed volume");
    auto stale = f.baseline; ++stale.revision.commit_revision;
    require(rejects(registry, claim.key, f.page_owner, stale, store, token), "stale Page revision");
    stale = f.baseline; ++stale.revision.domain_revision;
    require(rejects(registry, claim.key, f.page_owner, stale, store, token), "stale domain epoch");
    stale = f.baseline; stale.semantic_identity.visible_hash ^= 1u;
    require(rejects(registry, claim.key, f.page_owner, stale, store, token), "another Page semantic value");
    stale = f.baseline; stale.cpu_store_fallback_available = !stale.cpu_store_fallback_available;
    require(rejects(registry, claim.key, f.page_owner, stale, store, token),
        "a flipped CPU fallback qualification cannot substitute for the owner's complete baseline");
    auto owner_alias = std::shared_ptr<GpuPaintCanonicalStoreOwner>(f.page_owner.get(),
        [](GpuPaintCanonicalStoreOwner*) {});
    require(rejects(registry, claim.key, owner_alias, f.baseline, store, token),
        "same Page owner raw pointer under a foreign control block cannot lease the Registry publication");
    auto unavailable = store; unavailable.initialized = false;
    require(rejects(registry, claim.key, f.page_owner, f.baseline, unavailable, token), "uninitialized projected Store");
    unavailable = store; ++unavailable.facet_count;
    require(rejects(registry, claim.key, f.page_owner, f.baseline, unavailable, token), "wrong source facet count");
    auto changed_revision = store.store.revision(); ++changed_revision.commit_revision;
    SurfacePaintSparseStructuralStore changed_revision_store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(changed_revision, store.store.node_budget(),
        store.store.hierarchy_shared(), store.store.identity(), changed_revision_store) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "same source hierarchy under another Store revision");
    unavailable = store; unavailable.store = std::move(changed_revision_store);
    require(rejects(registry, claim.key, f.page_owner, f.baseline, unavailable, token), "current Store revision must match the published Page");
    require(std::async(std::launch::async, [&] {
        return rejects(registry, claim.key, f.page_owner, f.baseline, store, token);
    }).get(), "Published consumer receipt acquisition remains on the Registry owner thread");
    auto independent = store;
    SurfacePaintSparseStructuralStore independent_store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(store.store.revision(), store.store.node_budget(),
        std::make_shared<const SurfacePaintSparseHierarchy>(store.store.hierarchy()), store.store.identity(), independent_store) ==
            SurfacePaintSparseStructuralStoreStatus::Applied, "same-value independent Store fixture");
    independent.store = std::move(independent_store);
    require(rejects(registry, claim.key, f.page_owner, f.baseline, independent, token),
        "equal Store revision/hash cannot substitute for exact immutable Page projection provenance");
    auto foreign_control = std::shared_ptr<const SurfacePaintSparseHierarchy>(
        store.store.hierarchy_shared().get(), [](const SurfacePaintSparseHierarchy*) {});
    require(SurfacePaintSparseStructuralStore::build_shared_verified(store.store.revision(), store.store.node_budget(),
        foreign_control, store.store.identity(), independent_store) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "same raw hierarchy under foreign control block");
    independent.store = std::move(independent_store);
    require(rejects(registry, claim.key, f.page_owner, f.baseline, independent, token),
        "same raw pointer under another owner cannot borrow a Published consumer barrier");
    Fixture foreign;
    require(rejects(registry, claim.key, foreign.page_owner, foreign.baseline, store, token),
        "a different Page owner cannot reuse the retained publication");
    GpuPaintAuthorityProjectRegistry pending_registry;
    require(pending_registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied &&
        pending_registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline, store,
            prepared, token, project) == GpuPaintAuthorityProjectStatus::Applied &&
        rejects(pending_registry, claim.key, f.page_owner, f.baseline, store, token),
        "claim-only pending Registry authority must not bypass required publication");
    publish_next_page(f);
    require(rejects(registry, claim.key, f.page_owner, restored.page_baseline, store, token),
        "an older Published value cannot authorize consumers of a newly current unpublished Page");
}

static void independent_witness_consumer_test()
{
    Fixture f;
    const auto value = f.page_owner->current();
    GpuPaintSparseHierarchyStoreOwner store;
    store.initialized = true; store.facet_count = f.baseline.root_count;
    store.last_stroke_id = f.baseline.revision.stroke_id;
    GpuPaintPageMaterializationReport materialization;
    GpuPaintPageStoreProjectionWitness witness;
    SurfacePaintSparseStructuralStore projected_store;
    require(f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
        &materialization, true, nullptr, false, &witness, f.baseline.receipt) && !value->cpu_backed(),
        "independent projection fixture must not install a shared CPU value");
    store.store = std::move(projected_store);
    auto candidate = candidate_for(f, store);
    const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    uint64_t previous_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), previous_token),
        "independent live Model token");
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline, store, candidate,
            previous_token, project, &witness) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, store.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published,
        "publish independent derived Store with real sealed Page provenance");
    SurfacePaintCompatibilityBarrierToken output;
    output.volume_id = 404u; const auto sentinel = output;
    require(!gpu_paint_published_page_consumer_barrier(registry, claim.key, f.page_owner, f.baseline,
            store, token, output) && output == sentinel &&
        gpu_paint_published_page_consumer_barrier(registry, claim.key, f.page_owner, f.baseline,
            store, token, output, &witness) && output == *f.compatibility.published_barrier_token() &&
        f.page_owner->current() == value && !value->cpu_backed(),
        "only the exact opaque witness may authorize an independent Store without a second CPU projection");
    auto foreign = store;
    SurfacePaintSparseStructuralStore alias;
    auto control = std::shared_ptr<const SurfacePaintSparseHierarchy>(store.store.hierarchy_shared().get(),
        [](const SurfacePaintSparseHierarchy*) {});
    require(SurfacePaintSparseStructuralStore::build_shared_verified(store.store.revision(), store.store.node_budget(),
        control, store.store.identity(), alias) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "foreign independent hierarchy control block");
    foreign.store = std::move(alias); output = sentinel;
    require(!gpu_paint_published_page_consumer_barrier(registry, claim.key, f.page_owner, f.baseline,
        foreign, token, output, &witness) && output == sentinel,
        "an opaque witness cannot be replayed against a same-pointer foreign hierarchy owner");
}

static void published_store_origin_consumer_test()
{
    Fixture f;
    GpuPaintSparseHierarchyStoreOwner store;
    store.initialized = true; store.facet_count = f.baseline.root_count;
    store.last_stroke_id = f.baseline.revision.stroke_id;
    GpuPaintPageMaterializationReport materialization;
    SurfacePaintSparseStructuralStore projected_store;
    require(f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
        &materialization, true, nullptr, false), "Store-origin materialization");
    store.store = std::move(projected_store);
    const auto store_receipt = store.store.snapshot_receipt();
    const auto archive = CanonicalPageSource::create(store_receipt, store.facet_count);
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive && GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, store_receipt,
        store.store.revision(), store.store.identity(), store.facet_count, store.store.hierarchy().default_state(), *receipt),
        "Store-origin exact immutable display receipt");
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport shadow;
    require(owner->seed_store_projection(receipt, store.store.revision(), store.store.identity(),
        store.store.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "Store-origin owner stays a CPU projection");
    const auto baseline = owner->current_page_baseline();
    auto candidate = candidate_for(f, store); const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.claim_canonical_store(claim, store, project) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, store.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published,
        "Store-origin actual Published Model and Registry");
    SurfacePaintCompatibilityBarrierToken output;
    const auto value = owner->current();
    require(gpu_paint_published_page_consumer_barrier(registry, claim.key, owner, baseline, store,
        token, output) && output == *f.compatibility.published_barrier_token() && owner->current() == value &&
        !owner->page_authority_active() && !owner->current_page_baseline().page_authority && owner->history_size() == 0u,
        "consumer proof reuse must preserve qualified StoreProjection authority without upgrading it to Page");
    require(value && value->page_backed() && !value->authority_eligible() &&
        gpu_paint_legacy_edit_preserves_page_history(owner.get()) && owner->current() == value &&
        owner->current_page_baseline().receipt == baseline.receipt && owner->history_size() == 0u,
        "an imported ineligible StoreProjection baseline must permit ordinary legacy editing without changing the owner");

    GpuPaintAuthorityReloadImportRequest import_request;
    import_request.volume_id = claim.key.volume_id; import_request.facet_count = store.facet_count;
    import_request.new_epoch_revision = store.store.revision(); import_request.structural_node_budget = 1024u;
    GpuPaintSparseHierarchyStoreOwner imported;
    GpuPaintAuthorityReloadImportReport import_report;
    require(gpu_paint_import_authority_store_from_annotation(f.volume->mmu_segmentation_facets.get_data(),
        import_request, imported, import_report) == GpuPaintAuthorityReloadImportStatus::Imported &&
        imported.store.identity() == store.store.identity(), "real exact legacy-import barrier");
    GpuPaintAuthorityProjectRegistry import_registry;
    GpuPaintAuthorityProjectPublication imported_publication;
    imported_publication.key = claim.key; imported_publication.authority.claim = claim.authority;
    imported_publication.authority.barrier = import_report.exact_import_barrier;
    imported_publication.authority.annotation_token = import_report.annotation_token;
    require(import_registry.reset_project(claim.key.project_identity, project) == GpuPaintAuthorityProjectStatus::Applied &&
        import_registry.claim_canonical_store(claim, store, project) == GpuPaintAuthorityProjectStatus::Applied &&
        import_registry.publish(imported_publication, project) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_published_page_consumer_barrier(import_registry, claim.key, owner, baseline, store, token, output) &&
        output == import_report.exact_import_barrier && !owner->page_authority_active(),
        "an exact imported Store proof must reuse its original barrier without inventing a topology receipt or Page authority");
}

// This is the actual production admission policy and actual canonical owner.
// In particular, zero Undo cursor and inactive authority must not erase Redo
// or bypass a sticky circuit breaker. No fake owner mirrors the predicates.
static void legacy_edit_page_owner_admission_test(GpuPaintTest::CaseMetrics& metrics)
{
    require(gpu_paint_legacy_edit_preserves_page_history(nullptr), "no Page owner permits legacy editing");
    GpuPaintCanonicalStoreOwner empty;
    require(gpu_paint_legacy_edit_preserves_page_history(&empty) && !empty.initialized(),
        "an empty owner permits legacy editing without initializing it");
    auto origin = CanonicalPageSource::create_default(12u, SurfacePaintState::Unpainted);
    GpuPaintCanonicalStoreOwner implicit;
    GpuPaintCanonicalStoreShadowReport shadow;
    require(origin && implicit.seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin, {1u, 1u, 10u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "real pristine implicit Page baseline");
    const auto implicit_value = implicit.current();
    require(implicit_value && implicit_value->page_backed() && !implicit_value->authority_eligible() &&
        !implicit.current_page_baseline().page_authority && implicit.history_size() == 0u &&
        gpu_paint_legacy_edit_preserves_page_history(&implicit) && implicit.current() == implicit_value,
        "Page backing alone must not reject a pristine imported/implicit baseline");
    metrics.sample_host("pristine_and_implicit_legacy_admission", surface_paint_host_memory().stats().used_bytes);

    Fixture f;
    const auto painted_value = f.page_owner->current();
    require(f.page_owner->history_size() == 1u && f.page_owner->history_cursor() == 1u &&
        !gpu_paint_legacy_edit_preserves_page_history(f.page_owner.get()) &&
        f.page_owner->current() == painted_value && f.page_owner->history_size() == 1u,
        "a committed Page/history must reject legacy demotion without mutating the owner");
    GpuPaintCanonicalStoreHistoryPreflight navigation;
    GpuPaintCanonicalPageBaseline target;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        navigation, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(navigation, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "real Undo to pristine origin");
    const auto undo_value = f.page_owner->current();
    require(f.page_owner->history_cursor() == 0u && f.page_owner->history_size() == 1u &&
        !undo_value->authority_eligible() && !f.page_owner->current_page_baseline().page_authority &&
        !gpu_paint_legacy_edit_preserves_page_history(f.page_owner.get()) &&
        f.page_owner->current() == undo_value && f.page_owner->history_cursor() == 0u &&
        f.page_owner->history_size() == 1u,
        "cursor zero still retains Page Redo and must reject legacy input without discarding it");
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        navigation, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(navigation, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        f.page_owner->current() == painted_value,
        "rejected legacy admission must leave the exact Page Redo available");
    metrics.sample_host("cursor_zero_redo_preserved", surface_paint_host_memory().stats().used_bytes);

    // A same-value observation with horizon zero uses the public owner API to
    // retire its history while retaining the actual authoritative Page value.
    require(f.page_owner->publish_terminal_shadow(f.baseline.receipt, f.baseline.revision,
        f.baseline.semantic_identity, nullptr, 0u, shadow) == GpuPaintCanonicalStoreShadowStatus::NoChange &&
        f.page_owner->history_size() == 0u && f.page_owner->current() == painted_value &&
        painted_value->authority_eligible() && f.page_owner->current_page_baseline().page_authority &&
        !gpu_paint_legacy_edit_preserves_page_history(f.page_owner.get()),
        "current Page authority must reject demotion even when no history remains");
    require(f.page_owner->reject_terminal_page_authority(f.baseline.revision,
        GpuPaintCanonicalPageAuthorityFailureSemanticMismatch, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken &&
        f.page_owner->page_authority_circuit_broken() && !f.page_owner->page_authority_active() &&
        f.page_owner->history_size() == 0u && f.page_owner->current() == painted_value &&
        f.page_owner->current_page_baseline().page_authority &&
        !gpu_paint_legacy_edit_preserves_page_history(f.page_owner.get()) &&
        f.page_owner->current() == painted_value && f.page_owner->history_size() == 0u,
        "an inactive circuit-broken owner must still retain and protect its eligible Page baseline");
    metrics.sample_host("historyless_current_and_circuit_breaker_protected", surface_paint_host_memory().stats().used_bytes);
    f.page_owner->reset();
    require(!f.page_owner->initialized() && f.page_owner->history_size() == 0u &&
        gpu_paint_legacy_edit_preserves_page_history(f.page_owner.get()),
        "only an explicit owner retirement restores pristine legacy admission");
}

int main(int argc, char** argv)
{
    std::filesystem::path output = "gpu_paint_published_consumer_receipt_metrics.json";
    for (int index = 1; index < argc; ++index) {
        const std::string option = argv[index];
        if (option == "--metrics" && index + 1 < argc) output = argv[++index];
        else { std::cerr << "Usage: gpu_paint_published_consumer_receipt_tests [--metrics output.json]\n"; return 2; }
    }
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_published_consumer_receipt",
        "Real canonical Page owners, Published consumer proofs and production legacy-edit admission; CPU process memory and wall time only");
    metrics.run("durable_reentry_consumer", [](auto&) { durable_reentry_consumer_test(); });
    metrics.run("independent_witness_consumer", [](auto&) { independent_witness_consumer_test(); });
    metrics.run("published_store_origin_consumer_and_legacy_admission", [](auto&) { published_store_origin_consumer_test(); });
    metrics.run("legacy_edit_page_owner_history_and_circuit_breaker", legacy_edit_page_owner_admission_test);
    try { metrics.write(output); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    if (!metrics.passed()) return 1;
    std::cout << "Published consumer receipt checks passed\n"; return 0;
}
