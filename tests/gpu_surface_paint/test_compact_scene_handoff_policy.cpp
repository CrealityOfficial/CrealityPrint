#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactSceneHandoffPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/SceneThumbnailPolicy.hpp"
#include <limits>
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <atomic>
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


struct PublishedHandoff : Fixture {
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintPageDisplayLeaseState lease;
    GpuPaintCompactSceneHandoffScope scope;
    int canvas_identity = 1, context_identity = 2;
    PublishedHandoff() {
        GpuPaintAuthorityProjectReport project;
        require(registry.reset_project(model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied,
            "handoff project");
        auto store = projection_for(*this);
        auto candidate = candidate_for(*this, store);
        const auto claim = claim_for(*this, candidate);
        const auto token = candidate.annotation_token();
        const auto preceding = volume->mmu_segmentation_facets.timestamp();
        require(lease.bind_pending(claim.key, page_owner, baseline, preceding), "pending exact Page display");
        uint64_t current_token = 0u;
        require(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(), current_token),
            "live baseline token");
        require(registry.claim_canonical_page_projection(claim, page_owner, baseline, store,
            candidate, current_token, project) == GpuPaintAuthorityProjectStatus::Applied &&
            registry.publish(publication_for(claim, candidate), project) == GpuPaintAuthorityProjectStatus::Applied,
            "published Registry fixture");
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_publish_hierarchy_compatibility_candidate(compatibility, candidate, store.store,
            mesh, volume->mmu_segmentation_facets, nullptr, report) == GpuPaintHierarchyCompatibilityStatus::Published &&
            lease.promote(registry, claim.key, baseline, volume->mmu_segmentation_facets.timestamp(), token,
                claim.authority.store_identity, project) == GpuPaintAuthorityProjectStatus::Ready,
            "actual Model and Page display must share the Published receipt");
        scope.key = claim.key; scope.revision = claim.authority.store_revision;
        scope.store_identity = claim.authority.store_identity; scope.annotation_token = token;
        scope.geometry = volume->mesh_ptr(); scope.canvas = &canvas_identity; scope.context = &context_identity;
    }
    bool reusable(const GpuPaintCompactSceneHandoffScope& existing,
        const GpuPaintCompactSceneHandoffScope& requested,
        bool outgoing = true, bool not_retiring = true, bool transfer_complete = true) const {
        return gpu_paint_native_scene_handoff_reusable(existing, requested, lease, registry,
            model, *model.objects.front(), *volume, outgoing, not_retiring, transfer_complete);
    }
};

static void exact_native_reuse_test()
{
    PublishedHandoff f;
    const auto owner = f.lease.owner();
    const auto value = owner->current();
    require(f.reusable(f.scope, f.scope), "duplicate Store transfer must keep an exact Published native Page handoff");
    // There is deliberately no source transfer argument: it already moved on
    // the first call. A fresh exact durable proof alone identifies the retained owner.
    require(f.reusable(f.scope, f.scope) && f.lease.owner() == owner && owner->current() == value,
        "repeated native handoff reuse cannot consume another source or change Page authority");
    require(!f.reusable(f.scope, f.scope, false) && !f.reusable(f.scope, f.scope, true, false) &&
        !f.reusable(f.scope, f.scope, true, true, false),
        "entering, retiring, or incomplete retained transfers cannot claim outgoing idempotency");
    auto rejected = [&](const auto& alter, const char* reason) {
        auto request = f.scope; alter(request);
        require(!f.reusable(f.scope, request), reason);
        require(f.lease.owner() == owner && owner->current() == value, "failed scope proof must preserve retained owner");
    };
    rejected([](auto& q) { ++q.key.bridge_version; }, "wrong key version");
    rejected([](auto& q) { ++q.key.project_identity; }, "wrong project");
    rejected([](auto& q) { ++q.key.object_id; }, "wrong object");
    rejected([](auto& q) { ++q.key.volume_id; }, "same display cannot bind another volume");
    rejected([](auto& q) { q.key.annotation_target = SurfacePaintAnnotationTarget::Seam; }, "wrong annotation target");
    rejected([](auto& q) { ++q.key.mesh_hash; }, "wrong mesh hash");
    rejected([](auto& q) { ++q.revision.mesh_revision; }, "changed mesh epoch");
    rejected([](auto& q) { ++q.revision.domain_revision; }, "changed domain epoch");
    rejected([](auto& q) { ++q.revision.commit_revision; }, "changed commit");
    rejected([](auto& q) { ++q.revision.stroke_id; }, "changed stroke");
    rejected([](auto& q) { q.store_identity.visible_hash ^= 1u; }, "same revision another visible value");
    rejected([](auto& q) { q.store_identity.structure_hash ^= 1u; }, "same revision another structure");
    rejected([](auto& q) { q.annotation_token = 0u; }, "missing annotation token");
    rejected([](auto& q) { q.annotation_token ^= 1u; }, "wrong annotation token");
    rejected([](auto& q) { q.canvas = nullptr; }, "missing canvas identity");
    rejected([](auto& q) { q.context = nullptr; }, "missing context identity");
    int other_canvas = 0, other_context = 0;
    rejected([&](auto& q) { q.canvas = &other_canvas; }, "another canvas");
    rejected([&](auto& q) { q.context = &other_context; }, "replacement GL context");
    auto foreign_geometry = std::make_shared<const TriangleMesh>(f.mesh);
    rejected([&](auto& q) { q.geometry = foreign_geometry; }, "same shape is not the immutable source mesh");
    auto foreign_control = std::shared_ptr<const TriangleMesh>(f.volume->mesh_ptr().get(), [](const TriangleMesh*) {});
    rejected([&](auto& q) { q.geometry = foreign_control; }, "same raw mesh pointer under another control block");
    auto altered_existing = f.scope;
    altered_existing.geometry = foreign_control;
    require(!f.reusable(altered_existing, f.scope), "retained geometry control block must also be exact");
    altered_existing = f.scope; altered_existing.annotation_token ^= 1u;
    require(!f.reusable(altered_existing, f.scope), "same volume cannot hide a stale retained publication token");

    GpuPaintAuthorityProjectRegistry empty_registry;
    GpuPaintAuthorityProjectReport project;
    require(empty_registry.reset_project(f.model.id().id, project) == GpuPaintAuthorityProjectStatus::Applied &&
        !gpu_paint_native_scene_handoff_reusable(f.scope, f.scope, f.lease, empty_registry,
            f.model, *f.model.objects.front(), *f.volume, true, true, true),
        "a Published-looking local lease cannot replace an absent current Registry receipt");
    GpuPaintPageDisplayLeaseState pending;
    require(pending.bind_pending(f.scope.key, f.page_owner, f.baseline, f.volume->mmu_segmentation_facets.timestamp()) &&
        !gpu_paint_native_scene_handoff_reusable(f.scope, f.scope, pending, f.registry,
            f.model, *f.model.objects.front(), *f.volume, true, true, true),
        "a merely pending Page cannot forge a Published idempotent transfer");
    Fixture foreign;
    GpuPaintPageDisplayLeaseState foreign_owner_lease;
    require(foreign_owner_lease.bind_pending(f.scope.key, foreign.page_owner, foreign.baseline,
            f.volume->mmu_segmentation_facets.timestamp()) &&
        foreign_owner_lease.promote(f.registry, f.scope.key, foreign.baseline,
            f.volume->mmu_segmentation_facets.timestamp(), f.scope.annotation_token,
            f.scope.store_identity, project) != GpuPaintAuthorityProjectStatus::Ready &&
        !gpu_paint_native_scene_handoff_reusable(f.scope, f.scope, foreign_owner_lease, f.registry,
            f.model, *f.model.objects.front(), *f.volume, true, true, true),
        "an equivalent Page under a foreign owner cannot forge a current Published lease");
    require(!gpu_paint_native_scene_handoff_reusable(f.scope, f.scope, f.lease, f.registry,
            f.model, *foreign.model.objects.front(), *f.volume, true, true, true) &&
        !gpu_paint_native_scene_handoff_reusable(f.scope, f.scope, f.lease, f.registry,
            f.model, *f.model.objects.front(), *foreign.volume, true, true, true),
        "the actual live object and volume must belong to the requested Model scope");
    f.volume->mmu_segmentation_facets.set_serialized(TriangleSelector::TriangleSplittingData{});
    require(!f.reusable(f.scope, f.scope) && owner->current() == value,
        "live Model annotation epoch drift must invalidate even an identical scalar display tuple");
}

static void changed_current_page_test()
{
    PublishedHandoff f;
    publish_next_page(f);
    require(!f.reusable(f.scope, f.scope), "a retained published Page cannot mask a newly current owner value");
}

struct RetiredOwner {
    int identity;
    int* retirement_count;
    RetiredOwner(int id, int& count) : identity(id), retirement_count(&count) {}
    ~RetiredOwner() { ++*retirement_count; }
};
struct TestOwner {
    std::unique_ptr<RetiredOwner> value;
};

static void preparation_before_retirement_test()
{
    int old_retired = 0, incoming_retired = 0;
    TestOwner existing {std::make_unique<RetiredOwner>(1, old_retired)};
    TestOwner source {std::make_unique<RetiredOwner>(2, incoming_retired)};
    TestOwner candidate;
    auto* old = existing.value.get(); auto* incoming = source.value.get();
    bool source_ready = false;
    const auto prepare = [&](TestOwner& prepared) noexcept {
        if (!source_ready) return false;
        prepared.value = std::move(source.value);
        return true;
    };
    require(!gpu_paint_prepare_and_swap_compact_scene_handoff(existing, candidate, prepare) &&
        existing.value.get() == old && source.value.get() == incoming && !candidate.value &&
        old_retired == 0 && incoming_retired == 0,
        "failed preparation must keep the old owner and incoming source intact");
    source_ready = true;
    require(gpu_paint_prepare_and_swap_compact_scene_handoff(existing, candidate, prepare) &&
        existing.value.get() == incoming && candidate.value.get() == old && !source.value &&
        old_retired == 0 && incoming_retired == 0,
        "successful preparation must install incoming ownership before retiring the old value");
    candidate.value.reset();
    require(old_retired == 1 && incoming_retired == 0 && existing.value.get() == incoming,
        "the old resource is retired exactly once after replacement publication");
    bool alias_prepare_called = false;
    require(!gpu_paint_prepare_and_swap_compact_scene_handoff(existing, existing, [&](TestOwner&) noexcept {
        alias_prepare_called = true; return true;
    }) && !alias_prepare_called && existing.value.get() == incoming,
        "an aliased private candidate cannot consume or retire the existing owner");
}


static void page_scene_lease_without_cpu_store_test()
{
    PublishedHandoff f;
    const auto current=f.page_owner->current();
    const auto timestamp=f.volume->mmu_segmentation_facets.timestamp();
    GpuPaintAuthorityCompatibilityReceipt receipt;
    GpuPaintAuthorityProjectReport report;
    require(f.registry.lease_canonical_page_for_scene_render(f.scope.key,f.page_owner,f.baseline,
        f.scope.annotation_token,receipt,report)==GpuPaintAuthorityProjectStatus::Ready &&
        receipt.store_identity==f.scope.store_identity,"Published Page scene lease is exact without Registry Store ownership");
    GpuPaintAuthorityModelVolumeKey store_key;
    GpuPaintSparseHierarchyStoreOwner store;
    require(f.registry.lease_canonical_store_for_scene_render(f.model.id().id,f.scope.key.object_id,
        f.scope.key.volume_id,f.baseline.root_count,store_key,store,report,true,f.scope.annotation_token)!=
        GpuPaintAuthorityProjectStatus::Ready,"Page authority cannot masquerade as a Registry CPU Store");
    const auto retained_receipt=receipt;
    auto reject=[&](const GpuPaintAuthorityModelVolumeKey& key,const auto& owner,
                    const GpuPaintCanonicalPageBaseline& baseline,uint64_t token) {
        require(f.registry.lease_canonical_page_for_scene_render(key,owner,baseline,token,receipt,report)!=
            GpuPaintAuthorityProjectStatus::Ready,"wrong Page scene scope must be rejected");
        require(receipt.annotation_token==retained_receipt.annotation_token &&
            receipt.store_identity==retained_receipt.store_identity && f.page_owner->current()==current &&
            f.volume->mmu_segmentation_facets.timestamp()==timestamp,
            "Page scene rejection must preserve receipt outputs, model annotation and authority");
    };
    auto wrong_key=f.scope.key;wrong_key.annotation_target=SurfacePaintAnnotationTarget::Seam;
    reject(wrong_key,f.page_owner,f.baseline,f.scope.annotation_token);
    wrong_key=f.scope.key;++wrong_key.mesh_hash;reject(wrong_key,f.page_owner,f.baseline,f.scope.annotation_token);
    auto wrong=f.baseline;++wrong.revision.commit_revision;reject(f.scope.key,f.page_owner,wrong,f.scope.annotation_token);
    wrong=f.baseline;wrong.semantic_identity.visible_hash^=1u;reject(f.scope.key,f.page_owner,wrong,f.scope.annotation_token);
    reject(f.scope.key,f.page_owner,f.baseline,f.scope.annotation_token^1u);
    Fixture other;reject(f.scope.key,other.page_owner,other.baseline,f.scope.annotation_token);
    std::cout<<"PASS page_scene_without_cpu_store_strict_lease wrong_scope_atomic=1\n";
}

// This exercises the shared read-only admission predicate with a real retained
// Published Page lease. Actual wx entry retirement is covered by path review;
// this CPU test does not claim to execute the GLCanvas thumbnail lifecycle.
static void thumbnail_retained_scope_test()
{
    PublishedHandoff f;
    const auto owner = f.lease.owner();
    const auto value = owner->current();
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    int foreign_canvas = 3, foreign_context = 4;
    require(gpu_paint_thumbnail_scene_scope_matches(f.scope.canvas, f.scope.context,
        f.scope.canvas, f.scope.context), "exact thumbnail display scope");
    const auto reject = [&](const void* canvas, const void* context,
                            const void* retained_canvas, const void* retained_context) {
        require(!gpu_paint_thumbnail_scene_scope_matches(canvas, context,
            retained_canvas, retained_context), "foreign or missing thumbnail scope was admitted");
        require(f.lease.owner() == owner && owner->current() == value &&
            f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
            f.reusable(f.scope, f.scope),
            "offscreen scope rejection must leave the retained Published Page reusable");
    };
    reject(&foreign_canvas, f.scope.context, f.scope.canvas, f.scope.context);
    reject(f.scope.canvas, &foreign_context, f.scope.canvas, f.scope.context);
    reject(&foreign_canvas, &foreign_context, f.scope.canvas, f.scope.context);
    reject(nullptr, f.scope.context, f.scope.canvas, f.scope.context);
    reject(f.scope.canvas, nullptr, f.scope.canvas, f.scope.context);
    reject(f.scope.canvas, f.scope.context, nullptr, f.scope.context);
    reject(f.scope.canvas, f.scope.context, f.scope.canvas, nullptr);
    reject(nullptr, nullptr, nullptr, nullptr);
    // A retiring transfer intentionally has no retained canvas. Context-only
    // access permits its original drain but cannot admit a display scope.
    require(gpu_paint_thumbnail_scene_context_matches(f.scope.context, f.scope.context) &&
        !gpu_paint_thumbnail_scene_scope_matches(f.scope.canvas, f.scope.context, nullptr, f.scope.context),
        "same-context retired canvas permits draining, never rendering");
    require(!gpu_paint_thumbnail_scene_context_matches(&foreign_context, f.scope.context) &&
        !gpu_paint_thumbnail_scene_context_matches(nullptr, f.scope.context) &&
        !gpu_paint_thumbnail_scene_context_matches(f.scope.context, nullptr) &&
        !gpu_paint_thumbnail_scene_context_matches(nullptr, nullptr) &&
        f.lease.owner() == owner && owner->current() == value && f.reusable(f.scope, f.scope),
        "foreign or missing retirement context cannot consume the retained owner");
}

static void thumbnail_legacy_work_bound_test()
{
    constexpr uint64_t fixed = 128ull << 10u, unit = 1024u;
    const auto exact = gpu_paint_thumbnail_legacy_work_plan(1u, 1u, 4u, 1u, fixed + 4u * unit);
    require(exact.eligible && exact.work_units == 4u && exact.conservative_work_bytes == fixed + 4u * unit,
        "thumbnail exact fallback work bound");
    require(!gpu_paint_thumbnail_legacy_work_plan(1u, 1u, 4u, 1u, fixed + 4u * unit - 1u).eligible,
        "thumbnail over fallback work bound");
    require(gpu_paint_thumbnail_legacy_work_plan(12u, 8u, 0u, 0u).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(0u, 1u, 0u, 0u).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(1u, 0u, 0u, 0u).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(1u, 1u, 3u, 1u).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(1u, 1u, 0u, 0u, 0u).eligible,
        "thumbnail empty/malformed/zero-budget eligibility");
    constexpr auto maximum = std::numeric_limits<uint64_t>::max();
    require(!gpu_paint_thumbnail_legacy_work_plan(maximum, 1u, 0u, 0u, maximum).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(1u, maximum, 0u, 0u, maximum).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(1u, 1u, maximum - 3u, maximum, maximum).eligible &&
        !gpu_paint_thumbnail_legacy_work_plan(8461756u, 10000000u, 800000000u, 2000000u).eligible,
        "thumbnail fallback arithmetic or large-Page work escaped");
    // Loose/unreferenced vertices are real selector input and cannot be
    // bounded from facet count alone.
    require(!gpu_paint_thumbnail_legacy_work_plan(12u, 10000000u, 0u, 0u).eligible,
        "thumbnail source vertex work omitted");
}

static void multipart_publication_test()
{
    Fixture first, second;
    using Direction = GpuPaintCanonicalStoreHistoryDirection;
    auto left = first.page_owner, right = second.page_owner;
    const auto before_left = left->current(), before_right = right->current();
    auto erase = [](const auto& baseline) {
        auto next = baseline.revision;
        ++next.commit_revision;
        ++next.stroke_id;
        auto result = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(GpuPaintCanonicalPageReceipt::prepare_clear_all(next, baseline.semantic_identity, *result) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "prepare a second Page value");
        return result;
    };
    const auto a = erase(first.baseline), b = erase(second.baseline);
    GpuPaintCanonicalPageBatch rejected;
    require(rejected.stage(left, a) && !rejected.stage(right, {}) &&
        !rejected.commit([] { return true; }), "invalid second receipt must discard the group");
    GpuPaintCanonicalPageBatch refused;
    require(refused.stage(left, a) && refused.stage(right, b) && !refused.commit([&] {
        require(left->current() == before_left && right->current() == before_right,
            "tentative values escaped during snapshot");
        return false;
    }), "snapshot refusal must not commit a part");
    require(left->current() == before_left && right->current() == before_right &&
        left->history_cursor() == 1u && right->history_cursor() == 1u, "snapshot rejection damaged Undo");
    GpuPaintCanonicalPageBatch success;
    require(success.stage(left, a) && success.stage(right, b) && success.commit([] { return true; }),
        "commit the pair");
    const auto after_left = left->current(), after_right = right->current();
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalPageBatch undo;
    require(undo.navigate(left, Direction::Undo, target) && undo.navigate(right, Direction::Undo, target) &&
        undo.commit([] { return true; }) && left->current() == before_left && right->current() == before_right,
        "grouped Undo failed");
    GpuPaintCanonicalPageBatch stale;
    require(stale.stage(left, a) && stale.stage(right, b), "branch preparation failed");
    right->set_retained_budget(1024ull * 1024ull * 512ull);
    bool called = false;
    require(!stale.commit([&] { called = true; return true; }) && !called &&
        left->current() == before_left && right->current() == before_right, "stale group created a snapshot");
    GpuPaintCanonicalPageBatch redo;
    require(redo.navigate(left, Direction::Redo, target) && redo.navigate(right, Direction::Redo, target) &&
        redo.commit([] { return true; }) && left->current() == after_left && right->current() == after_right,
        "failed branch destroyed grouped Redo");
}

int main()
{
    try {
        multipart_publication_test();
        thumbnail_legacy_work_bound_test();
        thumbnail_retained_scope_test();
        exact_native_reuse_test(); changed_current_page_test(); preparation_before_retirement_test();
        page_scene_lease_without_cpu_store_test();
        std::cout << "Compact scene handoff policy checks passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n'; return 1;
    }
}
