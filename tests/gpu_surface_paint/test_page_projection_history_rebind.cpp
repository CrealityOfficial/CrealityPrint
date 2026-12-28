#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityPublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PageHistoryAnnotationPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <atomic>
#include <chrono>
#include <thread>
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

static GpuPaintSparseHierarchyStoreOwner projection_for(Fixture& f)
{
    GpuPaintCanonicalStoreShadowReport report;
    const auto projected = f.page_owner->require_cpu_store_projection(1000u, report);
    require(projected && projected->revision() == f.baseline.revision &&
        f.page_owner->current()->cpu_hierarchy_owner() == projected->hierarchy_shared(),
        "fixture projection must share the current exact Page hierarchy owner");
    GpuPaintSparseHierarchyStoreOwner store;
    store.initialized = true; store.facet_count = f.baseline.root_count;
    store.last_stroke_id = f.baseline.revision.stroke_id;
    store.store = *projected;
    return store;
}

static GpuPaintHierarchyCompatibilityCandidate candidate_for(Fixture& f,
    const GpuPaintSparseHierarchyStoreOwner& store)
{
    auto request = f.request(); request.store_identity = store.store.identity();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility,
        store.store, f.mesh, request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "prepare exact projected Store compatibility candidate");
    return candidate;
}

static uint64_t publish_projection(Fixture& f, GpuPaintAuthorityProjectRegistry& registry,
    GpuPaintSparseHierarchyStoreOwner& store)
{
    auto candidate = candidate_for(f, store);
    const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    uint64_t current_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), current_token),
        "loaded Model token");
    GpuPaintAuthorityProjectReport project;
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        store, candidate, current_token, project) == GpuPaintAuthorityProjectStatus::Applied,
        "claim verified Page projection");
    require(registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied,
        "publish Page projection receipt");
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate,
        store.store, f.mesh, f.volume->mmu_segmentation_facets, nullptr, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::Published,
        "publish projected Model annotation");
    return token;
}

static void publish_next_page(Fixture& f, uint64_t next_commit = 12u, uint32_t state = 5u)
{
    const auto previous = f.baseline;
    const auto source = previous.archive->source_page_capacity;
    // New input pages follow the immutable predecessor address domain.
    const auto input_base = source + previous.archive->page_capacity();
    GpuPaintArchivePage page{};
    for (unsigned child = 0u; child < 4u; ++child) {
        page[child * 4u] = child == 0u ? state : child + 1u;
        page[child * 4u + 1u] = 1u; page[child * 4u + 2u] = UINT32_MAX;
    }
    page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
    const auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive,
        previous.root_count, source, {{input_base, {0u}, {{255u, 3u, input_base, 7u}}, {page}}});
    require(bool(archive), "new Page archive must append beyond the predecessor address domain");
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    const SurfacePaintRevision revision{1u, 1u, next_commit, next_commit - 1u};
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

static void undo_page_first(Fixture& f)
{
    GpuPaintCanonicalStoreHistoryPreflight history;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport report;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        history, target, report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.revision.commit_revision == 11u &&
        f.page_owner->commit_history_transition(history, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "reproduce actual order: owner history switches before Registry publication");
    f.baseline = f.page_owner->current_page_baseline();
}

static void require_published(Fixture& f, const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key, uint64_t token)
{
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    GpuPaintCanonicalPageBaseline baseline;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    GpuPaintAuthorityProjectReport report;
    require(registry.lease_canonical_page_for_painter(key, f.baseline.root_count, 1u, 1u,
        token, owner, baseline, receipt, report) == GpuPaintAuthorityProjectStatus::Ready &&
        owner == f.page_owner && baseline.revision == f.baseline.revision &&
        baseline.archive == f.baseline.archive && receipt.annotation_token == token,
        "projection publication must preserve Page owner for exact close/reentry");
}

static void protected_history_rebind_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "history project");
    auto first_store = projection_for(f);
    const auto first_token = publish_projection(f, registry, first_store);
    const auto first_annotation = f.volume->mmu_segmentation_facets.get_data();
    const auto first_value = f.page_owner->current();
    publish_next_page(f);
    auto second_store = projection_for(f);
    const auto second_token = publish_projection(f, registry, second_store);
    require(second_token != first_token, "different history values must have different exact annotation tokens");
    undo_page_first(f);
    f.volume->mmu_segmentation_facets.set_serialized(first_annotation);
    require(f.page_owner->current() == first_value, "Undo changed the retained target identity");
    auto candidate = candidate_for(f, first_store);
    const auto claim = claim_for(f, candidate);
    const auto before = f.page_owner->current();
    const auto cursor = f.page_owner->history_cursor();
    const auto count = f.page_owner->history_size();
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        first_store, candidate, second_token, project) == GpuPaintAuthorityProjectStatus::CoreRejected &&
        project.core_status == SurfacePaintAuthorityObligationStatus::RevisionMismatch && candidate.ready() &&
        f.page_owner->current() == before && f.page_owner->history_cursor() == cursor &&
        f.page_owner->history_size() == count, "wrong loaded Model token must be failure-atomic");
    auto wrong = claim; wrong.authority.store_identity.visible_hash ^= 1u;
    require(registry.claim_canonical_page_projection(wrong, f.page_owner, f.baseline,
        first_store, candidate, first_token, project) == GpuPaintAuthorityProjectStatus::InvalidInput,
        "same revision with another identity must never enter history rebind");
    auto copied = first_store;
    SurfacePaintSparseStructuralStore foreign_hierarchy;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(first_store.store.revision(),
        first_store.store.node_budget(), std::make_shared<const SurfacePaintSparseHierarchy>(first_store.store.hierarchy()),
        first_store.store.identity(), foreign_hierarchy) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "independent equivalent hierarchy");
    copied.store = std::move(foreign_hierarchy);
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        copied, candidate, first_token, project) == GpuPaintAuthorityProjectStatus::InvalidInput,
        "semantic/hash equality cannot substitute for the Page projection owner");
    require(registry.claim_canonical_store(claim, first_store, project) == GpuPaintAuthorityProjectStatus::CoreRejected,
        "an unbound Store claim cannot erase a retained Page epoch");
    std::shared_ptr<GpuPaintCanonicalStoreOwner> checkpoint_owner;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> checkpoint;
    GpuPaintAuthorityCompatibilityReceipt checkpoint_receipt;
    require(registry.lease_published_page_checkpoint_for_painter(claim.key, f.baseline.root_count,
        1u, 1u, first_token, checkpoint_owner, checkpoint, checkpoint_receipt, project) ==
            GpuPaintAuthorityProjectStatus::Ready && checkpoint_owner == f.page_owner && checkpoint == first_value,
        "checkpoint lease must validate old Published proof after the owner already switched");
    // Reproduce the original close path directly, without first rebinding its
    // projected Store in the live Registry.
    auto native_registry = registry;
    GpuPaintHierarchyCompatibilityCandidate direct_native;
    GpuPaintHierarchyCompatibilityReport direct_report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), direct_native, direct_report) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        direct_native.annotation_token() == first_token,
        "native historical close candidate");
    require(native_registry.claim_canonical_page(claim, f.page_owner, f.baseline,
        direct_native, project, first_token) == GpuPaintAuthorityProjectStatus::Applied &&
        native_registry.publish(publication_for(claim, direct_native), project) == GpuPaintAuthorityProjectStatus::Applied &&
        f.page_owner->current() == before && f.page_owner->history_cursor() == cursor && f.page_owner->history_size() == count,
        "native close must directly rebind Published12 to retained Page11");
    require_published(f, native_registry, claim.key, first_token);
    auto direct_owner = f.compatibility;
    const auto direct_annotation_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_publish_page_final_compatibility(direct_owner, direct_native, f.baseline,
        f.mesh, f.volume->mmu_segmentation_facets, direct_report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        direct_report.live_prepared_annotation_exact_match && direct_report.publication_baseline_rebased &&
        !direct_report.annotation_changed && f.volume->mmu_segmentation_facets.timestamp() == direct_annotation_timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == first_annotation &&
        direct_owner.published_annotation_token() == first_token,
        "native historical close must adopt an already-exact Model target without changing Undo timestamp");
    require(direct_native.retained_memory().annotation_capacity_bytes == 0u &&
        direct_native.retained_memory().selector_capacity_bytes == 0u &&
        direct_native.retained_memory().plan_capacity_bytes == 0u,
        "consumed native history candidate must release its unused annotation payload before quota leases");
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        first_store, candidate, first_token, project) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied &&
        f.page_owner->current() == before && f.page_owner->history_cursor() == cursor &&
        f.page_owner->history_size() == count,
        "guarded 12 to 11 Registry publication must preserve Page/Undo/Redo");
    require_published(f, registry, claim.key, first_token);

    // A close Page producer seals a different proof plan for the same value.
    GpuPaintHierarchyCompatibilityCandidate native;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), native, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        native.annotation_token() == first_token && native.store_identity() == candidate.store_identity() &&
        native.barrier_token() != candidate.barrier_token(), "projection/native same-value different-barrier fixture");
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, native, project, first_token) ==
            GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, native), project) == GpuPaintAuthorityProjectStatus::Applied,
        "projection to native same-revision handoff must reseed only the exact proof plan");
    require_published(f, registry, claim.key, first_token);
    // Revision 12 must remain a usable redo checkpoint after both publications.
    checkpoint.reset(); checkpoint_owner.reset();
    require(registry.lease_published_page_checkpoint_for_painter(claim.key, f.baseline.root_count,
        1u, 1u, second_token, checkpoint_owner, checkpoint, checkpoint_receipt, project) ==
            GpuPaintAuthorityProjectStatus::Ready && checkpoint_owner == f.page_owner &&
        checkpoint->logical_revision().commit_revision == 12u,
        "history rebind must retain the Published redo checkpoint");
}

static void exact_history_target_publication_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "bridge history project");
    auto first_store = projection_for(f);
    const auto first_token = publish_projection(f, registry, first_store);
    const auto first_annotation = f.volume->mmu_segmentation_facets.get_data();
    publish_next_page(f);
    auto second_store = projection_for(f);
    const auto second_token = publish_projection(f, registry, second_store);
    undo_page_first(f);

    // An arbitrary externally changed live value is neither the captured
    // preceding publication nor the sealed target, even with a fresh source epoch.
    f.volume->mmu_segmentation_facets.set_serialized(TriangleSelector::TriangleSplittingData{});
    const auto changed_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    auto rejected = candidate_for(f, first_store);
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, rejected,
        first_store.store, f.mesh, f.volume->mmu_segmentation_facets, nullptr, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::CandidateStale &&
        compatibility.stale_reason == GpuPaintHierarchyCompatibilityStaleReason::LiveAnnotationMismatch &&
        !compatibility.live_prepared_annotation_exact_match && rejected.ready() &&
        f.compatibility.published_annotation_token() == second_token &&
        f.volume->mmu_segmentation_facets.timestamp() == changed_timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == TriangleSelector::TriangleSplittingData{},
        "mismatched live annotation must still reject without consuming the candidate or changing publication");

    f.volume->mmu_segmentation_facets.set_serialized(first_annotation);
    const auto history_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    auto target = candidate_for(f, first_store);
    auto private_registry = registry;
    const auto claim = claim_for(f, target);
    require(private_registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        first_store, target, first_token, project) == GpuPaintAuthorityProjectStatus::Applied &&
        private_registry.publish(publication_for(claim, target), project) == GpuPaintAuthorityProjectStatus::Applied,
        "stage guarded historical Registry publication before the bridge boundary");
    require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, target,
        first_store.store, f.mesh, f.volume->mmu_segmentation_facets, nullptr, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::Published &&
        compatibility.live_prepared_annotation_exact_match && compatibility.publication_baseline_rebased &&
        !compatibility.annotation_changed && compatibility.annotation_unchanged && !target.ready() &&
        f.volume->mmu_segmentation_facets.timestamp() == history_timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == first_annotation &&
        f.compatibility.published_value_matches(f.volume->id().id, first_store.store.revision(),
            first_store.store.identity(), f.mesh_hash, f.volume->mmu_segmentation_facets),
        "projected history publication must adopt exact live target while preserving Model payload and timestamp");
    require(target.retained_memory().annotation_capacity_bytes == 0u &&
        target.retained_memory().selector_capacity_bytes == 0u && target.retained_memory().plan_capacity_bytes == 0u,
        "consumed projected history candidate must not retain uncharged materialization arrays");
    registry.swap(private_registry);
    require_published(f, registry, claim.key, first_token);
}

static void missing_checkpoint_test()
{
    Fixture f;
    const auto first_baseline = f.baseline;
    auto first_store = projection_for(f);
    auto first_candidate = candidate_for(f, first_store);
    const auto annotation = first_candidate.selector_data();
    const auto token = first_candidate.annotation_token();
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport report;
    require(registry.reset_project(f.model.id().id, report) == GpuPaintAuthorityProjectStatus::Applied,
        "missing checkpoint project");
    publish_next_page(f);
    auto second_store = projection_for(f);
    publish_projection(f, registry, second_store); // The earlier value was never Published here.
    undo_page_first(f);
    f.volume->mmu_segmentation_facets.set_serialized(annotation);
    auto candidate = candidate_for(f, first_store);
    const auto claim = claim_for(f, candidate);
    require(registry.claim_canonical_page_projection(claim, f.page_owner, first_baseline,
        first_store, candidate, token, report) == GpuPaintAuthorityProjectStatus::CoreRejected &&
        report.core_status == SurfacePaintAuthorityObligationStatus::RevisionMismatch,
        "unpublished historical value cannot authorize a backward claim");
    Fixture foreign;
    require(registry.claim_canonical_page_projection(claim, foreign.page_owner, first_baseline,
        first_store, candidate, token, report) == GpuPaintAuthorityProjectStatus::InvalidInput,
        "a new Page epoch cannot substitute for the registered owner");
}


static void independent_projection_witness_test()
{
    Fixture f;
    const auto authority_value = f.page_owner->current();
    GpuPaintSparseHierarchyStoreOwner store;
    store.initialized = true; store.facet_count = f.baseline.root_count;
    store.last_stroke_id = f.baseline.revision.stroke_id;
    GpuPaintPageStoreProjectionWitness witness;
    GpuPaintPageMaterializationReport materialization;
    SurfacePaintSparseStructuralStore projected_store;
    require(f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
        &materialization, true, nullptr, false, &witness, f.baseline.receipt) && witness.ready() &&
        witness.matches(f.baseline.receipt, f.baseline.revision, projected_store) &&
        f.page_owner->current() == authority_value && !authority_value->cpu_backed(),
        "independent local-close materialization must seal weak provenance without an owner projection");
    store.store = projected_store;
    GpuPaintPageStoreProjectionWitness none;
    require(!none.ready() && !none.matches(f.baseline.receipt, f.baseline.revision, store.store),
        "default witness cannot forge projection qualification");
    auto candidate = candidate_for(f, store);
    const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    uint64_t current_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), current_token),
        "independent baseline Model token");
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "independent projection registry");
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        store, candidate, current_token, project) == GpuPaintAuthorityProjectStatus::InvalidInput &&
        registry.authority_volume_count() == 0u,
        "independent Store without sealed provenance must remain rejected");
    const auto foreign_receipt_owner = std::shared_ptr<const GpuPaintCanonicalPageReceipt>(
        f.baseline.receipt.get(), [](const GpuPaintCanonicalPageReceipt*) {});
    GpuPaintPageStoreProjectionWitness foreign_receipt_witness;
    SurfacePaintSparseStructuralStore foreign_receipt_store;
    require(f.baseline.receipt->materialize_store(1024u, foreign_receipt_store, &f.cancelled,
        1024u, &materialization, true, nullptr, false, &foreign_receipt_witness, foreign_receipt_owner) &&
        foreign_receipt_witness.ready() && !foreign_receipt_witness.matches(f.baseline.receipt,
            f.baseline.revision, foreign_receipt_store),
        "same receipt raw pointer under a foreign control block cannot match the live Page owner");
    auto foreign_hierarchy_owner = std::shared_ptr<const SurfacePaintSparseHierarchy>(
        store.store.hierarchy_shared().get(), [](const SurfacePaintSparseHierarchy*) {});
    SurfacePaintSparseStructuralStore foreign_hierarchy_store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(store.store.revision(),
        store.store.node_budget(), foreign_hierarchy_owner, store.store.identity(), foreign_hierarchy_store) ==
            SurfacePaintSparseStructuralStoreStatus::Applied &&
        !witness.matches(f.baseline.receipt, f.baseline.revision, foreign_hierarchy_store),
        "same hierarchy raw pointer under another control block cannot use a sealed witness");
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        store, candidate, current_token, project, &foreign_receipt_witness) == GpuPaintAuthorityProjectStatus::InvalidInput &&
        registry.authority_volume_count() == 0u,
        "foreign witness must not admit an independent projection");
    const auto unchanged_identity = store.store.identity();
    const auto unchanged_hierarchy = store.store.hierarchy_shared();
    bool memory_rejected = false;
    {
        SurfacePaintHostMemoryScope scope(1u);
        memory_rejected = !f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled,
            1024u, &materialization, true, nullptr, false, &witness, f.baseline.receipt);
    }
    require(memory_rejected && materialization.failure == GpuPaintPageMaterializationFailure::HostMemory &&
        projected_store.identity() == unchanged_identity &&
        projected_store.hierarchy_shared() == unchanged_hierarchy &&
        store.store.identity() == unchanged_identity && store.store.hierarchy_shared() == unchanged_hierarchy &&
        witness.matches(f.baseline.receipt, f.baseline.revision, store.store),
        "temporary Store allocation failure must report HostMemory and preserve both prior outputs");
    Fixture wrong_source;
    require(!f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
        &materialization, true, nullptr, false, &witness, wrong_source.baseline.receipt) &&
        materialization.failure == GpuPaintPageMaterializationFailure::InvalidReceipt &&
        projected_store.identity() == unchanged_identity &&
        projected_store.hierarchy_shared() == unchanged_hierarchy &&
        store.store.identity() == unchanged_identity && witness.matches(f.baseline.receipt,
            f.baseline.revision, store.store),
        "invalid witness source must report InvalidReceipt and preserve both prior outputs");
    f.cancelled = true;
    require(!f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
        &materialization, true, nullptr, false, &witness, f.baseline.receipt) &&
        projected_store.identity() == unchanged_identity &&
        projected_store.hierarchy_shared() == unchanged_hierarchy &&
        store.store.identity() == unchanged_identity && witness.matches(f.baseline.receipt,
            f.baseline.revision, store.store),
        "failed materialization must preserve both prior Store and prior valid witness");
    f.cancelled = false;
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline,
        store, candidate, current_token, project, &witness) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied &&
        f.page_owner->current() == authority_value && !authority_value->cpu_backed(),
        "sealed independent Store must publish through the retained Page epoch without a second projection");
    require_published(f, registry, claim.key, token);
}

static void core_claim_stays_monotonic_test()
{
    SurfacePaintAuthorityObligationRegistry registry;
    SurfacePaintAuthorityClaim claim;
    claim.volume_id = 86u; claim.mesh_hash = 123u;
    claim.store_revision = {1u, 1u, 11u, 10u};
    claim.store_identity.identity_version = kSurfacePaintSparseStructuralHashVersion;
    claim.store_identity.visible_hash = 42u; claim.store_identity.structure_hash = 42u;
    require(registry.claim(claim) == SurfacePaintAuthorityObligationStatus::Applied, "core claim11");
    const auto before = claim;
    claim.store_revision = {1u, 1u, 12u, 11u}; claim.store_identity.visible_hash = 43u; claim.store_identity.structure_hash = 43u;
    require(registry.claim(claim) == SurfacePaintAuthorityObligationStatus::Applied &&
        registry.claim(before) == SurfacePaintAuthorityObligationStatus::RevisionMismatch,
        "ordinary core 12 to 11 claim must remain rejected");
}

static uint64_t publish_origin_successor(Fixture& f, GpuPaintAuthorityProjectRegistry& registry)
{
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility;
    const auto preparation=f.request();
    const auto status=gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        preparation, candidate, compatibility);
    std::cout << "ImportedOriginSuccessorPreparation status=" << gpu_paint_hierarchy_compatibility_status_name(status)
        << " materialization_result=" << unsigned(compatibility.materialization_result)
        << " stale_reason=" << gpu_paint_hierarchy_compatibility_stale_reason_name(compatibility.stale_reason)
        << " source_commit=" << f.baseline.revision.commit_revision << " source_stroke=" << f.baseline.revision.stroke_id
        << " source_roots=" << f.baseline.root_count << " source_semantic_visible_hash=" << f.baseline.semantic_identity.visible_hash
        << " source_mesh_hash=" << f.mesh_hash << " source_annotation_epoch=" << preparation.source_annotation_timestamp
        << " expected_topology_hash=" << compatibility.expected_topology_hash
        << " actual_topology_hash=" << compatibility.actual_topology_hash << '\n';
    require(status == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "origin successor complete native compatibility preparation");
    const auto claim = claim_for(f, candidate);
    const auto token = candidate.annotation_token();
    const auto publication = publication_for(claim, candidate);
    GpuPaintAuthorityProjectRegistry prepared(registry);
    GpuPaintAuthorityProjectReport project;
    require(prepared.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, project) ==
        GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published &&
        prepared.publish(publication, project) == GpuPaintAuthorityProjectStatus::Applied,
        "origin successor must really publish both Model annotation and Registry receipt");
    registry.swap(prepared);
    return token;
}

// A real initial exact-import seal deliberately has no mesh-sized topology
// receipt. Do not publish a fabricated full receipt for this origin:
// that would hide the reported application Undo failure.
static void imported_projection_origin_history(GpuPaintTest::CaseMetrics& metrics)
{
    Fixture f;
    TriangleSelector painted(f.mesh);
    painted.set_facet(10, EnforcerBlockerType(2));
    f.volume->mmu_segmentation_facets.set_serialized(painted.serialize());
    const auto original_annotation = f.volume->mmu_segmentation_facets.get_data();
    const auto original_epoch = f.volume->mmu_segmentation_facets.timestamp();
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "imported origin project reset");
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key.project_identity = f.model.id().id; request.key.object_id = f.model.objects.front()->id().id;
    request.key.volume_id = f.volume->id().id; request.key.mesh_hash = f.mesh_hash;
    request.facet_count = uint32_t(f.mesh.facets_count()); request.new_epoch_revision = {1u, 1u, 10u, 0u};
    request.structural_node_budget = 1024u;
    GpuPaintAuthorityRuntimeRestoreCandidate imported;
    GpuPaintAuthorityRuntimeRestoreReport imported_report;
    const auto import_status = gpu_paint_prepare_authority_runtime_restore(registry, f.volume->mesh(),
        f.volume->mmu_segmentation_facets, request, imported, imported_report);
    std::cout << "ImportedOriginSetup status=" << gpu_paint_authority_runtime_restore_status_name(import_status)
        << " ready=" << imported.ready << " legacy_exact_value_validated=" << imported_report.legacy_exact_value_validated
        << " semantic_equivalence_verified=" << imported_report.legacy_semantic_equivalence_verified
        << " published_registry_proof=" << imported_report.published_registry_proof
        << " legacy_bootstrap=" << imported_report.exact_legacy_bootstrap
        << " local_full_compatibility=" << imported.compatibility.has_published_compatibility() << '\n';
    require(import_status == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported &&
        imported.ready && imported.private_registry && imported_report.legacy_exact_value_validated &&
        imported_report.legacy_semantic_equivalence_verified && imported_report.published_registry_proof &&
        !imported.compatibility.has_published_compatibility(),
        "origin must use the real complete exact import and Published seal without a local full compatibility receipt");
    registry.swap(*imported.private_registry);
    GpuPaintAuthorityCompatibilityReceipt no_topology;
    require(registry.compatibility_history_receipt(request.key,
        GpuPaintAuthorityCompatibilityHistoryPosition::Current, no_topology, project) != GpuPaintAuthorityProjectStatus::Ready,
        "initial import must not be disguised as a full topology history receipt");
    const auto store_receipt = imported.store.store.snapshot_receipt();
    auto archive = CanonicalPageSource::create(store_receipt, request.facet_count);
    auto origin_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive && GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, store_receipt,
        imported.store.store.revision(), store_receipt.identity(), request.facet_count,
        store_receipt.snapshot().default_state, *origin_receipt), "real imported Store projection receipt");
    f.page_owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport shadow;
    require(f.page_owner->seed_store_projection(origin_receipt, imported.store.store.revision(), store_receipt.identity(),
        store_receipt.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "real imported StoreProjection origin owner");
    f.baseline = f.page_owner->current_page_baseline();
    // The actual mesh-only prewarm installed by Fixture is a required input
    // to the later Page final producer. Retain that derived cache, but never
    // publish a full topology receipt for the initial exact-import origin.
    require(!f.compatibility.has_published_compatibility(),
        "cache-only source topology must not add a fabricated initial Published annotation proof");
    const auto origin = f.baseline;
    const auto origin_value = f.page_owner->current();
    const auto origin_token = imported_report.annotation_token;
    require(origin.valid() && !origin.page_authority && origin.cpu_store_fallback_available &&
        origin.compatibility_identity_available && origin_value->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
        f.page_owner->history_size() == 0u && !f.page_owner->page_authority_active() &&
        gpu_paint_page_close_publication_current(registry, request.key, f.page_owner, origin, origin_token),
        "initial imported Store proof must permit unchanged close without granting Page authority");
    Model origin_model(f.model);
    metrics.sample_host("exact_import_published_store_projection_origin", surface_paint_host_memory().stats().used_bytes);
    publish_next_page(f, 11u, 5u);
    const auto first_token = publish_origin_successor(f, registry);
    const auto first = f.baseline; const auto first_value = f.page_owner->current();
    Model first_model(f.model);
    publish_next_page(f, 12u, 6u);
    {
        std::shared_ptr<GpuPaintCanonicalStoreOwner> prior_owner;std::shared_ptr<const GpuPaintCanonicalStoreValue> prior_value;
        GpuPaintAuthorityCompatibilityReceipt prior_receipt;
        require(registry.lease_published_page_checkpoint_for_painter(request.key,first.root_count,1u,1u,first_token,
            prior_owner,prior_value,prior_receipt,project)==GpuPaintAuthorityProjectStatus::Ready&&prior_owner==f.page_owner&&
            prior_value==first_value&&f.page_owner->history_cursor()==2u&&f.page_owner->current()!=first_value,
            "owner-ahead unpublished current Page must not invalidate the still-retained actual previous Published checkpoint");
    }
    const auto second_token = publish_origin_successor(f, registry);
    const auto second = f.baseline; const auto second_value = f.page_owner->current();
    Model second_model(f.model);
    require(first_token != origin_token && second_token != first_token && second_token != origin_token &&
        f.page_owner->page_authority_active() && f.page_owner->history_size() == 2u && f.page_owner->history_cursor() == 2u,
        "two real successor Page publications must retain the initially imported origin");
    metrics.sample_host("two_native_pages_and_model_snapshots_published", surface_paint_host_memory().stats().used_bytes);

    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction, const Model& snapshot,
        const GpuPaintCanonicalPageBaseline& expected, uint64_t expected_token, bool is_origin) {
        f.volume->mmu_segmentation_facets.assign(snapshot.objects.front()->volumes.front()->mmu_segmentation_facets);
        const auto payload = f.volume->mmu_segmentation_facets.get_data();
        const auto epoch = f.volume->mmu_segmentation_facets.timestamp();
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        require(f.page_owner->prepare_page_history_transition(direction, preflight, target, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && preflight.armed() && target.receipt == expected.receipt &&
            target.archive == expected.archive && target.revision == expected.revision,
            "application Model annotation reload must select the actual adjacent retained target without switching it");
        const auto before = f.page_owner->current(); const auto cursor = f.page_owner->history_cursor();
        std::shared_ptr<GpuPaintCanonicalStoreOwner> leased_owner;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> checkpoint;
        GpuPaintAuthorityCompatibilityReceipt receipt;
        auto rejected_owner=f.page_owner;
        auto rejected_value=before;
        GpuPaintAuthorityCompatibilityReceipt rejected_receipt;
        GpuPaintAuthorityProjectReport rejected_report;
        require(registry.lease_published_page_checkpoint_for_painter(request.key,target.root_count,
            target.revision.mesh_revision,target.revision.domain_revision,expected_token^1u,
            rejected_owner,rejected_value,rejected_receipt,rejected_report)!=GpuPaintAuthorityProjectStatus::Ready&&
            gpu_paint_page_history_annotation_project_admission(rejected_report)==GpuPaintHierarchyCompatibilityAdmission::Rejected&&
            !gpu_paint_page_history_annotation_automatic_retry(gpu_paint_page_history_annotation_project_admission(rejected_report))&&
            rejected_owner==f.page_owner&&rejected_value==before&&f.page_owner->current()==before&&
            f.page_owner->history_cursor()==cursor&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
            f.volume->mmu_segmentation_facets.get_data()==payload,
            "real invalid checkpoint token must reject atomically without automatic infinite preparation");
        const auto leased = registry.lease_published_page_checkpoint_for_painter(request.key, target.root_count,
            target.revision.mesh_revision, target.revision.domain_revision, expected_token,
            leased_owner, checkpoint, receipt, project);
        std::cout << "ImportedOriginHistoryLease is_origin=" << is_origin << " status=" << unsigned(leased)
            << " core_status=" << unsigned(project.core_status) << " target_page_authority=" << target.page_authority
            << " current_page_authority=" << f.page_owner->page_authority_active() << " history=" << f.page_owner->history_size()
            << " cursor=" << cursor << " model_token=" << expected_token << " topology_present=" << bool(receipt.topology) << '\n';
        if (is_origin && leased != GpuPaintAuthorityProjectStatus::Ready)
            require(false, "IMPORTED_PROJECTION_ORIGIN_HISTORY_RED: real Published exact-import origin lost its checkpoint after native Page successors; legal Model Undo cannot prepare its annotation baseline");
        require(leased == GpuPaintAuthorityProjectStatus::Ready && leased_owner == f.page_owner && checkpoint &&
            receipt.annotation_token == expected_token, "actual restored Model token must lease its own original Published checkpoint");
        require(gpu_paint_page_history_annotation_project_admission(project)==GpuPaintHierarchyCompatibilityAdmission::Ready,
            "actual qualified Published checkpoint is ready under the shared History outcome policy");
        if(is_origin){
            require(receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin&&
                !receipt.topology&&!receipt.canonical_topology&&receipt.source_topology_hash==0u&&
                receipt.barrier.barrier_version==kSurfacePaintExactImportBarrierVersion,
                "typed exact-import origin proof must retain its genuine v2 seal without fabricated topology");
            GpuPaintAuthorityCompatibilityReceipt full_only;
            require(registry.compatibility_history_receipt(request.key,GpuPaintAuthorityCompatibilityHistoryPosition::Current,
                full_only,rejected_report)!=GpuPaintAuthorityProjectStatus::Ready||
                full_only.proof_kind==GpuPaintAuthorityCompatibilityProofKind::FullTopology,
                "Scene full-compatibility consumers must not mistake an imported-origin proof for a topology receipt");
            GpuPaintHierarchyCompatibilityOwner empty,empty_prepared;
            GpuPaintHierarchyCompatibilityReport empty_report;
            require(gpu_paint_prepare_published_page_history_baseline(registry,request.key,f.page_owner,target,*f.volume,
                f.volume->mesh_ptr(),epoch,empty,empty_prepared,empty_report)==GpuPaintHierarchyCompatibilityStatus::Published&&
                empty_prepared.published_annotation_token()==expected_token&&f.page_owner->current()==before&&
                f.volume->mmu_segmentation_facets.timestamp()==epoch,
                "a local-empty reentry compatibility cache must still prepare the actual registered Published imported-origin proof");
        } else require(receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::FullTopology&&receipt.topology&&receipt.canonical_topology,
            "native Page historical publication retains its real complete topology receipt");
        GpuPaintCanonicalStoreHistoryPreflight source_preflight;
        GpuPaintCanonicalPageBaseline source;
        require(f.page_owner->prepare_page_history_transition_to_value(checkpoint, source_preflight, source, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && source_preflight.armed() && source.receipt == target.receipt,
            "owner-selected published predecessor must be the adjacent exact target");
        GpuPaintHierarchyCompatibilityOwner prepared;
        GpuPaintHierarchyCompatibilityReport compatibility;
        const auto status = gpu_paint_prepare_published_page_history_baseline(registry, request.key, f.page_owner, source,
            *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, prepared, compatibility);
        require(gpu_paint_page_history_annotation_compatibility_admission(status)==GpuPaintHierarchyCompatibilityAdmission::Ready&&
            gpu_paint_page_history_annotation_automatic_retry(GpuPaintHierarchyCompatibilityAdmission::Ready),
            "actual completed private annotation baseline is ready under the production outcome policy");
        if (is_origin && status != GpuPaintHierarchyCompatibilityStatus::Published)
            require(false, "IMPORTED_PROJECTION_ORIGIN_HISTORY_RED: exact imported origin checkpoint cannot prepare the private annotation baseline");
        require(status == GpuPaintHierarchyCompatibilityStatus::Published && prepared.published_annotation_token() == expected_token &&
            f.page_owner->current() == before && f.page_owner->history_cursor() == cursor &&
            f.volume->mmu_segmentation_facets.timestamp() == epoch && f.volume->mmu_segmentation_facets.get_data() == payload,
            "private annotation preparation must preserve Model/owner/cursor until both proofs are ready");
        GpuPaintAuthorityProjectRegistry private_registry(registry);
        GpuPaintAuthorityCompatibilityHistoryReuse reuse;
        require(private_registry.rebind_published_page_checkpoint_for_painter(request.key, f.page_owner, checkpoint,
            target, expected_token, reuse, project) == GpuPaintAuthorityProjectStatus::Applied,
            "private Registry checkpoint rebind must qualify the exact retained origin or Page target");
        require(f.page_owner->commit_history_transition(preflight, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "commit the actual prepared adjacent history transition");
        f.compatibility = std::move(prepared); registry.swap(private_registry); f.baseline = target;
        require(f.page_owner->current_page_baseline().receipt == expected.receipt && f.page_owner->history_size() == 2u &&
            gpu_paint_page_close_publication_current(registry, request.key, f.page_owner, f.baseline, expected_token),
            "application Undo/Redo must restore the exact Published close proof without new compatibility conversion");
        metrics.sample_host(is_origin ? "application_undo_imported_projection_origin_prepared_and_committed" :
            "application_page_history_prepared_and_committed", surface_paint_host_memory().stats().used_bytes);
    };
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, first_model, first, first_token, false);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, origin_model, origin, origin_token, true);
    require(f.page_owner->current() == origin_value && !f.page_owner->page_authority_active() &&
        f.page_owner->history_cursor() == 0u && f.page_owner->history_size() == 2u &&
        f.volume->mmu_segmentation_facets.timestamp() == original_epoch &&
        f.volume->mmu_segmentation_facets.get_data() == original_annotation,
        "Undo to StoreProjection keeps its original authority class, Model payload/epoch and both native redo entries");
    GpuPaintAuthorityCompatibilityReceipt scene_full_receipt;
    require(registry.compatibility_history_receipt(request.key,GpuPaintAuthorityCompatibilityHistoryPosition::Current,
        scene_full_receipt,project)==GpuPaintAuthorityProjectStatus::NotApplicable,
        "registered typed imported-origin proof is deliberately unavailable to full-topology Scene receipt consumers");
    GpuPaintAuthorityRuntimeRestoreCandidate restored;
    GpuPaintAuthorityRuntimeRestoreReport restored_report;
    require(gpu_paint_prepare_authority_runtime_restore(registry, f.volume->mesh(), f.volume->mmu_segmentation_facets,
        request, restored, restored_report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
        restored.page_owner == f.page_owner && restored.page_baseline.receipt == origin.receipt && !restored.entry_import &&
        !restored_report.imported_new_epoch && f.page_owner->history_size() == 2u && f.page_owner->history_cursor() == 0u,
        "unchanged close/reentry must reuse the exact imported-origin history owner rather than decode a new epoch");
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, first_model, first, first_token, false);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, second_model, second, second_token, false);
    require(f.page_owner->current() == second_value && f.page_owner->history_cursor() == 2u &&
        f.page_owner->history_size() == 2u && f.page_owner->page_authority_active() && first_value != second_value,
        "origin handoff must retain usable native redo to both complete Page values");
    std::cout << "ImportedOriginHistoryResult actual_runtime_import=1 origin_initial_topology_receipt=0 two_native_pages=1"
        << " model_annotation_assign=1 private_annotation_baseline=1 registry_rebind=1 exact_origin_class=1"
        << " close_reentry_same_owner=1 undo2_redo2=1 history=2 original_annotation_preserved=1 actual_plater_wx=0\n";
}

struct ExactImportProjectionFixture {
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityRuntimeRestoreRequest request;
    GpuPaintSparseHierarchyStoreOwner imported;
    uint64_t token=0u;
    ExactImportProjectionFixture() {
        TriangleSelector painted(f.mesh);painted.set_facet(10,EnforcerBlockerType(2));
        f.volume->mmu_segmentation_facets.set_serialized(painted.serialize());
        GpuPaintAuthorityProjectReport project;
        require(registry.reset_project(f.model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"upgrade exact import project");
        request.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        request.key.project_identity=f.model.id().id;request.key.object_id=f.model.objects.front()->id().id;
        request.key.volume_id=f.volume->id().id;request.key.mesh_hash=f.mesh_hash;
        request.facet_count=uint32_t(f.mesh.facets_count());request.new_epoch_revision={1u,1u,10u,0u};request.structural_node_budget=1024u;
        GpuPaintAuthorityRuntimeRestoreCandidate candidate;GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry,f.volume->mesh(),f.volume->mmu_segmentation_facets,
            request,candidate,report)==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&candidate.ready&&candidate.private_registry&&
            report.legacy_exact_value_validated&&report.legacy_semantic_equivalence_verified&&report.published_registry_proof&&
            !candidate.compatibility.has_published_compatibility(),"upgrade origin uses actual exact import without full topology proof");
        registry.swap(*candidate.private_registry);imported=candidate.store;token=report.annotation_token;
        const auto receipt=imported.store.snapshot_receipt();auto archive=CanonicalPageSource::create(receipt,request.facet_count);
        auto projection=std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,receipt,imported.store.revision(),
            receipt.identity(),request.facet_count,receipt.snapshot().default_state,*projection),"upgrade actual StoreProjection receipt");
        f.page_owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
        require(f.page_owner->seed_store_projection(projection,imported.store.revision(),receipt.identity(),receipt.hierarchy_shared(),8u,shadow)==
            GpuPaintCanonicalStoreShadowStatus::Seeded,"upgrade exact imported owner");
        f.baseline=f.page_owner->current_page_baseline();
    }
    void upgrade(const char* phase,GpuPaintTest::CaseMetrics& metrics) {
        auto& annotation=f.volume->mmu_segmentation_facets;
        const Model saved_model(f.model);
        const auto& saved_annotation=saved_model.objects.front()->volumes.front()->mmu_segmentation_facets;
        const auto saved_payload=annotation.get_data();const auto epoch=annotation.timestamp();
        const bool had_published_baseline=f.compatibility.has_published_compatibility();
        require(!had_published_baseline||(f.compatibility.published_annotation_token()==token&&
            f.compatibility.published_annotation_timestamp()==epoch&&f.compatibility.published_annotation_matches(annotation)),
            "an existing local Published baseline must be the genuine same annotation value and epoch");
        const auto before=f.page_owner->current();const auto cursor=f.page_owner->history_cursor(),history=f.page_owner->history_size();
        auto candidate=candidate_for(f,imported);const auto claim=claim_for(f,candidate);const auto publication=publication_for(claim,candidate);
        require(candidate.annotation_token()==token&&candidate.source_annotation_timestamp()==epoch,
            "independent full candidate must capture the genuine same imported Model value and live epoch");
        GpuPaintAuthorityProjectReport project;
        GpuPaintAuthorityProjectRegistry wrong_token(registry);
        require(wrong_token.claim_canonical_page_projection(claim,f.page_owner,f.baseline,imported,candidate,token^1u,project)!=
            GpuPaintAuthorityProjectStatus::Applied&&gpu_paint_page_history_annotation_project_admission(project)==
                GpuPaintHierarchyCompatibilityAdmission::Rejected&&!gpu_paint_page_history_annotation_automatic_retry(
                    gpu_paint_page_history_annotation_project_admission(project))&&candidate.ready(),
            "unknown Model token cannot strengthen an imported seal or schedule an endless retry");
        auto foreign=imported;SurfacePaintSparseStructuralStore independent;
        require(SurfacePaintSparseStructuralStore::build_shared_verified(imported.store.revision(),imported.store.node_budget(),
            std::make_shared<const SurfacePaintSparseHierarchy>(imported.store.hierarchy()),imported.store.identity(),independent)==
                SurfacePaintSparseStructuralStoreStatus::Applied,"upgrade independent equal hierarchy control");
        foreign.store=std::move(independent);GpuPaintAuthorityProjectRegistry wrong_owner(registry);
        require(wrong_owner.claim_canonical_page_projection(claim,f.page_owner,f.baseline,foreign,candidate,token,project)!=
            GpuPaintAuthorityProjectStatus::Applied&&candidate.ready(),"equal hashes cannot replace exact imported hierarchy ownership");
        auto wrong_mesh=claim;wrong_mesh.key.mesh_hash^=1u;wrong_mesh.authority.mesh_hash=wrong_mesh.key.mesh_hash;
        GpuPaintAuthorityProjectRegistry wrong_scope(registry);
        require(wrong_scope.claim_canonical_page_projection(wrong_mesh,f.page_owner,f.baseline,imported,candidate,token,project)!=
            GpuPaintAuthorityProjectStatus::Applied&&candidate.ready(),"foreign mesh cannot upgrade an origin seal");
        // Claim is deliberately Model-epoch agnostic. Complete a private claim
        // and Registry publication, then exercise the real final compatibility
        // epoch guard before any live Registry swap.
        GpuPaintAuthorityProjectRegistry stale(registry);
        require(stale.claim_canonical_page_projection(claim,f.page_owner,f.baseline,imported,candidate,token,project)==
            GpuPaintAuthorityProjectStatus::Applied&&stale.publish(publication,project)==GpuPaintAuthorityProjectStatus::Applied,
            "valid same-origin proof may be staged privately before final Model epoch guard");
        TriangleSelector changed(f.mesh);changed.deserialize(saved_payload,true);changed.set_facet(10,EnforcerBlockerType(3));
        require(annotation.set_serialized(changed.serialize())&&annotation.set_serialized(saved_payload)&&annotation.timestamp()!=epoch,
            "real Model mutations restore the same token at a newer annotation epoch");
        GpuPaintHierarchyCompatibilityReport compatibility_report;
        require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility,candidate,imported.store,f.mesh,
            annotation,nullptr,compatibility_report)==GpuPaintHierarchyCompatibilityStatus::CandidateStale&&
            compatibility_report.stale_reason==GpuPaintHierarchyCompatibilityStaleReason::LiveAnnotationMismatch&&candidate.ready()&&
            f.page_owner->current()==before&&f.page_owner->history_cursor()==cursor&&f.page_owner->history_size()==history&&
            gpu_paint_page_close_publication_current(registry,request.key,f.page_owner,f.baseline,token),
            "stale final Model epoch must preserve live exact-import Registry and owner without publishing a private upgrade");
        annotation.assign(saved_annotation);
        GpuPaintAuthorityProjectRegistry prepared(registry);
        require(prepared.claim_canonical_page_projection(claim,f.page_owner,f.baseline,imported,candidate,token,project)==
            GpuPaintAuthorityProjectStatus::Applied&&prepared.publish(publication,project)==GpuPaintAuthorityProjectStatus::Applied&&
            gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility,candidate,imported.store,f.mesh,annotation,nullptr,
                compatibility_report)==GpuPaintHierarchyCompatibilityStatus::Published,"same exact imported origin can publish an independently sealed stronger topology proof");
        registry.swap(prepared);
        GpuPaintAuthorityCompatibilityReceipt receipt;
        const auto receipt_status=registry.compatibility_history_receipt(request.key,GpuPaintAuthorityCompatibilityHistoryPosition::Current,receipt,project);
        const bool close_current=gpu_paint_page_close_publication_current(registry,request.key,f.page_owner,f.baseline,token);
        const bool epoch_contract=had_published_baseline?
            (!compatibility_report.annotation_changed&&compatibility_report.annotation_unchanged&&annotation.timestamp()==epoch):
            (compatibility_report.annotation_changed&&!compatibility_report.annotation_unchanged&&annotation.timestamp()>epoch);
        const bool published_epoch_current=f.compatibility.published_annotation_timestamp()==annotation.timestamp()&&
            f.compatibility.published_annotation_matches(annotation);
        uint64_t actual_token=0u;const bool token_valid=gpu_paint_authority_annotation_token(annotation.get_data(),actual_token);
        std::cout<<"ImportedOriginFullUpgradeDiagnostics phase="<<phase<<" receipt_status="<<unsigned(receipt_status)
            <<" core_status="<<unsigned(project.core_status)<<" proof_kind="<<unsigned(receipt.proof_kind)
            <<" topology="<<bool(receipt.topology)<<" canonical_topology="<<bool(receipt.canonical_topology)
            <<" topology_hash="<<receipt.source_topology_hash<<" barrier_version="<<receipt.barrier.barrier_version
            <<" receipt_token_equal="<<(receipt.annotation_token==token)<<" actual_token_valid="<<token_valid
            <<" actual_token_equal="<<(actual_token==token)<<" owner_equal="<<(f.page_owner->current()==before)
            <<" page_authority="<<f.page_owner->page_authority_active()<<" cursor_equal="<<(f.page_owner->history_cursor()==cursor)
            <<" history_equal="<<(f.page_owner->history_size()==history)<<" epoch_before="<<epoch<<" epoch_after="<<annotation.timestamp()
            <<" payload_equal="<<(annotation.get_data()==saved_payload)<<" close_current="<<close_current
            <<" bridge_annotation_changed="<<compatibility_report.annotation_changed
            <<" bridge_live_exact_match="<<compatibility_report.live_prepared_annotation_exact_match
            <<" initial_local_empty="<<!had_published_baseline<<" epoch_contract="<<epoch_contract
            <<" published_epoch_current="<<published_epoch_current<<'\n';
        require(receipt_status==GpuPaintAuthorityProjectStatus::Ready&&receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::FullTopology&&
            receipt.topology&&receipt.canonical_topology&&receipt.source_topology_hash!=0u&&receipt.barrier.barrier_version==
                kSurfacePaintCompatibilityBarrierVersion&&receipt.annotation_token==token&&
            f.page_owner->current()==before&&!f.page_owner->page_authority_active()&&f.page_owner->history_cursor()==cursor&&
            f.page_owner->history_size()==history&&epoch_contract&&published_epoch_current&&annotation.get_data()==saved_payload&&
            gpu_paint_page_close_publication_current(registry,request.key,f.page_owner,f.baseline,token),
            "FullTopology publication must preserve origin authority/payload/history and obey initial versus already-Published annotation epoch contract");
        metrics.sample_host(phase,surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ImportedOriginFullUpgrade phase="<<phase<<" actual_import=1 genuine_full_candidate=1 full_topology=1"
            <<" origin_page_authority=0 origin_shared_hierarchy=1 token_preserved=1 epoch_contract_verified=1"
            <<" initial_local_empty="<<!had_published_baseline<<" publication_touched_epoch="<<compatibility_report.annotation_changed
            <<" epoch_preserved="<<(annotation.timestamp()==epoch)<<" published_epoch_synchronized=1 history="<<history
            <<" unknown_token_rejected=1 equal_clone_rejected=1 foreign_mesh_rejected=1 final_epoch_rejected_atomic=1\n";
    }
};
static void exact_import_origin_full_topology_upgrade_and_rejection(GpuPaintTest::CaseMetrics& metrics) {
    ExactImportProjectionFixture initial;
    GpuPaintAuthorityProjectReport checkpoint_report,cpu_report;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> lease_owner;std::shared_ptr<const GpuPaintCanonicalStoreValue> lease_value;
    GpuPaintAuthorityCompatibilityReceipt receipt;
    require(initial.registry.lease_published_page_checkpoint_for_painter(initial.request.key,initial.request.facet_count,1u,1u,
        initial.token,lease_owner,lease_value,receipt,checkpoint_report)==GpuPaintAuthorityProjectStatus::NotApplicable,
        "initial real CPU registry lacks a registered Page publication");
    GpuPaintAuthorityProjectObservation observation;SurfacePaintAuthorityAdmissionToken admission;
    require(initial.registry.observe_volume(initial.request.key,initial.token,false,observation,cpu_report)==GpuPaintAuthorityProjectStatus::Ready&&
        initial.registry.admit_volume(observation,admission,cpu_report)==GpuPaintAuthorityProjectStatus::Ready&&
        gpu_paint_page_history_annotation_unpublished_predecessor_allowed(!initial.f.compatibility.has_published_compatibility(),checkpoint_report,cpu_report)&&
        !gpu_paint_page_history_annotation_unpublished_predecessor_allowed(false,checkpoint_report,cpu_report),
        "local-empty exception must depend on actual valid Published CPU admission");
    require(initial.registry.observe_volume(initial.request.key,initial.token^1u,false,observation,cpu_report)==GpuPaintAuthorityProjectStatus::Ready&&
        initial.registry.admit_volume(observation,admission,cpu_report)==GpuPaintAuthorityProjectStatus::CoreRejected&&
        !gpu_paint_page_history_annotation_unpublished_predecessor_allowed(!initial.f.compatibility.has_published_compatibility(),checkpoint_report,cpu_report)&&
        gpu_paint_page_history_annotation_project_admission(cpu_report)==GpuPaintHierarchyCompatibilityAdmission::Rejected&&
        !gpu_paint_page_history_annotation_automatic_retry(gpu_paint_page_history_annotation_project_admission(cpu_report)),
        "local-empty cannot bypass a real Published CPU token mismatch or schedule repeated preparation");
    initial.upgrade("initial_cpu_store_origin_stronger_proof",metrics);
    // A read-only warm CPU projection replaces a native Value while retaining
    // its exact Page receipt and history position. Test a held but nonretained
    // original, then retire it completely; both must choose the real replacement.
    ExactImportProjectionFixture replaced;
    publish_next_page(replaced.f,11u,5u);
    const auto first_token=publish_origin_successor(replaced.f,replaced.registry);
    const Model first_model(replaced.f.model);
    const auto first_baseline=replaced.f.page_owner->current_page_baseline();
    auto held_native=replaced.f.page_owner->current();
    std::weak_ptr<const GpuPaintCanonicalStoreValue> original_native=held_native;
    GpuPaintCanonicalStoreShadowReport projection_report;
    require(replaced.f.page_owner->require_cpu_store_projection(30000u,projection_report)!=nullptr,"real native warm projection completes");
    require(!original_native.expired()&&replaced.f.page_owner->current()!=held_native&&
        replaced.f.page_owner->current_page_baseline().receipt==first_baseline.receipt&&
        !replaced.f.page_owner->current()->compatibility_identity_available()&&replaced.f.page_owner->history_size()==1u,
        "real warm projection replaces the original Value while preserving the native Page and logical history");
    publish_next_page(replaced.f,12u,6u);publish_origin_successor(replaced.f,replaced.registry);
    replaced.f.volume->mmu_segmentation_facets.assign(first_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    GpuPaintCanonicalStoreHistoryPreflight projected_transition;GpuPaintCanonicalPageBaseline projected_target;
    require(replaced.f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,projected_transition,
        projected_target,projection_report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
        projected_target.receipt==first_baseline.receipt&&
        replaced.registry.lease_published_page_checkpoint_for_painter(replaced.request.key,projected_target.root_count,1u,1u,
            first_token,lease_owner,lease_value,receipt,checkpoint_report)==GpuPaintAuthorityProjectStatus::Ready&&
        lease_owner==replaced.f.page_owner&&lease_value&&lease_value!=held_native&&lease_value->page_baseline().receipt==first_baseline.receipt,
        "weak Published checkpoint must recover the actually retained warm replacement by full Page proof without an optional legacy identity");
    held_native.reset();
    const auto worker_retirement=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    while(!original_native.expired()&&std::chrono::steady_clock::now()<worker_retirement)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(original_native.expired()&&replaced.registry.lease_published_page_checkpoint_for_painter(replaced.request.key,
        projected_target.root_count,1u,1u,first_token,lease_owner,lease_value,receipt,checkpoint_report)==
            GpuPaintAuthorityProjectStatus::Ready&&lease_owner==replaced.f.page_owner&&lease_value&&
        lease_value->page_baseline().receipt==first_baseline.receipt,
        "retiring all external strong references must not change retained warm replacement checkpoint admission");
    GpuPaintHierarchyCompatibilityOwner projected_prepared;GpuPaintHierarchyCompatibilityReport projected_report;
    require(gpu_paint_prepare_published_page_history_baseline(replaced.registry,replaced.request.key,replaced.f.page_owner,projected_target,
        *replaced.f.volume,replaced.f.volume->mesh_ptr(),replaced.f.volume->mmu_segmentation_facets.timestamp(),replaced.f.compatibility,
        projected_prepared,projected_report)==GpuPaintHierarchyCompatibilityStatus::Published&&
        replaced.f.page_owner->history_cursor()==2u&&original_native.expired(),
        "recovered warm Page checkpoint must prepare its actual Model annotation privately while owner remains unchanged");
    std::cout<<"PublishedPageWarmProjectionLease original_value_expired=1 retained_replacement=1 optional_compat_identity=0"
        <<" full_page_proof=1 held_nonretained_original_control=1 annotation_baseline_prepared=1 owner_unchanged=1\n";
    metrics.sample_host("published_native_weak_checkpoint_after_warm_projection",surface_paint_host_memory().stats().used_bytes);
    ExactImportProjectionFixture returned;
    const Model original_model(returned.f.model);
    publish_next_page(returned.f,11u,5u);publish_origin_successor(returned.f,returned.registry);
    GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport shadow;
    require(returned.f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,preflight,target,shadow)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,"upgrade retained StoreProjection predecessor");
    returned.f.volume->mmu_segmentation_facets.assign(original_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    GpuPaintHierarchyCompatibilityOwner prepared;GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_published_page_history_baseline(returned.registry,returned.request.key,returned.f.page_owner,target,
        *returned.f.volume,returned.f.volume->mesh_ptr(),returned.f.volume->mmu_segmentation_facets.timestamp(),returned.f.compatibility,
        prepared,compatibility_report)==GpuPaintHierarchyCompatibilityStatus::Published,"upgrade Undo real typed imported-origin annotation baseline");
    require(returned.registry.lease_published_page_checkpoint_for_painter(returned.request.key,target.root_count,1u,1u,returned.token,
        lease_owner,lease_value,receipt,checkpoint_report)==GpuPaintAuthorityProjectStatus::Ready&&
        receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin,
        "Undo upgrade starts with a genuine typed imported-origin checkpoint");
    GpuPaintAuthorityProjectRegistry rebound(returned.registry);GpuPaintAuthorityCompatibilityHistoryReuse reuse;
    require(rebound.rebind_published_page_checkpoint_for_painter(returned.request.key,returned.f.page_owner,lease_value,target,
        returned.token,reuse,checkpoint_report)==GpuPaintAuthorityProjectStatus::Applied&&
        returned.f.page_owner->commit_history_transition(preflight,shadow)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "upgrade actual Undo commit and Registry rebind");
    returned.f.baseline=target;returned.f.compatibility=std::move(prepared);returned.registry.swap(rebound);
    returned.upgrade("returned_registered_page_origin_stronger_proof",metrics);
}

// Real Page/Store/compatibility regression for the three binary annotation channels.
// Existing MMU fixtures and their state coverage remain unchanged.
static void publish_binary_target_page(Fixture& f, uint64_t commit, bool invert)
{
    const auto previous = f.baseline;
    const auto source = previous.archive->source_page_capacity;
    const auto input_base = source + previous.archive->page_capacity();
    GpuPaintArchivePage page{};
    for (unsigned child = 0u; child < 4u; ++child) {
        page[child * 4u] = 1u + ((child + unsigned(invert)) % 2u);
        page[child * 4u + 1u] = 1u; page[child * 4u + 2u] = UINT32_MAX;
    }
    page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
    const auto archive = GpuPaintWorkingPageArchive::prepare(previous.archive, previous.root_count, source,
        {{input_base, {0u}, {{255u, 3u, input_base, 7u}}, {page}}});
    auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    const SurfacePaintRevision revision{1u, 1u, commit, commit - 1u};
    require(archive && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
        archive, revision, previous.root_count, previous.default_state, previous.revision.commit_revision,
        1u, previous.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "binary annotation Page receipt");
    GpuPaintCanonicalStoreShadowReport report;
    auto retention = f.page_owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(f.page_owner->publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
        8u, retention, transaction, report) == GpuPaintCanonicalStoreShadowStatus::Published &&
        f.page_owner->commit_page_publication(transaction), "publish binary annotation Page");
    f.baseline = f.page_owner->current_page_baseline();
}

static void seed_binary_target_fixture(Fixture& f, SurfacePaintAnnotationTarget target)
{
    const auto origin = CanonicalPageSource::create_default(uint32_t(f.mesh.facets_count()), SurfacePaintState::Unpainted);
    f.page_owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalStoreShadowReport report;
    require(f.page_owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
        origin, {1u, 1u, 10u, 0u}), 8u, report) == GpuPaintCanonicalStoreShadowStatus::Seeded, "binary target origin");
    f.baseline = f.page_owner->current_page_baseline();
    publish_binary_target_page(f, 11u, false);
    for (auto other : surface_paint_annotation_targets) {
        if (other == target) continue;
        TriangleSelector selector(f.mesh);
        selector.set_facet(2 + int(other), EnforcerBlockerType(1 + unsigned(other) % 2u));
        require(f.volume->surface_paint_annotation(other).set_serialized(selector.serialize()),
            "seed distinct untouched annotation channel");
    }
}

static void require_target_channels_unchanged(const Fixture& f, const Model& snapshot, SurfacePaintAnnotationTarget except)
{
    const auto& original = *snapshot.objects.front()->volumes.front();
    for (auto target : surface_paint_annotation_targets) {
        if (target == except) continue;
        const auto& a = f.volume->surface_paint_annotation(target);
        const auto& b = original.surface_paint_annotation(target);
        require(a.get_data() == b.get_data() && a.timestamp() == b.timestamp(),
            "another annotation channel changed payload or timestamp");
    }
}

static GpuPaintHierarchyCompatibilityCandidate candidate_for_target(Fixture& f,
    const GpuPaintSparseHierarchyStoreOwner& store, SurfacePaintAnnotationTarget target)
{
    auto request = f.request(); request.store_identity = store.store.identity();
    request.source_annotation_timestamp = f.volume->surface_paint_annotation(target).timestamp();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility,
        store.store, f.mesh, request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "prepare real binary-target compatibility candidate");
    return candidate;
}

static uint64_t publish_target_projection(Fixture& f, GpuPaintAuthorityProjectRegistry& registry,
    SurfacePaintAnnotationTarget target, GpuPaintAuthorityModelVolumeKey& key)
{
    auto store = projection_for(f); auto candidate = candidate_for_target(f, store, target);
    auto claim = claim_for(f, candidate); claim.key.annotation_target = target; key = claim.key;
    auto& annotation = f.volume->surface_paint_annotation(target);
    uint64_t loaded_token = 0u;
    require(gpu_paint_authority_annotation_token(annotation.get_data(), loaded_token), "target loaded Model token");
    const auto token = candidate.annotation_token();
    GpuPaintAuthorityProjectReport project;
    require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline, store,
        candidate, loaded_token, project) == GpuPaintAuthorityProjectStatus::Applied,
        "NON_MMU_CLOSE_RED: matching target Registry must accept its exact Page Store projection");
    require(registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied,
        "publish exact target Registry receipt");
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, store.store,
        f.mesh, annotation, nullptr, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published &&
        gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, token),
        "target FacetsAnnotation publication must qualify the close barrier");
    TriangleSelector decoded(f.mesh); decoded.deserialize(annotation.get_data(), true);
    require(decoded.serialize() == annotation.get_data() && !decoded.get_facets(EnforcerBlockerType::ENFORCER).indices.empty() &&
        !decoded.get_facets(EnforcerBlockerType::BLOCKER).indices.empty(), "CPU selector must round-trip both binary states");
    for (const auto& triangle : decoded.get_triangles())
        if (triangle.valid() && !triangle.is_split())
            require(unsigned(triangle.get_state()) <= 2u, "binary fixture leaked an MMU-only material state");
    return token;
}

static void target_projection_close_history_roundtrip(SurfacePaintAnnotationTarget target, GpuPaintTest::CaseMetrics& metrics)
{
    Fixture f; seed_binary_target_fixture(f, target); const Model untouched(f.model);
    GpuPaintAuthorityProjectRegistry registry(target); GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied, "target project Registry");
    GpuPaintAuthorityModelVolumeKey key;
    const auto first_token = publish_target_projection(f, registry, target, key);
    const auto first_baseline = f.baseline; const Model first_model(f.model);
    require_target_channels_unchanged(f, untouched, target);
    publish_binary_target_page(f, 12u, true);
    const auto second_token = publish_target_projection(f, registry, target, key);
    const auto second_baseline = f.baseline; const Model second_model(f.model);
    require(first_token != second_token, "binary successor must change actual visible annotation");
    require_target_channels_unchanged(f, untouched, target);
    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction, const Model& snapshot,
        const GpuPaintCanonicalPageBaseline& expected, uint64_t token) {
        auto& annotation = f.volume->surface_paint_annotation(target);
        annotation.assign(snapshot.objects.front()->volumes.front()->surface_paint_annotation(target));
        const auto data = annotation.get_data(); const auto epoch = annotation.timestamp();
        const auto before = f.page_owner->current(); const auto cursor = f.page_owner->history_cursor();
        GpuPaintCanonicalStoreHistoryPreflight transition; GpuPaintCanonicalPageBaseline restored;
        GpuPaintCanonicalStoreShadowReport shadow;
        require(f.page_owner->prepare_page_history_transition(direction, transition, restored, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && restored.receipt == expected.receipt,
            "actual target owner prepares adjacent history checkpoint");
        GpuPaintHierarchyCompatibilityOwner lower_prepared; GpuPaintHierarchyCompatibilityReport compatibility;
        require(gpu_paint_prepare_published_page_history_baseline(registry, key, f.page_owner, restored,
            *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, lower_prepared, compatibility) ==
                GpuPaintHierarchyCompatibilityStatus::Published && lower_prepared.published_annotation_token() == token,
            "NON_MMU_HISTORY_RED: matching target must prepare its Published Page annotation baseline");
        GpuPaintHierarchyCompatibilityOwner prepared; std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
        GpuPaintPageHistoryAnnotationPreparationReport preparation;
        require(gpu_paint_prepare_page_history_annotation_baseline(registry, key, f.page_owner, restored,
            *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, prepared, private_registry,
            preparation, project, compatibility) == GpuPaintHierarchyCompatibilityAdmission::Ready &&
            preparation.baseline_rebound && preparation.registry_rebound && private_registry &&
            prepared.published_annotation_token() == token && f.page_owner->current() == before &&
            f.page_owner->history_cursor() == cursor && annotation.timestamp() == epoch && annotation.get_data() == data,
            "private history preparation must preserve live Model, Page owner and cursor");
        require(f.page_owner->commit_history_transition(transition, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "commit actual binary target history transition");
        f.baseline = restored; f.compatibility = std::move(prepared); registry.swap(*private_registry);
        require(gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, token),
            "target history must retain exact close and reentry qualification");
        TriangleSelector decoded(f.mesh); decoded.deserialize(annotation.get_data(), true);
        require(decoded.serialize() == data, "restored CPU annotation round-trip");
        require_target_channels_unchanged(f, untouched, target);
    };
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, first_model, first_baseline, first_token);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, second_model, second_baseline, second_token);
    metrics.sample_host("target_projection_publish_undo_redo_cpu_roundtrip", surface_paint_host_memory().stats().used_bytes);
    std::cout << "NonMmuCloseHistory target=" << surface_paint_annotation_target_name(target)
        << " state1_and_state2=1 page_store_projection=1 target_annotation_published=1 history_baselines=2"
        << " actual_owner_undo_redo=1 other_three_channels_unchanged=1 cpu_roundtrip=1 actual_plater_wx=0\n";
}

static void target_projection_rejection_atomic(bool invalid_target, GpuPaintTest::CaseMetrics& metrics)
{
    const auto target = SurfacePaintAnnotationTarget::Seam;
    Fixture f; seed_binary_target_fixture(f, target); const Model untouched(f.model);
    auto store = projection_for(f); auto candidate = candidate_for_target(f, store, target);
    const auto valid_claim = claim_for(f, candidate);
    GpuPaintAuthorityProjectRegistry registry(invalid_target ? target : SurfacePaintAnnotationTarget::FdmSupports);
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied, "negative partition project");
    uint64_t loaded_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->surface_paint_annotation(target).get_data(), loaded_token), "negative target token");
    const auto before = f.page_owner->current(); const auto cursor = f.page_owner->history_cursor();
    const auto history = f.page_owner->history_size();
    const auto reject_claim = [&](unsigned raw_target) {
        auto claim = valid_claim; claim.key.annotation_target = static_cast<SurfacePaintAnnotationTarget>(raw_target);
        require(registry.claim_canonical_page_projection(claim, f.page_owner, f.baseline, store, candidate, loaded_token, project) ==
            GpuPaintAuthorityProjectStatus::InvalidInput && registry.authority_volume_count() == 0u && candidate.ready() &&
            f.page_owner->current() == before && f.page_owner->history_cursor() == cursor && f.page_owner->history_size() == history,
            "wrong partition or invalid target must reject without consuming Page/candidate/history");
        require_target_channels_unchanged(f, untouched, static_cast<SurfacePaintAnnotationTarget>(255u));
    };
    if (invalid_target) { reject_claim(4u); reject_claim(255u); }
    else reject_claim(unsigned(target));

    // Establish genuine Published checkpoints before testing either history
    // entry point. Invalid scope must not be confused with missing history.
    GpuPaintAuthorityProjectRegistry published(target);
    require(published.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "negative history valid target project");
    GpuPaintAuthorityModelVolumeKey valid_key;
    const auto first_token = publish_target_projection(f, published, target, valid_key);
    const auto first_baseline = f.baseline; const Model first_model(f.model);
    publish_binary_target_page(f, 12u, true);
    const auto second_token = publish_target_projection(f, published, target, valid_key);
    require(first_token != second_token, "negative history requires two distinct genuine publications");
    auto& annotation = f.volume->surface_paint_annotation(target);
    annotation.assign(first_model.objects.front()->volumes.front()->surface_paint_annotation(target));
    const Model history_model(f.model);
    const auto current = f.page_owner->current(); const auto current_cursor = f.page_owner->history_cursor();
    const auto current_history = f.page_owner->history_size(); const auto epoch = annotation.timestamp();
    const auto publication_count = f.compatibility.publication_count();
    GpuPaintHierarchyCompatibilityOwner valid_prepared;
    GpuPaintHierarchyCompatibilityReport compatibility;
    require(gpu_paint_prepare_published_page_history_baseline(published, valid_key, f.page_owner, first_baseline,
        *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, valid_prepared, compatibility) ==
            GpuPaintHierarchyCompatibilityStatus::Published && valid_prepared.published_annotation_token() == first_token,
        "negative history fixture has a valid retained target checkpoint");
    GpuPaintHierarchyCompatibilityOwner valid_combined;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> valid_private_registry;
    GpuPaintPageHistoryAnnotationPreparationReport preparation;
    require(gpu_paint_prepare_page_history_annotation_baseline(published, valid_key, f.page_owner, first_baseline,
        *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, valid_combined, valid_private_registry,
        preparation, project, compatibility) == GpuPaintHierarchyCompatibilityAdmission::Ready && valid_private_registry &&
        valid_combined.published_annotation_token() == first_token,
        "both genuine history preparation APIs accept the unmodified target scope");
    const auto reject_history = [&](unsigned raw_target) {
        auto bad_key = valid_key; bad_key.annotation_target = static_cast<SurfacePaintAnnotationTarget>(raw_target);
        const auto& bad_registry = invalid_target ? published : registry;
        GpuPaintHierarchyCompatibilityOwner lower_output = f.compatibility;
        GpuPaintHierarchyCompatibilityOwner combined_output = f.compatibility;
        auto private_registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(published);
        auto* const retained_registry = private_registry.get();
        const auto lower_token = lower_output.published_annotation_token();
        const auto lower_epoch = lower_output.published_annotation_timestamp();
        require(gpu_paint_prepare_published_page_history_baseline(bad_registry, bad_key, f.page_owner, first_baseline,
            *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, lower_output, compatibility) !=
                GpuPaintHierarchyCompatibilityStatus::Published &&
            lower_output.publication_count() == publication_count && lower_output.published_annotation_token() == lower_token &&
            lower_output.published_annotation_timestamp() == lower_epoch,
            "wrong partition or invalid target must not replace the private Published history baseline");
        require(gpu_paint_prepare_page_history_annotation_baseline(bad_registry, bad_key, f.page_owner, first_baseline,
            *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, combined_output, private_registry,
            preparation, project, compatibility) == GpuPaintHierarchyCompatibilityAdmission::Rejected &&
            combined_output.publication_count() == publication_count && combined_output.published_annotation_token() == second_token &&
            combined_output.published_annotation_timestamp() == lower_epoch && private_registry.get() == retained_registry &&
            private_registry->authority_volume_count() == published.authority_volume_count(),
            "rejected history scope must preserve both preexisting private outputs");
        require(f.page_owner->current() == current && f.page_owner->history_cursor() == current_cursor &&
            f.page_owner->history_size() == current_history && f.compatibility.publication_count() == publication_count &&
            f.compatibility.published_annotation_token() == second_token && candidate.ready() &&
            registry.authority_volume_count() == 0u && published.authority_volume_count() == 1u,
            "history scope rejection must preserve live Page/Registry/candidate/compatibility ownership");
        require_target_channels_unchanged(f, history_model, static_cast<SurfacePaintAnnotationTarget>(255u));
    };
    if (invalid_target) { reject_history(4u); reject_history(255u); }
    else reject_history(unsigned(target));
    metrics.sample_host("target_partition_rejected_atomic", surface_paint_host_memory().stats().used_bytes);
}

// Saving in the open painter publishes only the newest Page. The preceding
// application snapshot still contains the imported annotation, even when
// its actual paint value is a later, never-published Page (#18693).
static void save_unpublished_undo_target(unsigned strokes, GpuPaintTest::CaseMetrics& metrics, bool earlier_save = false)
{
    using Direction = GpuPaintCanonicalStoreHistoryDirection;
    using Admission = GpuPaintHierarchyCompatibilityAdmission;
    using History = GpuPaintCanonicalStoreShadowStatus;
    ExactImportProjectionFixture fixture;
    auto& f = fixture.f;
    auto& registry = fixture.registry;
    const auto& key = fixture.request.key;
    auto& annotation = f.volume->mmu_segmentation_facets;
    uint64_t source_token = fixture.token;
    if (earlier_save) {
        publish_next_page(f, f.baseline.revision.commit_revision + 1u, 7u);
        source_token = publish_origin_successor(f, registry);
    }
    const Model predecessor(f.model);
    const std::weak_ptr<const GpuPaintCanonicalStoreValue> origin = f.page_owner->current();
    const auto first_revision = f.baseline.revision.commit_revision;
    const auto horizon = f.page_owner->history_horizon();
    for (unsigned i = 1; i <= strokes; ++i)
        publish_next_page(f, first_revision + i, i % 2u ? 5u : 6u);
    const auto depth = f.page_owner->history_size();
    require(horizon == 8u && depth == (strokes > horizon ? horizon : strokes) &&
            origin.expired() == (strokes > horizon) && f.baseline.canonical_source &&
            f.baseline.canonical_source->receipt().hierarchy_shared() == fixture.imported.store.hierarchy_shared(),
            "fixture must retain the actual imported hierarchy, but not pin the evicted Page");
    const auto save = [&](bool after_undo) {
        const auto before = f.page_owner->current();
        const auto cursor = f.page_owner->history_cursor();
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport compatibility;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
                    f.request(), candidate, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
                "prepare a real Page Final candidate for the current Page");
        const auto token = candidate.annotation_token();
        if (after_undo) {
            GpuPaintAuthorityProjectRegistry invalid(registry);
            GpuPaintAuthorityProjectReport report;
            const auto status = invalid.claim_canonical_page(claim_for(f, candidate), f.page_owner,
                f.baseline, candidate, report, source_token ^ 1u);
            require((status == GpuPaintAuthorityProjectStatus::CoreRejected ||
                     status == GpuPaintAuthorityProjectStatus::InvalidInput) && candidate.ready() &&
                    f.page_owner->current() == before && f.page_owner->history_cursor() == cursor,
                    "a wrong live annotation token cannot authorize a backward claim");
        }
        const GpuPaintCompatibilityPublicationSource source =
            GpuPaintCompatibilityProjectPageFinalSource{f.page_owner, f.baseline, cursor, cursor};
        const auto attempt = gpu_paint_publish_compatibility(
            {registry, f.compatibility, key, f.mesh, annotation}, source, candidate);
        std::cout << "SaveUndoPage strokes=" << strokes << " cursor=" << cursor
                  << " stage=" << gpu_paint_compatibility_publication_stage_name(attempt.stage)
                  << " core=" << surface_paint_authority_obligation_status_name(attempt.registry_report.core_status) << '\n';
        require(attempt.status == GpuPaintCompatibilityPublicationStatus::Published &&
                attempt.compatibility_report.annotation_changed && !candidate.ready() &&
                f.compatibility.published_annotation_matches(annotation) &&
                f.compatibility.published_annotation_token() == token &&
                TriangleSelector::has_facets(annotation.get_data(), EnforcerBlockerType(after_undo ? 5 : 6)) &&
                f.page_owner->current() == before && f.page_owner->history_cursor() == cursor &&
                f.page_owner->history_size() == depth && !before->cpu_backed(),
                "Save As must publish the selected Page without dropping Redo or materializing a CPU Store");
        require_published(f, registry, key, token);
        return token;
    };
    const auto saved_token = save(false);
    const Model saved(f.model);
    const auto navigate = [&](Direction direction, const Model& model, uint64_t token) {
        const bool undo = direction == Direction::Undo;
        const auto before = f.page_owner->current();
        const auto cursor = f.page_owner->history_cursor();
        GpuPaintCanonicalStoreHistoryPreflight transition;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport shadow;
        require(f.page_owner->prepare_page_history_transition(direction, transition, target, shadow) ==
                    History::HistoryPrepared && target.revision.commit_revision == first_revision + strokes - unsigned(undo),
                "the requested adjacent Page must still be retained");
        GpuPaintHierarchyCompatibilityOwner prepared;
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
        GpuPaintPageHistoryAnnotationPreparationReport preparation;
        GpuPaintAuthorityProjectReport project;
        GpuPaintHierarchyCompatibilityReport compatibility;
        const auto prepare = [&](bool validate_only) {
            return gpu_paint_prepare_page_history_annotation_baseline(registry, key, f.page_owner,
                target, *f.volume, f.volume->mesh_ptr(), annotation.timestamp(), f.compatibility,
                prepared, private_registry, preparation, project, compatibility, validate_only);
        };
        if (undo) {
            TriangleSelector unrelated(f.mesh);
            unrelated.set_facet(4, EnforcerBlockerType(1));
            require(annotation.set_serialized(unrelated.serialize()), "replace the Model with an unrelated annotation");
            const auto epoch = annotation.timestamp();
            require(prepare(true) == Admission::Rejected && prepare(false) == Admission::Rejected && !private_registry && !prepared.has_published_compatibility() &&
                    annotation.timestamp() == epoch && f.page_owner->current() == before &&
                    f.page_owner->history_cursor() == cursor && f.page_owner->history_size() == depth,
                    "an unknown annotation must not prepare a history transition or change the active owner");
            require_published(f, registry, key, saved_token);
        }
        annotation.assign(model.objects.front()->volumes.front()->mmu_segmentation_facets);
        const auto epoch = annotation.timestamp();
        require(prepare(true) == Admission::Ready && !private_registry && !prepared.has_published_compatibility() &&
                annotation.timestamp() == epoch && f.page_owner->current() == before &&
                f.page_owner->history_cursor() == cursor, "preflight must be read-only");
        const auto status = prepare(false);
        std::cout << "PrepareUndoPage strokes=" << strokes << " cursor=" << cursor
                  << " reason=" << preparation.reason << " core=" << unsigned(project.core_status) << '\n';
        require(status == Admission::Ready && preparation.baseline_rebound &&
                prepared.published_annotation_token() == token && prepared.published_annotation_matches(annotation) &&
                annotation.timestamp() == epoch && f.page_owner->current() == before &&
                f.page_owner->history_cursor() == cursor,
                "restore the real Model predecessor even after the original Page left bounded history");
        require(f.page_owner->commit_history_transition(transition, shadow) == History::HistorySwitched,
                "commit the exact prepared Page transition");
        f.compatibility = std::move(prepared);
        if (private_registry) registry.swap(*private_registry);
        f.baseline = f.page_owner->current_page_baseline();
        require(f.baseline.receipt == target.receipt && f.page_owner->history_size() == depth,
                "history navigation must preserve both adjacent Pages");
    };
    navigate(Direction::Undo, predecessor, source_token);
    require(!gpu_paint_page_close_publication_current(registry, key, f.page_owner, f.baseline, source_token),
            "the imported annotation alone must not publish an intermediate Page");
    const auto undo_token = save(true);
    require(undo_token != saved_token && undo_token != source_token, "Undo must save a distinct painted value");
    navigate(Direction::Redo, saved, saved_token);
    require_published(f, registry, key, saved_token);
    metrics.sample_host("redo_after_saving_unpublished_undo", surface_paint_host_memory().stats().used_bytes);
}

static void published_annotation_survives_page_history_eviction(GpuPaintTest::CaseMetrics& metrics)
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project;
    require(registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
        "annotation eviction project");
    uint64_t token = 0u;
    GpuPaintAuthorityModelVolumeKey key;
    {
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport compatibility;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
            f.request(), candidate, compatibility) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "actual native Page annotation preparation");
        const auto claim = claim_for(f, candidate);
        key = claim.key; token = candidate.annotation_token();
        uint64_t loaded_token = 0u;
        require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), loaded_token) &&
            registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, project, loaded_token) ==
                GpuPaintAuthorityProjectStatus::Applied &&
            registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied &&
            gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
                f.volume->mmu_segmentation_facets, compatibility) == GpuPaintHierarchyCompatibilityStatus::Published,
            "actual Model and Registry annotation publication without CPU projection");
    }
    const auto annotation = f.volume->mmu_segmentation_facets.get_data();
    const auto epoch = f.volume->mmu_segmentation_facets.timestamp();
    std::weak_ptr<const GpuPaintCanonicalStoreValue> published_value = f.page_owner->current();
    const auto published_compatibility = f.compatibility;
    const auto evicted_baseline = f.baseline;
    // Reentry restores only cache data; history obtains its Model baseline from the Registry.
    f.compatibility = GpuPaintHierarchyCompatibilityOwner{};
    for (uint64_t revision = 12u; revision <= 22u; ++revision)
        publish_next_page(f, revision, revision % 2u ? 5u : 6u);
    require(published_value.expired() && f.page_owner->history_size() == 8u,
        "old Published Page must actually leave bounded history; retaining it would hide the bug");
    const auto latest = f.page_owner->current();
    GpuPaintHierarchyCompatibilityReport compatibility;
    const auto unchanged_output = [&](const GpuPaintAuthorityModelVolumeKey& tested_key,
        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& tested_owner,
        const GpuPaintCanonicalPageBaseline& tested_target, uint64_t tested_epoch,
        GpuPaintHierarchyCompatibilityAdmission expected) {
        auto prepared = published_compatibility;
        auto private_registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(registry);
        auto* const output_registry = private_registry.get();
        const auto output_count = prepared.publication_count();
        const auto cursor = f.page_owner->history_cursor();
        GpuPaintPageHistoryAnnotationPreparationReport preparation;
        const auto status = gpu_paint_prepare_page_history_annotation_baseline(registry, tested_key, tested_owner,
            tested_target, *f.volume, f.volume->mesh_ptr(), tested_epoch, f.compatibility,
            prepared, private_registry, preparation, project, compatibility);
        require(status == expected && prepared.publication_count() == output_count &&
            prepared.published_annotation_token() == token && private_registry.get() == output_registry &&
            f.page_owner->current() == latest && f.page_owner->history_cursor() == cursor,
            "invalid or unaffordable annotation proof must preserve all input and output owners");
    };
    using Admission = GpuPaintHierarchyCompatibilityAdmission;
    auto wrong_key = key; ++wrong_key.project_identity;
    unchanged_output(wrong_key, f.page_owner, f.baseline, epoch, Admission::Rejected);
    wrong_key = key; ++wrong_key.object_id;
    unchanged_output(wrong_key, f.page_owner, f.baseline, epoch, Admission::Rejected);
    wrong_key = key; wrong_key.annotation_target = SurfacePaintAnnotationTarget::Seam;
    unchanged_output(wrong_key, f.page_owner, f.baseline, epoch, Admission::Rejected);
    unchanged_output(key, f.page_owner, evicted_baseline, epoch, Admission::Rejected);
    Fixture foreign;
    unchanged_output(key, foreign.page_owner, f.baseline, epoch, Admission::Rejected);
    unchanged_output(key, f.page_owner, f.baseline, epoch + 1u, Admission::Rejected);
    auto counterfeit = f.baseline;
    counterfeit.receipt = std::make_shared<GpuPaintCanonicalPageReceipt>(*f.baseline.receipt);
    unchanged_output(key, f.page_owner, counterfeit, epoch, Admission::Rejected);
    {
        const Model saved(f.model);
        TriangleSelector changed(f.mesh); changed.set_facet(4, EnforcerBlockerType(1));
        require(f.volume->mmu_segmentation_facets.set_serialized(changed.serialize()), "change actual annotation token");
        unchanged_output(key, f.page_owner, f.baseline, f.volume->mmu_segmentation_facets.timestamp(), Admission::Rejected);
        f.volume->mmu_segmentation_facets.assign(saved.objects.front()->volumes.front()->mmu_segmentation_facets);
    }
    {
        SurfacePaintHostMemoryScope pressure(1u);
        unchanged_output(key, f.page_owner, f.baseline, epoch, Admission::Deferred);
    }
    {
        const auto available = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes() -
            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
        auto pressure = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(available);
        require(bool(pressure), "reserve encoded output quota without allocating Page payloads");
        unchanged_output(key, f.page_owner, f.baseline, epoch, Admission::Deferred);
        require(compatibility.status == GpuPaintHierarchyCompatibilityStatus::BudgetExceeded,
            "annotation record quota failure must remain retryable and atomic");
    }
    std::shared_ptr<GpuPaintCanonicalStoreOwner> strict_owner;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> strict_value;
    GpuPaintAuthorityCompatibilityReceipt strict_receipt;
    require(registry.lease_published_page_predecessor_for_painter(key, f.baseline.root_count,
        f.baseline.revision.mesh_revision, f.baseline.revision.domain_revision, token,
        strict_owner, strict_value, strict_receipt, project) != GpuPaintAuthorityProjectStatus::Ready &&
        !strict_owner && !strict_value, "annotation receipt must not resurrect an evicted Page checkpoint");
    const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction, uint64_t revision) {
        const auto before = f.page_owner->current();
        const auto cursor = f.page_owner->history_cursor();
        GpuPaintCanonicalStoreHistoryPreflight transition;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport shadow;
        require(f.page_owner->prepare_page_history_transition(direction, transition, target, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && target.revision.commit_revision == revision,
            "recent Undo/Redo target must still be present");
        GpuPaintHierarchyCompatibilityOwner prepared;
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
        GpuPaintPageHistoryAnnotationPreparationReport preparation;
        const auto status = gpu_paint_prepare_page_history_annotation_baseline(registry, key, f.page_owner,
            target, *f.volume, f.volume->mesh_ptr(), epoch, f.compatibility, prepared, private_registry,
            preparation, project, compatibility);
        std::cout << "EvictedAnnotationHistory status=" << unsigned(status) << " reason=" << preparation.reason
            << " core=" << unsigned(project.core_status) << " target=" << revision << '\n';
        require(status == GpuPaintHierarchyCompatibilityAdmission::Ready && preparation.baseline_rebound &&
            !preparation.registry_rebound && !private_registry && prepared.published_annotation_token() == token &&
            prepared.published_annotation_matches(f.volume->mmu_segmentation_facets),
            "EVICTED_ANNOTATION_HISTORY_RED: recent Undo/Redo must retain exact Published annotation after old Page eviction");
        require(f.page_owner->current() == before && f.page_owner->history_cursor() == cursor &&
            f.volume->mmu_segmentation_facets.timestamp() == epoch &&
            f.volume->mmu_segmentation_facets.get_data() == annotation &&
            !gpu_paint_page_close_publication_current(registry, key, f.page_owner, target, token),
            "annotation-only proof must neither mutate history/Model nor publish the target");
        require(f.page_owner->commit_history_transition(transition, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "recent history commit");
        f.baseline = target;
        f.compatibility = std::move(prepared);
    };
    navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, 21u);
    navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, 22u);
    require(f.page_owner->current() == latest, "Redo restores exact Page value");
    publish_next_page(f, 23u, 7u);
    require(f.page_owner->current()->logical_revision().commit_revision == 23u &&
        f.page_owner->history_size() == 8u && published_value.expired(),
        "next edit works without pinning evicted Page history");
    metrics.sample_host("annotation_after_page_eviction", surface_paint_host_memory().stats().used_bytes);
}

int main(int argc, char** argv)
{
    std::filesystem::path output="gpu_paint_page_projection_history_rebind_metrics.json";
    if(argc==3 && std::string(argv[1])=="--metrics")output=argv[2];
    else if(argc!=1){std::cerr<<"Usage: gpu_paint_page_projection_history_rebind_tests [--metrics path.json]\n";return 1;}
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_page_projection_history_rebind",
        "Existing five Registry/Page projection contracts plus real exact-import Published Store origin -> two native Page publications -> actual Model annotation assignment -> retained checkpoint/private annotation baseline/Registry rebind and close/reentry/UndoRedo. Genuine full-topology upgrade, published warm replacement recovery and actual invalid-token/epoch rejection. Published annotation proof after real eight-step Page eviction; recent Undo/Redo, next edit, strict checkpoint rejection, scope/owner/token/epoch and output-quota failure atomicity. CPU production APIs; no GL, Plater wx event, full application serialization or VRAM measurement.");
    metrics.run("existing_projection_and_history_rebind_contracts",[&](auto&){
        protected_history_rebind_test(); exact_history_target_publication_test(); missing_checkpoint_test();
        independent_projection_witness_test(); core_claim_stays_monotonic_test();
    });
    metrics.run("exact_import_origin_application_undo_close_reentry",imported_projection_origin_history);
    metrics.run("exact_import_origin_full_topology_upgrade_and_rejection",exact_import_origin_full_topology_upgrade_and_rejection);
    metrics.run("fdm_support_page_projection_close_history_roundtrip",[](auto& m){
        target_projection_close_history_roundtrip(SurfacePaintAnnotationTarget::FdmSupports,m); });
    metrics.run("seam_page_projection_close_history_roundtrip",[](auto& m){
        target_projection_close_history_roundtrip(SurfacePaintAnnotationTarget::Seam,m); });
    metrics.run("fuzzy_skin_page_projection_close_history_roundtrip",[](auto& m){
        target_projection_close_history_roundtrip(SurfacePaintAnnotationTarget::FuzzySkin,m); });
    metrics.run("cross_annotation_registry_partition_rejected_atomic",[](auto& m){target_projection_rejection_atomic(false,m);});
    metrics.run("invalid_annotation_target_rejected_atomic",[](auto& m){target_projection_rejection_atomic(true,m);});
    metrics.run("published_annotation_survives_page_history_eviction", published_annotation_survives_page_history_eviction);
    metrics.run("save_unpublished_undo_target_with_retained_redo", [](auto& m){ save_unpublished_undo_target(2u, m); });
    metrics.run("save_unpublished_undo_target_after_import_eviction", [](auto& m){ save_unpublished_undo_target(10u, m); });
    metrics.run("save_unpublished_undo_target_after_prior_save_eviction", [](auto& m){ save_unpublished_undo_target(10u, m, true); });
    try {metrics.write(output);} catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
    if(metrics.passed())std::cout<<"Page projection history rebind checks passed\n";
    return metrics.passed()?0:1;
}
