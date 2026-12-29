#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <atomic>
#include <type_traits>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }

struct Fixture {
    TriangleMesh mesh = make_cube(2., 2., 2.);
    uint64_t mesh_hash = 0u;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintHierarchyCompatibilityOwner compatibility;
    Model model;
    ModelVolume* volume = nullptr;
    std::atomic<bool> cancelled{false};
    Fixture() {
        auto* object = model.add_object();
        volume = object->add_volume(mesh);
        require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, mesh_hash), "mesh hash");
        const uint32_t facets = uint32_t(mesh.facets_count());
        auto origin = CanonicalPageSource::create_default(facets, SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchivePage page{};
        for (unsigned child = 0u; child < 4u; ++child) {
            page[child * 4u] = child + 1u; page[child * 4u + 1u] = 1u;
            page[child * 4u + 2u] = UINT32_MAX;
        }
        page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
        auto archive = GpuPaintWorkingPageArchive::prepare(origin, facets, source,
            {{source, {0u}, {{255u, 3u, source, 7u}}, {page}}});
        auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, {1u, 1u, 11u, 10u}, facets, SurfacePaintState::Unpainted, 10u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "Page receipt");
        GpuPaintCanonicalStoreShadowReport shadow;
        require(page_owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
            origin, {1u, 1u, 10u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded, "Page seed");
        auto retention = page_owner->preflight_page_publication(receipt, receipt->revision(), receipt->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;
        require(page_owner->publish_terminal_page_transaction(receipt, receipt->revision(), receipt->page_semantic_identity(),
            8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
            page_owner->commit_page_publication(transaction), "Page commit");
        baseline = page_owner->current_page_baseline();
        require(baseline.valid() && baseline.page_authority && !baseline.compatibility_identity_available &&
            !page_owner->current()->cpu_backed(), "fixture must have no CPU Store identity/projection");
        SurfacePaintFacetTopology topology;
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) == PaintTopologyBuildResult::Success,
            "frozen mesh topology");
        auto raw = std::make_shared<SurfacePaintCompatibilityTopology>();
        auto canonical = std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
        SurfacePaintCompatibilityBuildReport report;
        require(gpu_paint_build_hierarchy_compatibility_topology(mesh, topology, *raw) == SurfacePaintCompatibilityResult::Success &&
            surface_paint_build_canonical_compatibility_topology(*raw, *canonical, report) == SurfacePaintCompatibilityResult::Success,
            "compatibility topology");
        GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;
        warm.status = GpuPaintHierarchyCompatibilityPrewarmStatus::Ready;
        warm.result = SurfacePaintCompatibilityResult::Success;
        warm.volume_id = volume->id().id; warm.mesh_hash = mesh_hash;
        warm.mesh_revision = 1u; warm.facet_count = facets;
        warm.topology = raw; warm.canonical_topology = canonical;
        require(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility, warm) ==
            GpuPaintHierarchyCompatibilityStatus::Prepared, "install frozen topology");
    }
    GpuPaintHierarchyCompatibilityPrepareRequest request() {
        GpuPaintHierarchyCompatibilityPrepareRequest request;
        request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        request.volume_id = volume->id().id; request.revision = baseline.revision;
        request.mesh_hash = mesh_hash; request.source_annotation_timestamp = volume->mmu_segmentation_facets.timestamp();
        request.structural_store_published = true; request.has_pending_work = false;
        request.require_live_selector_repair = false; request.immutable_worker_inputs = true;
        request.cancellation_requested = &cancelled;
        request.budget = SurfacePaintCompatibilityBudget::unlimited();
        request.budget.max_accounted_bytes = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
        request.preparation_byte_limit = 24u << 20u;
        return request;
    }
};

static GpuPaintAuthorityProjectPublication publication_for(
    const GpuPaintAuthorityProjectClaim& claim, const GpuPaintHierarchyCompatibilityCandidate& candidate)
{
    GpuPaintHierarchyCompatibilityHistoryReceipt source;
    require(gpu_paint_capture_hierarchy_compatibility_history_receipt(candidate, source), "sealed Page history receipt");
    GpuPaintAuthorityProjectPublication publication;
    publication.key = claim.key; publication.authority.claim = claim.authority;
    publication.authority.barrier = candidate.barrier_token();
    publication.authority.annotation_token = candidate.annotation_token();
    GpuPaintAuthorityCompatibilityReceipt receipt;
    receipt.source_revision = source.revision; receipt.store_identity = source.store_identity;
    receipt.annotation_token = source.annotation_token; receipt.barrier = source.barrier;
    receipt.source_topology_hash = source.topology_hash;
    receipt.topology = source.topology; receipt.canonical_topology = source.canonical_topology;
    receipt.composed_projection = source.composed_projection;
    publication.compatibility_receipt = std::move(receipt);
    return publication;
}


static GpuPaintAuthorityProjectClaim claim_for(const Fixture& f,
    const GpuPaintHierarchyCompatibilityCandidate& candidate)
{
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id;
    claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id;
    claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id;
    claim.authority.mesh_hash = claim.key.mesh_hash;
    claim.authority.store_revision = candidate.revision();
    claim.authority.store_identity = candidate.store_identity();
    return claim;
}


static void append_page(Fixture& f, uint64_t stroke_sequence, unsigned changed_state)
{
    const auto previous = f.baseline;
    const auto source = previous.archive->source_page_capacity;
    // New input pages follow the immutable predecessor address domain.
    const auto input_base = source + previous.archive->page_capacity();
    GpuPaintArchivePage page{};
    for (unsigned child = 0u; child < 4u; ++child) {
        page[child * 4u] = child == 0u ? changed_state : child + 1u;
        page[child * 4u + 1u] = 1u; page[child * 4u + 2u] = UINT32_MAX;
    }
    page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
    auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive, previous.root_count,
        source, {{input_base, {0u}, {{255u, 3u, input_base, 7u}}, {page}}});
    require(bool(archive), "new Page archive must append beyond the predecessor address domain");
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    // Undo restores the predecessor's commit epoch. A new branch advances that
    // epoch once while retaining an independently unique stroke identifier.
    const SurfacePaintRevision revision{1u, 1u, previous.revision.commit_revision + 1u, stroke_sequence - 1u};
    require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive, revision, previous.root_count, previous.default_state, previous.revision.commit_revision, 1u,
        previous.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "new branch Page receipt");
    GpuPaintCanonicalStoreShadowReport report;
    auto retention = f.page_owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(f.page_owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
        8u, retention, transaction, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
        f.page_owner->commit_page_publication(transaction), "new branch Page owner commit");
    f.baseline = f.page_owner->current_page_baseline();
}

static uint64_t publish_native(Fixture& f, GpuPaintAuthorityProjectRegistry& registry)
{
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), candidate, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "native Page compatibility preparation");
    const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    const auto publication = publication_for(claim, candidate);
    GpuPaintAuthorityProjectRegistry next(registry);
    GpuPaintAuthorityProjectReport project;
    require(next.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, project) ==
        GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published &&
        next.publish(publication, project) == GpuPaintAuthorityProjectStatus::Applied,
        "native actual Model and Registry publication");
    registry.swap(next);
    return token;
}

static void undo_immediate_new_branch_test(bool page_final, bool unpublished_target = false)
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "history project");
    const auto old_baseline = f.baseline;
    const auto old_token = publish_native(f, registry);
    Model undo_snapshot(f.model);
    const auto restored_epoch = undo_snapshot.objects.front()->volumes.front()->mmu_segmentation_facets.timestamp();
    append_page(f, 12u, 5u);
    if (unpublished_target)
        append_page(f, 13u, 6u); // Page12 has no Published checkpoint.
    const auto newer_token = publish_native(f, registry);
    const auto newer_baseline = f.baseline;
    require(newer_token != old_token, "two distinct exact Published values");
    Model newer_snapshot(f.model);
    GpuPaintHierarchyCompatibilityCandidate obsolete_candidate;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), obsolete_candidate, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "frozen obsolete producer before Undo");

    // A later-only Registry deliberately lacks the real Model's older Published
    // checkpoint. Its future publication alone cannot authorize a new branch.
    GpuPaintAuthorityProjectRegistry missing_source_checkpoint;
    if (unpublished_target) {
        require(missing_source_checkpoint.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
            "isolated future-only project");
        const auto latest_claim = claim_for(f, obsolete_candidate);
        require(missing_source_checkpoint.claim_canonical_page(latest_claim, f.page_owner, f.baseline,
                obsolete_candidate, project, newer_token) == GpuPaintAuthorityProjectStatus::Applied &&
            missing_source_checkpoint.publish(publication_for(latest_claim, obsolete_candidate), project) ==
                GpuPaintAuthorityProjectStatus::Applied,
            "isolated future-only publication");
    }
    // The real application snapshot assignment restores its historical epoch.
    // No compatibility materialization for the Undo target runs in this gap.
    f.volume->mmu_segmentation_facets.assign(undo_snapshot.objects.front()->volumes.front()->mmu_segmentation_facets);
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport shadow;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        preflight, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.revision.commit_revision == (unpublished_target ? 12u : old_baseline.revision.commit_revision) &&
        f.page_owner->current_page_baseline().revision == newer_baseline.revision,
        "prepare exact Undo target without switching the live Page");
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = f.model.id().id; key.object_id = f.volume->get_object()->id().id;
    key.volume_id = f.volume->id().id; key.mesh_hash = f.mesh_hash;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> leased_source_owner;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> source_checkpoint;
    GpuPaintAuthorityCompatibilityReceipt source_receipt;
    require(registry.lease_published_page_checkpoint_for_painter(key, target.root_count,
        target.revision.mesh_revision, target.revision.domain_revision, old_token,
        leased_source_owner, source_checkpoint, source_receipt, project) == GpuPaintAuthorityProjectStatus::Ready,
        "actual Model token selects its real previously Published source");
    GpuPaintCanonicalStoreHistoryPreflight source_preflight;
    GpuPaintCanonicalPageBaseline source_baseline;
    require(f.page_owner->prepare_page_history_transition_to_value(source_checkpoint, source_preflight,
        source_baseline, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && source_preflight.armed(),
        "owner resolves the complete immutable annotation predecessor");
    GpuPaintHierarchyCompatibilityOwner private_owner;
    const auto predecessor = f.page_owner->current();
    const auto history_cursor = f.page_owner->history_cursor();
    const auto input = f.volume->mmu_segmentation_facets.get_data();
    require(gpu_paint_prepare_published_page_history_baseline(registry, key, f.page_owner, source_baseline,
        *f.volume, f.volume->mesh_ptr(), restored_epoch, f.compatibility, private_owner, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::Published &&
        private_owner.published_annotation_token() == old_token && f.compatibility.published_annotation_token() == newer_token &&
        f.page_owner->current() == predecessor && f.page_owner->history_cursor() == history_cursor &&
        f.volume->mmu_segmentation_facets.get_data() == input &&
        f.volume->mmu_segmentation_facets.timestamp() == restored_epoch && !predecessor->cpu_backed(),
        "private exact checkpoint adoption preserves Model, live local owner and Page history without a CPU Store");

    const auto assert_rejected = [&](const GpuPaintAuthorityProjectRegistry& observed_registry,
        const GpuPaintAuthorityModelVolumeKey& observed_key,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& observed_owner,
        const GpuPaintCanonicalPageBaseline& observed_target,
        const std::shared_ptr<const TriangleMesh>& observed_mesh, uint64_t epoch) {
        auto output = f.compatibility;
        const auto count = output.publication_count();
        GpuPaintHierarchyCompatibilityReport report;
        return gpu_paint_prepare_published_page_history_baseline(observed_registry, observed_key, observed_owner,
            observed_target, *f.volume, observed_mesh, epoch, f.compatibility, output, report) !=
                GpuPaintHierarchyCompatibilityStatus::Published && output.publication_count() == count &&
            output.published_annotation_token() == newer_token &&
            output.published_annotation_matches(newer_snapshot.objects.front()->volumes.front()->mmu_segmentation_facets);
    };
    require(assert_rejected(registry, key, f.page_owner, source_baseline, f.volume->mesh_ptr(), restored_epoch + 1u),
        "stale actual Model epoch rejects atomically");
    auto wrong_key = key; ++wrong_key.project_identity;
    require(assert_rejected(registry, wrong_key, f.page_owner, source_baseline, f.volume->mesh_ptr(), restored_epoch), "wrong project");
    auto wrong_target = source_baseline; wrong_target.cpu_store_fallback_available = !wrong_target.cpu_store_fallback_available;
    require(assert_rejected(registry, key, f.page_owner, wrong_target, f.volume->mesh_ptr(), restored_epoch), "changed fallback eligibility");
    wrong_target = source_baseline;
    wrong_target.archive = std::shared_ptr<const GpuPaintWorkingPageArchive>(source_baseline.archive.get(), [](const GpuPaintWorkingPageArchive*) {});
    require(assert_rejected(registry, key, f.page_owner, wrong_target, f.volume->mesh_ptr(), restored_epoch),
        "same raw archive under another owner is no history proof");
    auto foreign_owner = std::shared_ptr<GpuPaintCanonicalStoreOwner>(f.page_owner.get(), [](GpuPaintCanonicalStoreOwner*) {});
    require(assert_rejected(registry, key, foreign_owner, source_baseline, f.volume->mesh_ptr(), restored_epoch), "foreign Page owner control block");
    auto foreign_mesh = std::shared_ptr<const TriangleMesh>(f.volume->mesh_ptr().get(), [](const TriangleMesh*) {});
    require(assert_rejected(registry, key, f.page_owner, source_baseline, foreign_mesh, restored_epoch), "foreign mesh owner control block");
    auto original_mesh_owner = f.volume->mesh_ptr();
    TriangleMesh replaced_mesh = f.mesh; replaced_mesh.its.vertices.front().x() += .125f;
    f.volume->set_mesh(std::move(replaced_mesh));
    require(assert_rejected(registry, key, f.page_owner, source_baseline, original_mesh_owner, restored_epoch),
        "a real Model geometry replacement cannot borrow the old frozen geometry proof");
    f.volume->set_mesh(original_mesh_owner);
    GpuPaintAuthorityProjectRegistry missing;
    require(missing.reset_project(key.project_identity, project) == GpuPaintAuthorityProjectStatus::Applied &&
        assert_rejected(missing, key, f.page_owner, source_baseline, f.volume->mesh_ptr(), restored_epoch),
        "a missing Published checkpoint never manufactures a live annotation baseline");

    GpuPaintAuthorityProjectRegistry private_registry(registry);
    if (!unpublished_target) {
        GpuPaintAuthorityCompatibilityHistoryReuse reuse;
        require(private_registry.rebind_published_page_checkpoint_for_painter(key, f.page_owner, source_checkpoint,
            target, old_token, reuse, project) == GpuPaintAuthorityProjectStatus::Applied,
            "prepare private Registry checkpoint rebind only for the same Published target");
    }
    require(f.page_owner->commit_history_transition(preflight, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "commit exact Undo Page epoch");
    static_assert(std::is_nothrow_move_assignable<GpuPaintHierarchyCompatibilityOwner>::value,
        "history publication commit is nothrow");
    f.compatibility = std::move(private_owner);
    if (!unpublished_target) registry.swap(private_registry);
    f.baseline = target;
    require(f.compatibility.published_annotation_token() == old_token &&
        gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, old_token) == !unpublished_target,
        "Undo restores both exact predecessors without materializing its target");

    if (unpublished_target) {
        // Undo alone keeps the Published future. A private Save As claim
        // needs the exact restored source and must leave Redo untouched.
        GpuPaintHierarchyCompatibilityCandidate redo_candidate;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
            f.request(), redo_candidate, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "unpublished current candidate before replacing Redo");
        const auto redo_claim = claim_for(f, redo_candidate);
        GpuPaintAuthorityProjectRegistry save_registry(registry);
        const auto value_before = f.page_owner->current();
        const auto cursor_before = f.page_owner->history_cursor();
        GpuPaintAuthorityProjectReport result;
        require(missing_source_checkpoint.claim_canonical_page(redo_claim, f.page_owner, f.baseline,
                redo_candidate, result, old_token) == GpuPaintAuthorityProjectStatus::CoreRejected &&
            result.core_status == SurfacePaintAuthorityObligationStatus::RevisionMismatch,
            "a retained future alone cannot authorize an unpublished Undo target");
        GpuPaintCanonicalStoreHistoryPreflight redo;
        GpuPaintCanonicalPageBaseline future;
        GpuPaintAuthorityProjectObservation unchanged;
        require(save_registry.claim_canonical_page(redo_claim, f.page_owner, f.baseline,
                redo_candidate, result, old_token) == GpuPaintAuthorityProjectStatus::Applied &&
            f.page_owner->current() == value_before && f.page_owner->history_cursor() == cursor_before &&
            f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
                redo, future, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            future.receipt == newer_baseline.receipt &&
            registry.observe_volume(key, newer_token, false, unchanged, result) == GpuPaintAuthorityProjectStatus::Ready &&
            unchanged.authority.store_revision == newer_baseline.revision &&
            f.volume->mmu_segmentation_facets.timestamp() == restored_epoch,
            "a verified private Save As claim must preserve live publication, annotation and exact Redo");
    }
    // Start the new branch immediately. The old target's speculative producer
    // has never been needed; both real publication backends capture epoch8.
    append_page(f, newer_baseline.revision.commit_revision + 1u, 7u);
    GpuPaintHierarchyCompatibilityCandidate branch;
    GpuPaintSparseHierarchyStoreOwner store;
    GpuPaintPageStoreProjectionWitness witness;
    auto request = f.request();
    if (page_final) {
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
            request, branch, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "new branch native final preparation");
    } else {
        store.initialized = true; store.facet_count = f.baseline.root_count;
        SurfacePaintSparseStructuralStore projected_store;
        require(f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
            nullptr, true, nullptr, false, &witness, f.baseline.receipt), "new branch exact Store projection");
        store.store = std::move(projected_store);
        request.store_identity = store.store.identity();
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, store.store, f.mesh,
            request, branch, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "new branch snapshot preparation");
    }
    const auto branch_token = branch.annotation_token();
    const auto claim = claim_for(f, branch);
    const auto publication = publication_for(claim, branch);
    if (unpublished_target) {
        const auto reject_branch = [&](const GpuPaintAuthorityProjectRegistry& source_registry,
            uint64_t token, const std::shared_ptr<GpuPaintCanonicalStoreOwner>& observed_owner,
            const GpuPaintCanonicalPageBaseline& observed_baseline, bool memory_pressure = false) {
            GpuPaintAuthorityProjectRegistry rejected(source_registry);
            GpuPaintAuthorityProjectObservation before_observation, after_observation;
            GpuPaintAuthorityProjectReport observation_report, rejection;
            require(rejected.observe_volume(key, old_token, false, before_observation, observation_report) ==
                GpuPaintAuthorityProjectStatus::Ready, "negative branch original record");
            const auto owner_before = f.page_owner->current();
            const auto cursor_before = f.page_owner->history_cursor();
            const auto history_before = f.page_owner->history_size();
            const auto invoke = [&] {
                return page_final ? rejected.claim_canonical_page(claim, observed_owner, observed_baseline,
                    branch, rejection, token) : rejected.claim_canonical_page_projection(claim,
                    observed_owner, observed_baseline, store, branch, token, rejection, &witness);
            };
            GpuPaintAuthorityProjectStatus rejected_status;
            if (memory_pressure) {
                SurfacePaintHostMemoryScope no_snapshot_memory(1u);
                rejected_status = invoke();
            } else {
                rejected_status = invoke();
            }
            require(rejected_status == GpuPaintAuthorityProjectStatus::CoreRejected &&
                rejection.core_status == (memory_pressure ? SurfacePaintAuthorityObligationStatus::AllocationFailure :
                    SurfacePaintAuthorityObligationStatus::RevisionMismatch),
                "unsafe branch proof must reject; metadata pressure must remain retryable allocation failure");
            require(rejected.observe_volume(key, old_token, false, after_observation, observation_report) ==
                    GpuPaintAuthorityProjectStatus::Ready &&
                before_observation.authority.store_revision == after_observation.authority.store_revision &&
                before_observation.authority.store_identity == after_observation.authority.store_identity &&
                f.page_owner->current() == owner_before && f.page_owner->history_cursor() == cursor_before &&
                f.page_owner->history_size() == history_before &&
                f.volume->mmu_segmentation_facets.get_data() == input &&
                f.volume->mmu_segmentation_facets.timestamp() == restored_epoch,
                "rejected branch must preserve Registry, Page owner/history and the actual Model");
        };
        reject_branch(registry, 0u, f.page_owner, f.baseline);
        reject_branch(registry, old_token + 1u, f.page_owner, f.baseline);
        const auto foreign_control_block = std::shared_ptr<GpuPaintCanonicalStoreOwner>(
            f.page_owner.get(), [](GpuPaintCanonicalStoreOwner*) {});
        reject_branch(registry, old_token, foreign_control_block, f.baseline);
        auto foreign_receipt = f.baseline;
        foreign_receipt.receipt = std::shared_ptr<const GpuPaintCanonicalPageReceipt>(
            f.baseline.receipt.get(), [](const GpuPaintCanonicalPageReceipt*) {});
        if (page_final) reject_branch(registry, old_token, f.page_owner, foreign_receipt);
        reject_branch(missing_source_checkpoint, old_token, f.page_owner, f.baseline);
        reject_branch(registry, old_token, f.page_owner, f.baseline, true);

        // An unchanged raw current pointer is insufficient after an owner ABA.
        GpuPaintCanonicalPageHistorySnapshot stale_snapshot;
        const auto before_roundtrip = f.page_owner->current();
        require(f.page_owner->capture_page_history_snapshot(before_roundtrip, stale_snapshot) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            f.page_owner->page_history_snapshot_is_current(stale_snapshot), "capture branch epoch");
        for (const auto direction : {GpuPaintCanonicalStoreHistoryDirection::Undo,
                GpuPaintCanonicalStoreHistoryDirection::Redo}) {
            GpuPaintCanonicalStoreHistoryPreflight roundtrip;
            GpuPaintCanonicalPageBaseline roundtrip_target;
            GpuPaintCanonicalStoreShadowReport roundtrip_report;
            require(f.page_owner->prepare_page_history_transition(direction, roundtrip, roundtrip_target,
                    roundtrip_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                f.page_owner->commit_history_transition(roundtrip, roundtrip_report) ==
                    GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "branch epoch roundtrip");
        }
        require(f.page_owner->current() == before_roundtrip &&
            !f.page_owner->page_history_snapshot_is_current(stale_snapshot),
            "a stale branch snapshot must fail after history leaves and returns to the same Page");
    }
    GpuPaintAuthorityProjectRegistry final_registry(registry);
    const auto claimed = page_final ? final_registry.claim_canonical_page(claim, f.page_owner, f.baseline, branch, project, old_token) :
        final_registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline, store, branch, old_token, project, &witness);
    require(claimed == GpuPaintAuthorityProjectStatus::Applied, "claim new branch without granting the old checkpoint new authority");
    GpuPaintAuthorityProjectObservation pending_observation;
    GpuPaintAuthorityProjectReport pending_report;
    SurfacePaintAuthorityAdmissionToken unavailable;
    require(final_registry.observe_volume(key, old_token, false, pending_observation, pending_report) ==
            GpuPaintAuthorityProjectStatus::Ready &&
        final_registry.admit_volume(pending_observation, unavailable, pending_report) ==
            GpuPaintAuthorityProjectStatus::CoreRejected &&
        pending_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired &&
        !gpu_paint_page_close_publication_current(final_registry, key, f.page_owner, f.baseline, old_token),
        "the old Published checkpoint must not authorize the new Page before its own publication");
    const auto published = page_final ? gpu_paint_publish_page_final_compatibility(f.compatibility, branch,
        f.baseline, f.mesh, f.volume->mmu_segmentation_facets, compatibility) :
        gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, branch, store.store,
            f.mesh, f.volume->mmu_segmentation_facets, nullptr, compatibility);
    require(published == GpuPaintHierarchyCompatibilityStatus::Published &&
        compatibility.expected_previous_annotation_timestamp == restored_epoch &&
        compatibility.actual_previous_annotation_timestamp == restored_epoch &&
        final_registry.publish(publication, project) == GpuPaintAuthorityProjectStatus::Applied,
        "immediate new branch publication must use the restored exact Model predecessor");
    registry.swap(final_registry);
    uint64_t model_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), model_token) &&
        model_token == branch_token && f.compatibility.published_annotation_matches(f.volume->mmu_segmentation_facets) &&
        gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, model_token),
        "final Model, local PublishedRecord and Registry consume the same new Page value");
    const auto final_data = f.volume->mmu_segmentation_facets.get_data();
    const auto final_epoch = f.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_publish_page_final_compatibility(f.compatibility, obsolete_candidate, f.baseline,
        f.mesh, f.volume->mmu_segmentation_facets, compatibility) != GpuPaintHierarchyCompatibilityStatus::Published &&
        f.volume->mmu_segmentation_facets.get_data() == final_data && f.volume->mmu_segmentation_facets.timestamp() == final_epoch,
        "an obsolete frozen producer cannot overwrite the new branch after history rebind");
}

static void same_payload_restored_epoch_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "equal payload epoch project");
    const auto token = publish_native(f, registry);
    Model original_snapshot(f.model);
    const auto original_epoch = f.volume->mmu_segmentation_facets.timestamp();
    const auto payload = f.volume->mmu_segmentation_facets.get_data();
    // A distinct persisted annotation epoch can carry exactly the same bytes.
    // The existing Bridge whole-value fallback already handles that safely.
    f.volume->mmu_segmentation_facets.set_serialized_prevalidated(payload, true);
    const auto later_epoch = f.volume->mmu_segmentation_facets.timestamp();
    require(later_epoch != original_epoch, "separate annotation epoch fixture");
    GpuPaintHierarchyCompatibilityCandidate same_value;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), same_value, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, same_value, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published &&
        f.compatibility.published_annotation_timestamp() == later_epoch,
        "exact whole-value publication seals the later actual Model epoch");
    f.volume->mmu_segmentation_facets.assign(original_snapshot.objects.front()->volumes.front()->mmu_segmentation_facets);
    require(f.volume->mmu_segmentation_facets.timestamp() == original_epoch &&
        f.compatibility.published_annotation_matches(f.volume->mmu_segmentation_facets) &&
        f.compatibility.published_annotation_timestamp() != f.volume->mmu_segmentation_facets.timestamp(),
        "equal payload alone must not qualify the History epoch shortcut");
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = f.model.id().id; key.object_id = f.volume->get_object()->id().id;
    key.volume_id = f.volume->id().id; key.mesh_hash = f.mesh_hash;
    GpuPaintHierarchyCompatibilityOwner prepared;
    require(gpu_paint_prepare_published_page_history_baseline(registry, key, f.page_owner, f.baseline,
        *f.volume, f.volume->mesh_ptr(), original_epoch, f.compatibility, prepared, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::Published && prepared.published_annotation_token() == token &&
        prepared.published_annotation_timestamp() == original_epoch &&
        f.compatibility.published_annotation_timestamp() == later_epoch &&
        f.volume->mmu_segmentation_facets.timestamp() == original_epoch && f.volume->mmu_segmentation_facets.get_data() == payload,
        "private history rebase aligns the epoch without touching the equal Model payload");
    f.compatibility = std::move(prepared);
    append_page(f, 12u, 5u);
    GpuPaintHierarchyCompatibilityCandidate branch;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), branch, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "new branch after equal-payload epoch restore");
    const auto claim = claim_for(f, branch);
    const auto publication = publication_for(claim, branch);
    GpuPaintAuthorityProjectRegistry next(registry);
    require(next.claim_canonical_page(claim, f.page_owner, f.baseline, branch, project) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, branch, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published &&
        compatibility.expected_previous_annotation_timestamp == original_epoch &&
        compatibility.actual_previous_annotation_timestamp == original_epoch &&
        compatibility.live_annotation_timestamp_match && !compatibility.publication_baseline_rebased &&
        next.publish(publication, project) == GpuPaintAuthorityProjectStatus::Applied,
        "the new branch uses the direct epoch-matched publication path");
    registry.swap(next);
    uint64_t final_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), final_token) &&
        gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, final_token),
        "equal-payload history restore keeps final Registry and Model aligned");
}

int main()
{
    try {
        undo_immediate_new_branch_test(false);
        undo_immediate_new_branch_test(true);
        undo_immediate_new_branch_test(false, true);
        undo_immediate_new_branch_test(true, true);
        same_payload_restored_epoch_test();
        std::cout << "Published Page history annotation baseline checks passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
