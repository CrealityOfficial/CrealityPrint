#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityPublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageCompatibilityHandoffPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PageDisplayLeaseState.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/PageCompatibilityArtifacts.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <cstdio>
#endif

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
            archive, {1u, 1u, 2u, 1u}, facets, SurfacePaintState::Unpainted, 1u, 1u,
            origin->page_semantic_tree->identity, GpuPaintCanonicalPageAuthorityOperation::Brush,
            *receipt) == GpuPaintTerminalPageCandidateStatus::Prepared, "Page receipt");
        GpuPaintCanonicalStoreShadowReport shadow;
        require(page_owner->seed_page_baseline(GpuPaintCanonicalPageBaseline::from_implicit_default(
            origin, {1u, 1u, 1u, 0u}), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded, "Page seed");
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

static void publication_test() {
    Fixture f;
    auto request = f.request();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, request, candidate, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && candidate.page_baseline_matches(f.baseline), "Page prepare");
    require(candidate.page_native() && candidate.retained_memory().plan_capacity_bytes == 0u &&
        candidate.store_identity().explicit_node_count == 5u && !f.page_owner->current()->cpu_backed(), "no full Store/expanded plan");
    const auto expected = candidate.selector_data();
    uint64_t legacy_annotation_token = 0u;
    require(gpu_paint_authority_annotation_token(expected, legacy_annotation_token) &&
        legacy_annotation_token == candidate.annotation_token(),
        "sealed dual-hash token must match the independent original GUI annotation token");
    auto stale = f.baseline; ++stale.revision.commit_revision;
    const auto old_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, stale, f.mesh,
        f.volume->mmu_segmentation_facets, report) != GpuPaintHierarchyCompatibilityStatus::Published &&
        candidate.ready() && f.volume->mmu_segmentation_facets.timestamp() == old_timestamp, "stale Page changed annotation");
    require(gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
        f.volume->mmu_segmentation_facets, report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        f.volume->mmu_segmentation_facets.get_data() == expected && !candidate.ready() &&
        !f.page_owner->current()->cpu_backed(), "Page publication");
    TriangleSelector selector(f.mesh);
    selector.deserialize(expected, false);
    require(selector.serialize() == expected, "independent selector round trip");
    GpuPaintHierarchyCompatibilityCandidate cancelled;
    request = f.request(); f.cancelled = true;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, request, cancelled, report) ==
        GpuPaintHierarchyCompatibilityStatus::Cancelled && !cancelled.ready(), "cancel must preserve output");
}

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

static void require_scene_page_lease(
    const GpuPaintAuthorityProjectRegistry& registry,
    const GpuPaintAuthorityModelVolumeKey& key,
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const GpuPaintCanonicalPageBaseline& baseline, uint64_t annotation_token)
{
    const auto value = owner->current();
    GpuPaintAuthorityProjectReport report;
    // Camera motion and ordinary repainting reuse the same immutable Page.
    // Exercise the CPU admission used by each frame, without requiring GL.
    for (unsigned frame = 0u; frame < 64u; ++frame) {
        GpuPaintAuthorityCompatibilityReceipt receipt;
        require(registry.lease_canonical_page_for_scene_render(key, owner, baseline,
            annotation_token, receipt, report) == GpuPaintAuthorityProjectStatus::Ready &&
            receipt.source_revision == baseline.revision &&
            receipt.annotation_token == annotation_token &&
            receipt.barrier.commit_revision == baseline.revision.commit_revision &&
            report.published_barrier == receipt.barrier &&
            owner->current() == value && !value->cpu_backed(),
            "published Page scene admission must survive later frames without a CPU Store");
    }
    GpuPaintSparseHierarchyStoreOwner projected;
    require(registry.lease_canonical_store_for_compatibility_publication(key, baseline.root_count,
        baseline.revision.mesh_revision, baseline.revision.domain_revision, projected, report) ==
            GpuPaintAuthorityProjectStatus::CoreRejected && !projected.initialized,
        "successful Page scene admission must not secretly create a full Store");
}

static void scene_page_lease_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id; claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id; claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id; claim.authority.mesh_hash = f.mesh_hash;
    claim.authority.store_revision = f.baseline.revision;
    require(registry.reset_project(claim.key.project_identity, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "scene Page project");
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, f.request(),
        candidate, compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "scene Page candidate");
    claim.authority.store_identity = candidate.store_identity();
    const auto token = candidate.annotation_token();
    const auto publication = publication_for(claim, candidate);
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "scene Page claim");
    GpuPaintAuthorityCompatibilityReceipt sentinel = *publication.compatibility_receipt;
    sentinel.annotation_token ^= 1u;
    auto unchanged = [&](const GpuPaintAuthorityCompatibilityReceipt& receipt) {
        return receipt.annotation_token == sentinel.annotation_token &&
            receipt.source_revision == sentinel.source_revision &&
            receipt.store_identity == sentinel.store_identity && receipt.barrier == sentinel.barrier &&
            receipt.topology == sentinel.topology && receipt.canonical_topology == sentinel.canonical_topology;
    };
    GpuPaintPageDisplayLeaseState display;
    const auto preceding_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(display.route() == GpuPaintPageDisplayLeaseRoute::None && !display.handoff_pending(),
        "an unbound scene display cannot claim a Page route");
    auto invalid_key = claim.key; ++invalid_key.bridge_version;
    require(!display.bind_pending(invalid_key, f.page_owner, f.baseline, preceding_timestamp) &&
        display.route() == GpuPaintPageDisplayLeaseRoute::None,
        "wrong bridge version cannot bind a pending Page display");
    require(display.bind_pending(claim.key, f.page_owner, f.baseline, preceding_timestamp) &&
        display.route() == GpuPaintPageDisplayLeaseRoute::PendingPage && display.handoff_pending(),
        "the actual renderer state must begin with a pending typed Page owner");
    const auto retained_page_owner = display.owner();
    const auto retained_baseline = display.baseline();
    const auto pending_state_unchanged = [&] {
        return display.route() == GpuPaintPageDisplayLeaseRoute::PendingPage && display.handoff_pending() &&
            display.owner() == retained_page_owner &&
            GpuPaintPageDisplayLeaseState::same_baseline(display.baseline(), retained_baseline);
    };
    require(std::async(std::launch::async, [&] {
        auto receipt = sentinel;
        GpuPaintAuthorityProjectReport report;
        return display.lease_current(registry, claim.key, preceding_timestamp, receipt, report) ==
                GpuPaintAuthorityProjectStatus::WrongThread && unchanged(receipt) &&
            display.promote(registry, claim.key, f.baseline, preceding_timestamp, token,
                claim.authority.store_identity, report) == GpuPaintAuthorityProjectStatus::WrongThread &&
            pending_state_unchanged();
    }).get(), "pending Page display admission and promotion must remain on the registry owner thread");
    {
        auto receipt = sentinel;
        require(display.lease_current(registry, claim.key, preceding_timestamp, receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired &&
            unchanged(receipt), "pending display can draw its Page without forging a Published receipt");
        require(display.lease_current(registry, claim.key, preceding_timestamp + 1u, receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch &&
            unchanged(receipt) && pending_state_unchanged(),
            "a pending display cannot ignore a change to its preceding annotation");
        require(display.promote(registry, claim.key, f.baseline, preceding_timestamp, token,
            claim.authority.store_identity, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected &&
            pending_state_unchanged(), "claim-only authority cannot promote the renderer to Published Page");
    }
    {
        auto receipt = sentinel;
        require(registry.lease_canonical_page_for_scene_render(claim.key, f.page_owner, f.baseline,
            token, receipt, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::PublicationRequired &&
            unchanged(receipt), "unpublished Page cannot masquerade as a published scene lease");
    }
    require(registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility_report) ==
                GpuPaintHierarchyCompatibilityStatus::Published, "scene Page publication");
    require_scene_page_lease(registry, claim.key, f.page_owner, f.baseline, token);
    const auto published_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    auto wrong_identity = claim.authority.store_identity; wrong_identity.visible_hash ^= 1u;
    require(display.promote(registry, claim.key, f.baseline, published_timestamp, token,
        wrong_identity, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected &&
        pending_state_unchanged(), "a Published token cannot promote an unrelated Page identity");
    require(display.promote(registry, claim.key, f.baseline, published_timestamp, token ^ 1u,
        claim.authority.store_identity, registry_report) != GpuPaintAuthorityProjectStatus::Ready &&
        pending_state_unchanged(), "failed promotion must retain the pending physical display owner");
    require(display.promote(registry, claim.key, f.baseline, published_timestamp, token,
        claim.authority.store_identity, registry_report) == GpuPaintAuthorityProjectStatus::Ready &&
        display.route() == GpuPaintPageDisplayLeaseRoute::PublishedPage && !display.handoff_pending() &&
        display.owner() == retained_page_owner &&
        GpuPaintPageDisplayLeaseState::same_baseline(display.baseline(), retained_baseline) &&
        display.published_annotation_timestamp() == published_timestamp &&
        display.published_annotation_token() == token &&
        display.published_identity() == claim.authority.store_identity,
        "publication must keep the same Page route and owner rather than reset into Store rendering");
    const auto published_state_unchanged = [&] {
        return display.route() == GpuPaintPageDisplayLeaseRoute::PublishedPage && !display.handoff_pending() &&
            display.owner() == retained_page_owner &&
            GpuPaintPageDisplayLeaseState::same_baseline(display.baseline(), retained_baseline) &&
            display.published_annotation_timestamp() == published_timestamp &&
            display.published_annotation_token() == token &&
            display.published_identity() == claim.authority.store_identity;
    };
    const auto require_display_current = [&] {
        for (unsigned frame = 0u; frame < 64u; ++frame) {
            auto receipt = sentinel;
            require(display.lease_current(registry, claim.key, published_timestamp, receipt, registry_report) ==
                    GpuPaintAuthorityProjectStatus::Ready &&
                registry_report.core_status == SurfacePaintAuthorityObligationStatus::Ready &&
                receipt.store_identity == claim.authority.store_identity && receipt.annotation_token == token &&
                published_state_unchanged() && !display.owner()->current()->cpu_backed(),
                "the production display state must choose exact Page admission in every later frame");
        }
    };
    require_display_current();
    require(std::async(std::launch::async, [&] {
        auto receipt = sentinel;
        GpuPaintAuthorityProjectReport report;
        return display.lease_current(registry, claim.key, published_timestamp, receipt, report) ==
                GpuPaintAuthorityProjectStatus::WrongThread && unchanged(receipt) &&
            display.promote(registry, claim.key, f.baseline, published_timestamp, token,
                claim.authority.store_identity, report) == GpuPaintAuthorityProjectStatus::WrongThread &&
            published_state_unchanged();
    }).get(), "Published Page display admission and promotion must reject a foreign thread without mutation");
    {
        auto receipt = sentinel;
        require(display.lease_current(registry, claim.key, published_timestamp + 1u, receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch &&
            unchanged(receipt) && published_state_unchanged(),
            "changing only the live timestamp must invalidate the old display fence");
        require(!display.bind_pending(invalid_key, f.page_owner, f.baseline, preceding_timestamp) &&
            published_state_unchanged(), "failed rebinding must not erase a Published Page owner");
    }
    auto rejected = [&](const GpuPaintAuthorityModelVolumeKey& key,
                        const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
                        const GpuPaintCanonicalPageBaseline& baseline, uint64_t live_token) {
        auto receipt = sentinel;
        const auto status = registry.lease_canonical_page_for_scene_render(key, owner, baseline,
            live_token, receipt, registry_report);
        require(status != GpuPaintAuthorityProjectStatus::Ready && unchanged(receipt),
            "stale scene proof must fail closed and preserve the preceding receipt");
    };
    rejected(claim.key, f.page_owner, f.baseline, 0u);
    rejected(claim.key, f.page_owner, f.baseline, token ^ 1u);
    rejected(claim.key, std::make_shared<GpuPaintCanonicalStoreOwner>(), f.baseline, token);
    auto stale = f.baseline; ++stale.revision.commit_revision;
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; ++stale.revision.mesh_revision;
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; ++stale.revision.domain_revision;
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; ++stale.root_count;
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; stale.semantic_identity.visible_hash ^= 1u;
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; stale.receipt.reset();
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; stale.archive.reset();
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; stale.canonical_source.reset();
    rejected(claim.key, f.page_owner, stale, token);
    stale = f.baseline; stale.page_authority = false;
    rejected(claim.key, f.page_owner, stale, token);
    stale = GpuPaintCanonicalPageBaseline::from_receipt(
        std::make_shared<const GpuPaintCanonicalPageReceipt>(*f.baseline.receipt), f.baseline.revision);
    require(stale.valid() && stale.semantic_identity == f.baseline.semantic_identity &&
        stale.receipt != f.baseline.receipt, "semantic-clone fixture must be independently valid");
    rejected(claim.key, f.page_owner, stale, token);

    auto wrong_key = claim.key; ++wrong_key.mesh_hash;
    rejected(wrong_key, f.page_owner, f.baseline, token);
    wrong_key = claim.key; ++wrong_key.object_id;
    rejected(wrong_key, f.page_owner, f.baseline, token);
    wrong_key = claim.key; ++wrong_key.project_identity;
    rejected(wrong_key, f.page_owner, f.baseline, token);
    require(std::async(std::launch::async, [&] {
        auto receipt = sentinel;
        GpuPaintAuthorityProjectReport report;
        return registry.lease_canonical_page_for_scene_render(claim.key, f.page_owner, f.baseline,
            token, receipt, report) == GpuPaintAuthorityProjectStatus::WrongThread && unchanged(receipt);
    }).get(), "scene registry admission must reject a foreign thread before publishing outputs");
    {
        auto replacement = registry;
        require(replacement.reset_project(claim.key.project_identity + 1u, registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "replacement project epoch");
        auto receipt = sentinel;
        require(replacement.lease_canonical_page_for_scene_render(claim.key, f.page_owner, f.baseline,
            token, receipt, registry_report) == GpuPaintAuthorityProjectStatus::ProjectMismatch &&
            unchanged(receipt), "a new project epoch cannot borrow the preceding scene Page proof");
        receipt = sentinel;
        require(display.lease_current(replacement, claim.key, published_timestamp, receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::ProjectMismatch && unchanged(receipt) && published_state_unchanged(),
            "the production Page display route must recheck the live registry project epoch");
    }
    GpuPaintCanonicalStoreHistoryPreflight undo;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, history_report) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "scene Page Undo");
    rejected(claim.key, f.page_owner, f.baseline, token);
    rejected(claim.key, f.page_owner, f.page_owner->current_page_baseline(), token);
    {
        auto receipt = sentinel;
        require(display.lease_current(registry, claim.key, published_timestamp, receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected && unchanged(receipt) && published_state_unchanged(),
            "an old Published display route alone is not proof after the owner performs Undo");
    }
    GpuPaintCanonicalStoreHistoryPreflight redo;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, history_report) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "scene Page Redo");
    require_scene_page_lease(registry, claim.key, f.page_owner, f.page_owner->current_page_baseline(), token);
    require_display_current();
}

static void registry_page_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id; claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id; claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id; claim.authority.mesh_hash = f.mesh_hash;
    claim.authority.store_revision = f.baseline.revision;
    require(registry.reset_project(claim.key.project_identity, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
        "registry Page project");
    {
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, f.request(), candidate, report) ==
            GpuPaintHierarchyCompatibilityStatus::Prepared, "registry Page candidate");
        claim.authority.store_identity = candidate.store_identity();
        auto wrong = claim; ++wrong.key.volume_id; ++wrong.authority.volume_id;
        require(registry.claim_canonical_page(wrong, f.page_owner, f.baseline, candidate, registry_report) ==
            GpuPaintAuthorityProjectStatus::InvalidInput && registry.authority_volume_count() == 0u,
            "wrong volume must not borrow a sealed Page candidate");
        wrong = claim; wrong.authority.store_identity.visible_hash ^= 1u;
        require(registry.claim_canonical_page(wrong, f.page_owner, f.baseline, candidate, registry_report) ==
            GpuPaintAuthorityProjectStatus::InvalidInput, "a current Page does not authorize an arbitrary Store hash");
        auto stale = f.baseline; ++stale.revision.commit_revision;
        require(registry.claim_canonical_page(claim, f.page_owner, stale, candidate, registry_report) ==
            GpuPaintAuthorityProjectStatus::InvalidInput, "stale Page baseline must reject without registry mutation");
        require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "sealed Page claim must not materialize a Store");
        auto publication = publication_for(claim, candidate);
        auto no_receipt = publication; no_receipt.compatibility_receipt.reset();
        require(registry.publish(no_receipt, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected,
            "Page publication cannot use the claim-only legacy escape");
        auto forged = publication;
        ++forged.authority.annotation_token;
        forged.compatibility_receipt->annotation_token = forged.authority.annotation_token;
        require(registry.publish(forged, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected,
            "a sealed Page claim must not authorize a different annotation token");
        forged = publication;
        forged.authority.barrier.materialization_plan_hash ^= 1u;
        forged.compatibility_receipt->barrier = forged.authority.barrier;
        require(registry.publish(forged, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected,
            "a sealed Page claim must not authorize a different barrier proof");
        auto& annotation = f.volume->mmu_segmentation_facets;
        const auto previous_timestamp = annotation.timestamp();
        const auto previous_page = f.page_owner->current();
        const GpuPaintCompatibilityPublicationSource source =
            GpuPaintCompatibilityProjectPageFinalSource{f.page_owner, f.baseline, 1u, 1u};
        const auto attempt = gpu_paint_publish_compatibility(
            {registry, f.compatibility, claim.key, f.mesh, annotation}, source, candidate);
        require(attempt.status == GpuPaintCompatibilityPublicationStatus::Published &&
            attempt.compatibility_report.annotation_changed && !candidate.ready() &&
            annotation.timestamp() != previous_timestamp,
            "joint Page publication must install annotation and consume the candidate");
        require(f.page_owner->current() == previous_page && !previous_page->cpu_backed(),
            "joint Page publication must preserve Page authority without a CPU Store");
        // The fixture paints the four children of facet zero with states 1..4.
        for (unsigned state = 1u; state <= 4u; ++state)
            require(TriangleSelector::has_facets(annotation.get_data(), EnforcerBlockerType(state)),
                "joint Page annotation must expose every known fixture color");
        require(!TriangleSelector::has_facets(annotation.get_data(), EnforcerBlockerType(5)),
            "joint Page annotation must not introduce a color absent from the fixture");
    }
    uint64_t annotation_token = 0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), annotation_token), "annotation token");
    GpuPaintAuthorityProjectObservation observation;
    require(registry.observe_volume(claim.key, annotation_token, false, observation, registry_report) ==
        GpuPaintAuthorityProjectStatus::Ready, "Page observation");
    SurfacePaintAuthorityAdmissionToken admission;
    std::vector<SurfacePaintAuthorityAdmissionToken> admissions;
    require(registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready &&
        registry.admit_all(claim.key.project_identity, {observation}, admissions, registry_report) ==
            GpuPaintAuthorityProjectStatus::Ready && admissions.size() == 1u,
        "Page-only durable publication must admit interactive and complete-model consumers");
    GpuPaintAuthorityCompatibilityReceipt current_receipt;
    require(registry.compatibility_history_receipt(claim.key, GpuPaintAuthorityCompatibilityHistoryPosition::Current,
            current_receipt, registry_report) == GpuPaintAuthorityProjectStatus::Ready &&
        registry.compatibility_history_receipt(claim.key, GpuPaintAuthorityCompatibilityHistoryPosition::Undo,
            current_receipt, registry_report) == GpuPaintAuthorityProjectStatus::NotApplicable,
        "Page registry retains its current receipt without manufacturing a Store undo timeline");
    GpuPaintSparseHierarchyStoreOwner store;
    require(registry.lease_canonical_store_for_compatibility_publication(claim.key, uint32_t(f.mesh.facets_count()),
        1u, 1u, store, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected && !store.initialized &&
        registry.release_for_runtime_reseed(claim.key, annotation_token, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected,
        "a Page-only registry cannot fabricate a Store or discard its history for legacy reseeding");

    {
        std::shared_ptr<GpuPaintCanonicalStoreOwner> leased;
        GpuPaintCanonicalPageBaseline leased_baseline;
        GpuPaintAuthorityCompatibilityReceipt leased_receipt;
        require(registry.lease_canonical_page_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::Ready && leased == f.page_owner &&
            leased_baseline.archive == f.baseline.archive && leased_receipt.store_identity == claim.authority.store_identity &&
            !leased->current()->cpu_backed(), "rapid reentry must lease the exact Page without a Store");
        const auto unchanged_archive = leased_baseline.archive;
        const auto different_token = annotation_token == UINT64_MAX ? annotation_token - 1u : annotation_token + 1u;
        require(registry.lease_canonical_page_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, different_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch &&
            leased_baseline.archive == unchanged_archive,
            "annotation drift rejects direct reentry and preserves outputs");
        require(registry.lease_canonical_page_for_history_reconcile(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, different_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch,
            "annotation mismatch permits only explicit private Page-history reconciliation");
        require(registry.lease_canonical_page_for_history_reconcile(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected,
            "current annotation cannot enter the mismatch reconciliation route");
        require(registry.lease_canonical_page_for_painter(claim.key, uint32_t(f.mesh.facets_count()) + 1u,
            1u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry.lease_canonical_page_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
                2u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected,
            "Page leases reject stale geometry tuples");
        auto wrong = claim.key; ++wrong.object_id;
        require(registry.lease_canonical_page_for_painter(wrong, uint32_t(f.mesh.facets_count()),
            1u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::ObjectMismatch, "Page leases cannot cross model objects");
        std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
        require(registry.lease_published_page_checkpoint_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, annotation_token, leased, target, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::Ready && target == f.page_owner->current(),
            "current published checkpoint must name the exact immutable Page");
        require(registry.lease_published_page_checkpoint_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, different_token, leased, target, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::CoreRejected &&
            registry_report.core_status == SurfacePaintAuthorityObligationStatus::AnnotationMismatch,
            "an unknown annotation token cannot fabricate a published checkpoint");
    }

    const std::weak_ptr<const GpuPaintCanonicalStoreValue> old_value = f.page_owner->current();
    const std::weak_ptr<const GpuPaintWorkingPageArchive> old_archive = f.baseline.archive;
    f.baseline = {};
    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    auto completed = std::make_shared<std::promise<void>>(); auto completion = completed->get_future();
    auto preparation = f.page_owner->prepare_cold_history(cold_report, [completed] { completed->set_value(); });
    require(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
        f.page_owner->poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
        "registry cold prepare");
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        require(f.page_owner->adopt_cold_history(preparation, transaction, cold_report) &&
            f.page_owner->commit_page_publication(transaction), "registry cold adoption");
    }
    const auto retiring = preparation->retirement_slot(); preparation.reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!retiring.expired() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(retiring.expired() && old_value.expired() && old_archive.expired(),
        "registry proof must not pin the retired raw value or archive");
    require(registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready &&
        registry.admit_all(claim.key.project_identity, {observation}, admissions, registry_report) == GpuPaintAuthorityProjectStatus::Ready,
        "proved storage-only cold migration must remain admissible after original weak owners expire");
    {
        std::shared_ptr<GpuPaintCanonicalStoreOwner> leased;
        GpuPaintCanonicalPageBaseline leased_baseline;
        GpuPaintAuthorityCompatibilityReceipt leased_receipt;
        require(registry.lease_canonical_page_for_painter(claim.key, uint32_t(f.mesh.facets_count()),
            1u, 1u, annotation_token, leased, leased_baseline, leased_receipt, registry_report) ==
                GpuPaintAuthorityProjectStatus::Ready && leased_baseline.archive &&
            !leased_baseline.archive->cold_blocks.empty() && !leased->current()->cpu_backed(),
            "cold reentry must return the newly proved cold Page after old raw owners expire");
        require_scene_page_lease(registry, claim.key, leased, leased_baseline, annotation_token);
    }
    GpuPaintCanonicalStoreHistoryPreflight history;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport shadow;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        history, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(history, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "Page-only Undo preflight");
    require(registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected &&
        registry.admit_all(claim.key.project_identity, {observation}, admissions, registry_report) == GpuPaintAuthorityProjectStatus::CoreRejected,
        "Undo changes the authoritative value and cannot reuse the preceding Page publication");
}

static void store_to_page_barrier_reseed_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id;
    claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id;
    claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id;
    claim.authority.mesh_hash = claim.key.mesh_hash;
    require(registry.reset_project(claim.key.project_identity, project_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "Store/Page reseed project");

    GpuPaintSparseHierarchyStoreOwner store;
    store.initialized = true;
    store.facet_count = f.baseline.root_count;
    store.last_stroke_id = f.baseline.revision.stroke_id;
    GpuPaintPageMaterializationReport materialization;
    SurfacePaintSparseStructuralStore materialized;
    require(f.baseline.receipt->materialize_store(1024u, materialized,
        &f.cancelled, 1024u, &materialization, true, nullptr, false) &&
        materialized.revision() == f.baseline.revision,
        "Store projection for reseed");
    store.store = std::move(materialized);

    auto store_request = f.request();
    store_request.store_identity = store.store.identity();
    GpuPaintHierarchyCompatibilityCandidate store_candidate;
    GpuPaintHierarchyCompatibilityReport compatibility_report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(
        f.compatibility, store.store, f.mesh, store_request, store_candidate,
        compatibility_report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "Store candidate for reseed");
    const auto store_selector_data = store_candidate.selector_data();
    const auto store_annotation_token = store_candidate.annotation_token();
    const auto store_identity = store_candidate.store_identity();
    const auto store_barrier = store_candidate.barrier_token();
    claim.authority.store_revision = store.store.revision();
    claim.authority.store_identity = store.store.identity();
    require(registry.claim_canonical_store(claim, store, project_report) ==
        GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, store_candidate), project_report) ==
            GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_hierarchy_compatibility_candidate(
            f.compatibility, store_candidate, store.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, compatibility_report) ==
            GpuPaintHierarchyCompatibilityStatus::Published,
        "Store publication before Page reseed");

    GpuPaintHierarchyCompatibilityCandidate page_candidate;
    const auto page_prepare_status = gpu_paint_prepare_page_final_compatibility(
        f.compatibility, f.baseline, f.mesh, f.request(), page_candidate,
        compatibility_report);
    require(page_prepare_status == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        page_candidate.selector_data() == store_selector_data &&
        page_candidate.store_identity() == store_identity &&
        page_candidate.annotation_token() == store_annotation_token &&
        page_candidate.barrier_token() != store_barrier,
        "Page candidate must preserve the annotation while changing proof plan");
    claim.authority.store_identity = page_candidate.store_identity();
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline,
        page_candidate, project_report) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, page_candidate), project_report) ==
            GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(
            f.compatibility, page_candidate, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, compatibility_report) ==
            GpuPaintHierarchyCompatibilityStatus::Published,
        "Page reseed must replace the Store barrier atomically");
}

static void runtime_checkpoint_origin_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key.project_identity = f.model.id().id; claim.key.object_id = f.model.objects.front()->id().id;
    claim.key.volume_id = f.volume->id().id; claim.key.mesh_hash = f.mesh_hash;
    claim.authority.volume_id = claim.key.volume_id; claim.authority.mesh_hash = claim.key.mesh_hash;
    require(registry.reset_project(claim.key.project_identity, project_report) == GpuPaintAuthorityProjectStatus::Applied,
        "origin registry project");
    GpuPaintSparseHierarchyStoreOwner origin;
    origin.initialized = true; origin.facet_count = uint32_t(f.mesh.facets_count());
    SurfacePaintSparseStructuralStore origin_store;
    require(SurfacePaintSparseStructuralStore::build({1u, 1u, 1u, 0u}, 1024u,
        SurfacePaintSparseHierarchy(SurfacePaintState::Unpainted), origin_store) ==
            SurfacePaintSparseStructuralStoreStatus::Applied, "empty original Store");
    origin.store = std::move(origin_store);
    TriangleSelector::TriangleSplittingData origin_data;
    uint64_t origin_token = 0u;
    {
        auto request = f.request(); request.revision = origin.store.revision();
        request.store_identity = origin.store.identity();
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, origin.store, f.mesh,
            request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "origin exact Store candidate");
        origin_data = candidate.selector_data(); origin_token = candidate.annotation_token();
        claim.authority.store_revision = origin.store.revision(); claim.authority.store_identity = origin.store.identity();
        require(registry.claim_canonical_store(claim, origin, project_report) == GpuPaintAuthorityProjectStatus::Applied &&
            registry.publish(publication_for(claim, candidate), project_report) == GpuPaintAuthorityProjectStatus::Applied,
            "origin was really Published before Page handoff");
        require(gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, origin.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, report) == GpuPaintHierarchyCompatibilityStatus::Published,
            "origin exact annotation publication");
    }
    const auto first_page = f.page_owner->current();
    TriangleSelector::TriangleSplittingData page_data;
    uint64_t page_token = 0u;
    {
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, f.request(), candidate, report) ==
            GpuPaintHierarchyCompatibilityStatus::Prepared, "first Page candidate");
        page_data = candidate.selector_data(); page_token = candidate.annotation_token();
        require(page_token != origin_token, "origin and first stroke must have different exact annotation values");
        claim.authority.store_revision = f.baseline.revision; claim.authority.store_identity = candidate.store_identity();
        require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, candidate, project_report) ==
                GpuPaintAuthorityProjectStatus::Applied &&
            registry.publish(publication_for(claim, candidate), project_report) == GpuPaintAuthorityProjectStatus::Applied &&
            gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
                f.volume->mmu_segmentation_facets, report) == GpuPaintHierarchyCompatibilityStatus::Published,
            "first Page publication must transfer the proven origin checkpoint");
    }
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.key = claim.key; request.facet_count = uint32_t(f.mesh.facets_count());
    request.new_epoch_revision = {1u, 1u, 1u, 0u}; request.structural_node_budget = 1024u;
    request.compatibility_budget = SurfacePaintCompatibilityBudget::unlimited();
    {
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            restored.ready && restored.page_owner == f.page_owner && !restored.store.initialized &&
            !restored.page_history_preflight.armed() && !restored.private_registry &&
            f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
            f.page_owner->current() == first_page,
            "actual runtime rapid reentry must consume Page directly without changing annotation or owner");
    }
    f.volume->mmu_segmentation_facets.set_serialized(origin_data);
    {
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            restored.ready && restored.page_owner == f.page_owner && !restored.store.initialized &&
            restored.page_history_preflight.armed() && restored.private_registry && report.history_reconciled &&
            restored.page_baseline.valid() && !restored.page_baseline.receipt && !restored.page_baseline.page_authority &&
            f.page_owner->current() == first_page && f.volume->mmu_segmentation_facets.timestamp() == timestamp,
            "actual runtime first Undo must privately select the previously published implicit origin");
        GpuPaintCanonicalStoreShadowReport history_report;
        require(f.page_owner->commit_history_transition(restored.page_history_preflight, history_report) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "origin epoch-guarded commit");
        registry.swap(*restored.private_registry);
        require(f.page_owner->current()->kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage &&
            !f.page_owner->current()->cpu_backed(), "origin restore must preserve exact kind and the redo branch");
    }
    {
        GpuPaintAuthorityProjectObservation observation;
        SurfacePaintAuthorityAdmissionToken token;
        require(registry.observe_volume(claim.key, origin_token, false, observation, project_report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            registry.admit_volume(observation, token, project_report) == GpuPaintAuthorityProjectStatus::Ready,
            "a committed exact origin checkpoint remains strictly save/slice admissible");
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            restored.page_owner == f.page_owner && !restored.page_history_preflight.armed(),
            "reentry at an authorized implicit origin must not be permanently blocked");
    }
    f.volume->mmu_segmentation_facets.set_serialized(page_data);
    {
        const auto before = f.page_owner->current();
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, restored, report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
            restored.page_history_preflight.armed() && restored.private_registry &&
            restored.page_baseline.archive == f.baseline.archive && f.page_owner->current() == before,
            "actual runtime Redo must privately recover the sealed Page checkpoint");
        GpuPaintCanonicalStoreShadowReport history_report;
        require(f.page_owner->commit_history_transition(restored.page_history_preflight, history_report) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "Page Redo epoch-guarded commit");
        registry.swap(*restored.private_registry);
        require(f.page_owner->current() == first_page, "Page Redo selected a different immutable value");
    }
    {
        const auto before = f.page_owner->current();
        auto unknown = page_data; unknown.used_states.push_back(true);
        f.volume->mmu_segmentation_facets.set_serialized(std::move(unknown));
        GpuPaintAuthorityRuntimeRestoreCandidate rejected;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, f.mesh, f.volume->mmu_segmentation_facets,
            request, rejected, report) == GpuPaintAuthorityRuntimeRestoreStatus::DurableStoreRejected &&
            !rejected.ready && f.page_owner->current() == before,
            "unknown checkpoint must reject without dropping retained Page history");
    }
}

static void final_pool_pressure_test()
{
    Fixture f;
    const auto used = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
    const auto limit = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
    require(used <= limit, "encoded pool accounting overflow");
    auto retained_old_lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(limit - used);
    require(bool(retained_old_lease), "pressure fixture could not occupy the remaining encoded quota");
    const auto timestamp = f.volume->mmu_segmentation_facets.timestamp();
    const auto before = f.page_owner->current();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, f.request(), candidate, report) !=
            GpuPaintHierarchyCompatibilityStatus::Prepared && !candidate.ready() &&
        f.page_owner->current() == before && f.volume->mmu_segmentation_facets.timestamp() == timestamp &&
        SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= limit,
        "old live encoded leases must reject new output without a Store fallback or incorrect publication");
}

static void reclaimable_cache_pressure_test()
{
    bool recovered = false;
    for (uint64_t headroom = 64u; headroom <= 4096u && !recovered; headroom += 64u) {
        Fixture f;
        {
            GpuPaintHierarchyCompatibilityCandidate warm;
            GpuPaintHierarchyCompatibilityReport report;
            require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
                f.request(), warm, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
                "cache-pressure warm-up");
        }
        const auto cache = f.baseline.canonical_source->compatibility_artifacts();
        const auto* root = f.baseline.archive->root(0u);
        require(cache && root && bool(cache->find(*f.baseline.archive, *root)),
            "cache-pressure fixture must retain a proved disposable root");
        const auto used = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
        const auto limit = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
        require(used + headroom < limit, "cache-pressure quota fixture");
        auto older_output = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(limit - used - headroom);
        require(bool(older_output), "cache-pressure old output reservation");
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        const auto status = gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline,
            f.mesh, f.request(), candidate, report);
        recovered = status == GpuPaintHierarchyCompatibilityStatus::Prepared &&
            !bool(cache->find(*f.baseline.archive, *root));
        require(f.page_owner->current_page_baseline().receipt == f.baseline.receipt &&
            !f.page_owner->current()->cpu_backed() &&
            SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() <= limit,
            "pressure recovery must preserve exact authority and the fixed cap");
        if (recovered) {
            TriangleSelector selector(f.mesh); selector.deserialize(candidate.selector_data(), false);
            require(selector.serialize() == candidate.selector_data(), "reclaimed final output exact round trip");
        }
    }
    require(recovered, "a reclaimable optional root cache must not permanently block final publication preparation");
}

static void annotation_drift_test()
{
    Fixture f;
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh, f.request(), candidate, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared, "annotation drift candidate");
    f.volume->mmu_segmentation_facets.touch();
    const auto changed_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.baseline, f.mesh,
        f.volume->mmu_segmentation_facets, report) != GpuPaintHierarchyCompatibilityStatus::Published &&
        candidate.ready() && f.volume->mmu_segmentation_facets.timestamp() == changed_timestamp,
        "a complete Page candidate cannot overwrite an annotation with a changed timestamp");
}

static void joint_publication_annotation_drift_test()
{
    Fixture f;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    key.project_identity = f.model.id().id;
    key.object_id = f.model.objects.front()->id().id;
    key.volume_id = f.volume->id().id;
    key.mesh_hash = f.mesh_hash;
    require(registry.reset_project(key.project_identity, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "joint publication project");

    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "joint publication drift candidate");
    auto& annotation = f.volume->mmu_segmentation_facets;
    const auto previous_data = annotation.get_data();
    const auto target_data = candidate.selector_data();
    const auto target_token = candidate.annotation_token();
    const auto previous_page = f.page_owner->current();
    const auto previous_publications = f.compatibility.publication_count();
    require(target_data != previous_data, "joint publication drift target must differ from live data");
    annotation.touch();
    const auto changed_timestamp = annotation.timestamp();

    const GpuPaintCompatibilityPublicationSource source =
        GpuPaintCompatibilityProjectPageFinalSource{f.page_owner, f.baseline, 1u, 1u};
    const auto attempt = gpu_paint_publish_compatibility(
        {registry, f.compatibility, key, f.mesh, annotation}, source, candidate);
    require(attempt.status == GpuPaintCompatibilityPublicationStatus::Rejected,
        "joint publication must reject a changed annotation");
    require(annotation.get_data() == previous_data && annotation.timestamp() == changed_timestamp,
        "rejected joint publication must preserve live annotation data and timestamp");
    require(registry.authority_volume_count() == 0u &&
        !f.compatibility.has_published_compatibility() &&
        f.compatibility.publication_count() == previous_publications,
        "rejected joint publication must not install Registry or compatibility publication");
    require(candidate.ready() && candidate.selector_data() == target_data &&
        candidate.annotation_token() == target_token,
        "rejected joint publication must retain its exact ready candidate");
    require(f.page_owner->current() == previous_page && !previous_page->cpu_backed(),
        "rejected joint publication must retain Page authority without a CPU Store");
}

static void joint_page_projection_publication_test()
{
    for (bool painter_route : {true, false}) {
        Fixture f;
        const auto original_page = f.page_owner->current();
        GpuPaintPageStoreProjectionWitness witness;
        SurfacePaintSparseStructuralStore projected_store;
        require(f.baseline.receipt->materialize_store(1024u, projected_store, &f.cancelled, 1024u,
            nullptr, true, nullptr, false, &witness, f.baseline.receipt),
            "joint Page projection exact Store");
        GpuPaintSparseHierarchyStoreOwner store;
        store.initialized = true;
        store.facet_count = f.baseline.root_count;
        store.last_stroke_id = f.baseline.revision.stroke_id;
        store.store = std::move(projected_store);
        GpuPaintAuthorityProjectRegistry registry;
        GpuPaintAuthorityProjectReport registry_report;
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
        key.project_identity = f.model.id().id;
        key.object_id = f.model.objects.front()->id().id;
        key.volume_id = f.volume->id().id;
        key.mesh_hash = f.mesh_hash;
        require(registry.reset_project(key.project_identity, registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "joint Page projection project");
        auto& annotation = f.volume->mmu_segmentation_facets;
        const GpuPaintCompatibilityPageProjection projection{f.page_owner, f.baseline, witness};
        const GpuPaintCompatibilityPublicationSource source = painter_route ?
            GpuPaintCompatibilityPublicationSource{GpuPaintCompatibilityPainterStoreSource{
                store, GpuPaintCompatibilityPainterPageProjection{projection, true}}} :
            GpuPaintCompatibilityPublicationSource{GpuPaintCompatibilityProjectStoreSource{
                store, GpuPaintCompatibilityProjectPageProjection{projection, 1u, 1u}}};
        auto request = f.request();
        request.store_identity = store.store.identity();
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, store.store, f.mesh,
            request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "joint Page projection candidate");
        const auto first = gpu_paint_publish_compatibility(
            {registry, f.compatibility, key, f.mesh, annotation}, source, candidate);
        require(first.status == GpuPaintCompatibilityPublicationStatus::Published && !candidate.ready(),
            painter_route ? "Painter Page projection must publish and consume its candidate" :
                "Project Page projection must publish and consume its candidate");
        for (unsigned state = 1u; state <= 4u; ++state)
            require(TriangleSelector::has_facets(annotation.get_data(), EnforcerBlockerType(state)),
                "joint Page projection annotation must expose every known fixture color");
        require(!TriangleSelector::has_facets(annotation.get_data(), EnforcerBlockerType(5)),
            "joint Page projection annotation must not introduce a color absent from the fixture");
        require(f.page_owner->current() == original_page && !original_page->cpu_backed(),
            "Store projection publication must preserve the same Page without attaching a CPU Store");
        const auto require_consumer_admission = [&] {
            uint64_t annotation_token = 0u;
            GpuPaintAuthorityProjectObservation observation;
            SurfacePaintAuthorityAdmissionToken admission;
            require(gpu_paint_authority_annotation_token(annotation.get_data(), annotation_token) &&
                registry.observe_volume(key, annotation_token, false, observation, registry_report) ==
                    GpuPaintAuthorityProjectStatus::Ready &&
                registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready,
                "joint Page projection publication must admit its real annotation");
        };
        require_consumer_admission();

        request.source_annotation_timestamp = annotation.timestamp();
        GpuPaintHierarchyCompatibilityCandidate repeated_candidate;
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, store.store, f.mesh,
            request, repeated_candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "joint Page projection repeated candidate");
        const auto data_before_repeat = annotation.get_data();
        const auto timestamp_before_repeat = annotation.timestamp();
        const auto publications_before_repeat = f.compatibility.publication_count();
        const auto repeated = gpu_paint_publish_compatibility(
            {registry, f.compatibility, key, f.mesh, annotation}, source, repeated_candidate);
        require(repeated.status == GpuPaintCompatibilityPublicationStatus::Published &&
            !repeated.compatibility_report.annotation_changed && !repeated_candidate.ready() &&
            annotation.get_data() == data_before_repeat && annotation.timestamp() == timestamp_before_repeat &&
            f.compatibility.publication_count() == publications_before_repeat + 1u,
            painter_route ? "same-value Painter Page projection must publish unchanged and consume its candidate" :
                "same-value Project Page projection must publish unchanged and consume its candidate");
        require(f.page_owner->current() == original_page && !original_page->cpu_backed(),
            "same-value Store projection publication must not replace or CPU-back the Page");
        require_consumer_admission();
    }
}

static void page_failed_handoff_retry_test()
{
    Fixture f;
    GpuPaintPageCompatibilityApplicationScope previous;
    previous.key.project_identity = f.model.id().id;
    previous.key.object_id = f.model.objects.front()->id().id;
    previous.key.volume_id = f.volume->id().id;
    previous.key.mesh_hash = f.mesh_hash;
    previous.key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    previous.owner = f.page_owner; previous.baseline = f.baseline;
    previous.mesh = f.volume->mesh_ptr();
    previous.annotation_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    previous.snapshot_time = 7u;
    auto current = previous; current.snapshot_time = 8u;
    const auto decide = [&](const GpuPaintPageCompatibilityApplicationScope& requested,
        GpuPaintProjectPageState state, size_t active = 8u) {
        return gpu_paint_page_compatibility_handoff_decision(requested, &previous, state, f.model, active);
    };
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
        f.request(), candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "retry fixture must already have an exact completed Page output");
    const auto expected = candidate.selector_data();
    const auto annotation_before = f.volume->mmu_segmentation_facets.get_data();
    const auto decision = decide(current, GpuPaintProjectPageState::Failed);
    require(decision.kind == GpuPaintPageCompatibilityHandoffKind::RearmFailed && decision.invalidate_actions &&
        candidate.ready() && f.volume->mmu_segmentation_facets.get_data() == annotation_before &&
        !f.page_owner->current()->cpu_backed(),
        "an explicit exact-current Failed handoff may rearm without mutating Model or building a Store");
    require(decide(previous, GpuPaintProjectPageState::Failed).kind == GpuPaintPageCompatibilityHandoffKind::Rejected,
        "timer retries cannot refresh the captured old application snapshot");
    require(decide(current, GpuPaintProjectPageState::Superseded).kind == GpuPaintPageCompatibilityHandoffKind::Rejected,
        "Superseded cannot be treated as a same-value Failed retry");
    for (const auto state : {GpuPaintProjectPageState::Pending, GpuPaintProjectPageState::Ready}) {
        const auto normal = decide(previous, state, previous.snapshot_time);
        require(normal.kind == GpuPaintPageCompatibilityHandoffKind::KeepExisting && !normal.invalidate_actions,
            "a repeated normal same-scope handoff must preserve the queued logical-exit and slice callbacks");
        const auto rebound = decide(current, state);
        require(rebound.kind == GpuPaintPageCompatibilityHandoffKind::KeepExisting && rebound.invalidate_actions,
            "an explicitly validated changed application scope must cancel old commands");
    }
    const auto rejected = [&](GpuPaintPageCompatibilityApplicationScope wrong, const char* reason) {
        require(decide(wrong, GpuPaintProjectPageState::Failed).kind == GpuPaintPageCompatibilityHandoffKind::Rejected &&
            candidate.ready() && f.volume->mmu_segmentation_facets.get_data() == annotation_before, reason);
    };
    auto wrong = current; ++wrong.key.project_identity; rejected(wrong, "wrong project retry");
    wrong = current; ++wrong.key.object_id; rejected(wrong, "wrong object retry");
    wrong = current; ++wrong.key.volume_id; rejected(wrong, "wrong volume retry");
    wrong = current; ++wrong.key.bridge_version; rejected(wrong, "wrong scope version retry");
    wrong = current; ++wrong.key.mesh_hash; rejected(wrong, "an unchanged immutable mesh cannot gain a different verified hash");
    wrong = current; ++wrong.baseline.revision.commit_revision; rejected(wrong, "changed Page revision retry");
    wrong = current; ++wrong.baseline.semantic_identity.visible_hash; rejected(wrong, "changed Page semantic identity retry");
    wrong = current; wrong.mesh = std::make_shared<const TriangleMesh>(f.mesh); rejected(wrong, "same geometry in another mesh owner is stale");
    const auto original_mesh = f.volume->mesh_ptr();
    f.volume->set_mesh(f.mesh);
    rejected(current, "live model mesh replacement must reject an old completed Page candidate");
    auto restored_mesh = original_mesh; f.volume->set_mesh(restored_mesh);

    GpuPaintCanonicalStoreHistoryPreflight undo;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "retry fixture real Page Undo");
    rejected(current, "real Page Undo cannot rearm the old immutable Page even with the new application snapshot");
    GpuPaintCanonicalStoreHistoryPreflight redo;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "retry fixture real Page Redo");
    require(decide(current, GpuPaintProjectPageState::Failed).kind == GpuPaintPageCompatibilityHandoffKind::RearmFailed &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, candidate, f.page_owner->current_page_baseline(),
            f.mesh, f.volume->mmu_segmentation_facets, report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        f.volume->mmu_segmentation_facets.get_data() == expected && !candidate.ready() &&
        !f.page_owner->current()->cpu_backed(),
        "legal exact Failed retry must really publish the original bytes without a CPU Store");

    Fixture changed_annotation;
    previous.key.project_identity = changed_annotation.model.id().id;
    previous.key.object_id = changed_annotation.model.objects.front()->id().id;
    previous.key.volume_id = changed_annotation.volume->id().id;
    previous.key.mesh_hash = changed_annotation.mesh_hash;
    previous.owner = changed_annotation.page_owner; previous.baseline = changed_annotation.baseline;
    previous.mesh = changed_annotation.volume->mesh_ptr();
    previous.annotation_timestamp = changed_annotation.volume->mmu_segmentation_facets.timestamp();
    current = previous; current.snapshot_time = 8u;
    changed_annotation.volume->mmu_segmentation_facets.touch();
    require(!gpu_paint_page_compatibility_scope_is_current(current, changed_annotation.model, 8u),
        "annotation mutation must reject the captured publication source");
    current.annotation_timestamp = changed_annotation.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_page_compatibility_scope_is_current(current, changed_annotation.model, 8u) &&
        gpu_paint_page_compatibility_handoff_decision(current, &previous, GpuPaintProjectPageState::Failed,
            changed_annotation.model, 8u).kind == GpuPaintPageCompatibilityHandoffKind::Rejected,
        "observing a new annotation timestamp cannot authorize an old Failed Page to overwrite it");
}

static GpuPaintPageCompatibilityApplicationScope handoff_scope(Fixture& f, size_t snapshot)
{
    GpuPaintPageCompatibilityApplicationScope scope;
    scope.key.project_identity = f.model.id().id;
    scope.key.object_id = f.model.objects.front()->id().id;
    scope.key.volume_id = f.volume->id().id;
    scope.key.mesh_hash = f.mesh_hash;
    scope.owner = f.page_owner; scope.baseline = f.page_owner->current_page_baseline();
    scope.mesh = f.volume->mesh_ptr();
    scope.annotation_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    scope.snapshot_time = snapshot;
    return scope;
}

static void page_failed_local_close_takeover_test()
{
    Fixture f;
    const auto previous = handoff_scope(f, 7u);
    auto current = previous; current.snapshot_time = 8u;
    const auto allowed = [&](const GpuPaintPageCompatibilityApplicationScope& scope,
        GpuPaintProjectPageState state = GpuPaintProjectPageState::Failed,
        bool painter_on = true, uint64_t selected_object = 0u) {
        return gpu_paint_page_compatibility_local_close_takeover_allowed(scope, &previous,
            state, f.model, 8u, painter_on, selected_object ? selected_object : previous.key.object_id);
    };
    require(allowed(current), "an explicit active local close may take over the same Failed Page at a validated fresh snapshot");
    for (const auto state : {GpuPaintProjectPageState::Pending, GpuPaintProjectPageState::Ready,
            GpuPaintProjectPageState::Superseded, GpuPaintProjectPageState::NotRequired})
        require(!allowed(current, state), "a local close cannot steal a running, ready, superseded or unowned coordinator entry");
    require(!allowed(current, GpuPaintProjectPageState::Failed, false) &&
        !allowed(current, GpuPaintProjectPageState::Failed, true, previous.key.object_id + 1u) &&
        !allowed(previous), "Off, a different selection and the captured stale snapshot cannot release a Failed obligation");
    require(gpu_paint_page_compatibility_local_close_takeover_allowed(current, nullptr,
        GpuPaintProjectPageState::NotRequired, f.model, 8u, true, current.key.object_id),
        "no entry remains a validated active-close no-op");
    auto wrong = current; ++wrong.key.project_identity;
    require(!allowed(wrong) && !gpu_paint_page_compatibility_local_close_takeover_allowed(wrong, nullptr,
        GpuPaintProjectPageState::NotRequired, f.model, 8u, true, wrong.key.object_id),
        "even a no-entry probe must validate its project tuple");
    wrong = current; ++wrong.key.mesh_hash;
    require(!allowed(wrong), "a local close cannot re-label the retained immutable mesh hash");
    wrong = current; ++wrong.baseline.revision.commit_revision;
    require(!allowed(wrong), "a local close cannot release a different Page revision");
    wrong = current; wrong.owner = std::make_shared<GpuPaintCanonicalStoreOwner>();
    require(!allowed(wrong), "a local close cannot release a different canonical owner");

    GpuPaintCanonicalStoreHistoryPreflight undo, redo;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        undo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(undo, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        !allowed(current), "real Undo must prevent Failed-to-local-close transfer of the old Page");
    const auto implicit_origin = handoff_scope(f, 8u);
    require(implicit_origin.baseline.valid() && !implicit_origin.baseline.page_authority &&
        !gpu_paint_page_compatibility_scope_is_current(implicit_origin, f.model, 8u) &&
        gpu_paint_page_compatibility_local_close_takeover_allowed(implicit_origin, nullptr,
            GpuPaintProjectPageState::NotRequired, f.model, 8u, true, implicit_origin.key.object_id) &&
        !allowed(implicit_origin),
        "a validated no-entry Undo origin may close locally but cannot discharge an old Failed Page or gain native authority");
    require(f.page_owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        redo, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        f.page_owner->commit_history_transition(redo, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        allowed(current), "exact Redo may restore the retained Failed Page for an explicit local close");

    const auto authority_value = f.page_owner->current();
    TriangleSelector::TriangleSplittingData expected;
    {
        GpuPaintHierarchyCompatibilityCandidate candidate;
        GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(f.compatibility, f.baseline, f.mesh,
            f.request(), candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "local-close reference Page output");
        expected = candidate.selector_data();
    }
    GpuPaintSparseHierarchyStoreOwner projected;
    projected.initialized = true; projected.facet_count = f.baseline.root_count;
    projected.last_stroke_id = f.baseline.revision.stroke_id;
    GpuPaintPageMaterializationReport materialization;
    SurfacePaintSparseStructuralStore materialized_store;
    require(f.baseline.receipt->materialize_store(1024u, materialized_store, &f.cancelled,
        1024u, &materialization, true, nullptr, false) && materialized_store.revision() == f.baseline.revision,
        "local close must derive an independently verified exact Store from the retained Page");
    projected.store = std::move(materialized_store);
    auto request = f.request(); request.store_identity = projected.store.identity();
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(f.compatibility, projected.store, f.mesh,
        request, candidate, report) == GpuPaintHierarchyCompatibilityStatus::Prepared &&
        candidate.selector_data() == expected && allowed(current),
        "Failed-to-local-close transfer must retain the normal exact Store conversion and original encoded bytes");
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport project_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key = current.key; claim.authority.volume_id = claim.key.volume_id;
    claim.authority.mesh_hash = claim.key.mesh_hash;
    claim.authority.store_revision = projected.store.revision();
    claim.authority.store_identity = projected.store.identity();
    const auto token = candidate.annotation_token();
    require(registry.reset_project(claim.key.project_identity, project_report) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.claim_canonical_store(claim, projected, project_report) == GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication_for(claim, candidate), project_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_hierarchy_compatibility_candidate(f.compatibility, candidate, projected.store, f.mesh,
            f.volume->mmu_segmentation_facets, nullptr, report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        f.volume->mmu_segmentation_facets.get_data() == expected && f.page_owner->current() == authority_value &&
        !authority_value->cpu_backed(), "a legitimate local-close fallback must really publish while retaining Page history");
    GpuPaintAuthorityProjectObservation observation;
    SurfacePaintAuthorityAdmissionToken admission;
    require(registry.observe_volume(claim.key, token, false, observation, project_report) == GpuPaintAuthorityProjectStatus::Ready &&
        registry.admit_volume(observation, admission, project_report) == GpuPaintAuthorityProjectStatus::Ready,
        "the Published local-close Store must admit the actual subsequent slice consumer");
}

static void page_failed_cold_scope_test()
{
    Fixture f;
    const auto previous = handoff_scope(f, 7u);
    GpuPaintCanonicalStoreColdHistoryReport cold_report;
    auto completed = std::make_shared<std::promise<void>>(); auto completion = completed->get_future();
    auto preparation = f.page_owner->prepare_cold_history(cold_report, [completed] { completed->set_value(); });
    require(preparation && completion.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
        f.page_owner->poll_cold_history(preparation, cold_report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready,
        "Failed scope cold migration preparation");
    {
        GpuPaintCanonicalStorePublicationToken transaction;
        require(f.page_owner->adopt_cold_history(preparation, transaction, cold_report) &&
            f.page_owner->commit_page_publication(transaction), "Failed scope exact cold migration commit");
    }
    auto current = handoff_scope(f, 8u);
    require(current.baseline.archive != previous.baseline.archive && !current.baseline.archive->cold_blocks.empty() &&
        gpu_paint_page_compatibility_handoff_decision(current, &previous, GpuPaintProjectPageState::Failed,
            f.model, 8u).kind == GpuPaintPageCompatibilityHandoffKind::RearmFailed &&
        gpu_paint_page_compatibility_local_close_takeover_allowed(current, &previous,
            GpuPaintProjectPageState::Failed, f.model, 8u, true, current.key.object_id),
        "verified storage-only cold migration must preserve exact Failed retry and local-close eligibility");
    for (const auto state : {GpuPaintProjectPageState::Pending, GpuPaintProjectPageState::Ready}) {
        const auto decision = gpu_paint_page_compatibility_handoff_decision(current, &previous, state, f.model, 8u);
        require(decision.kind == GpuPaintPageCompatibilityHandoffKind::Register && decision.invalidate_actions,
            "a cold Pending/Ready handoff must replace the old physical candidate tuple rather than retain it");
    }
    f.volume->mmu_segmentation_facets.touch();
    current.annotation_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(gpu_paint_page_compatibility_scope_is_current(current, f.model, 8u) &&
        gpu_paint_page_compatibility_handoff_decision(current, &previous, GpuPaintProjectPageState::Failed,
            f.model, 8u).kind == GpuPaintPageCompatibilityHandoffKind::Rejected &&
        !gpu_paint_page_compatibility_local_close_takeover_allowed(current, &previous,
            GpuPaintProjectPageState::Failed, f.model, 8u, true, current.key.object_id),
        "a physical cold rebind must not bypass the retained failed application's annotation epoch");
}

#include "test_deferred_slice_action.ipp"
#include "test_page_close_reentry.ipp"
#include "test_internal_reset_action.ipp"
#include "test_reset_application_history.ipp"

#ifdef _WIN32
static LONG WINAPI native_test_failure(EXCEPTION_POINTERS* exception)
{
    // This console suite must report native crashes as failures, rather than
    // waiting for the application's interactive crash-reporting machinery.
    const DWORD code = exception && exception->ExceptionRecord ?
        exception->ExceptionRecord->ExceptionCode : 3u;
    const void* address = exception && exception->ExceptionRecord ?
        exception->ExceptionRecord->ExceptionAddress : nullptr;
    char message[160]{};
    const int count = sprintf_s(message, "Native publication test failure: code=0x%08lx address=%p\n", code, address);
    DWORD written = 0u;
    if (count > 0) WriteFile(GetStdHandle(STD_ERROR_HANDLE), message, DWORD(count), &written, nullptr);
    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif


// These are the real immutable start/poll/take/publish boundaries used by the
// Coordinator. The GUI gate separately proves its first complete Scene frame
// and ACK ordering; a CPU fixture cannot manufacture that renderer evidence.
static GpuPaintHierarchyCompatibilityPrewarmStatus wait_private_page_task(
    const GpuPaintHierarchyCompatibilityMaterializationTask& task,
    GpuPaintHierarchyCompatibilityMaterializationSnapshot& snapshot)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const auto status = gpu_paint_poll_hierarchy_compatibility_materialization(task, snapshot);
        if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Running) return status;
        require(std::chrono::steady_clock::now() < deadline, "private Page producer did not terminate");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

static void private_page_prepare_before_scene_test()
{
    Fixture f;
    const auto original_data = f.volume->mmu_segmentation_facets.get_data();
    const auto original_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    uint64_t original_token = 0u;
    require(gpu_paint_authority_annotation_token(original_data, original_token), "private prepare old Model token");
    const auto page_value = f.page_owner->current();
    const auto history_cursor = f.page_owner->history_cursor();
    const auto model_unchanged = [&] {
        uint64_t token = 0u;
        require(f.volume->mmu_segmentation_facets.get_data() == original_data &&
            f.volume->mmu_segmentation_facets.timestamp() == original_timestamp &&
            gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(), token) &&
            token == original_token && f.compatibility.publication_count() == 0u &&
            !f.compatibility.has_published_compatibility() &&
            f.page_owner->current() == page_value && f.page_owner->history_cursor() == history_cursor &&
            !f.page_owner->current()->cpu_backed(),
            "private preparation or Scene failure mutated Model/history/annotation truth");
    };
    auto request = f.request(); request.immutable_worker_inputs = false;
    GpuPaintHierarchyCompatibilityMaterializationTask task;
    auto notified = std::make_shared<std::promise<void>>();
    auto notification = notified->get_future();
    require(gpu_paint_start_page_final_compatibility_materialization(task, f.compatibility, f.baseline, request),
        "private Page start before Scene consumer");
    task.set_completion_callback([notified] { try { notified->set_value(); } catch (...) {} });
    GpuPaintHierarchyCompatibilityMaterializationSnapshot snapshot;
    require(wait_private_page_task(task, snapshot) == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
        notification.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
        snapshot.revision == f.baseline.revision && snapshot.mesh_hash == f.mesh_hash &&
        snapshot.source_annotation_timestamp == original_timestamp, "early Ready exact immutable scope/callback");
    model_unchanged();
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
    GpuPaintHierarchyCompatibilityReport report;
    uint64_t elapsed = 0u;
    require(gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, report, elapsed) ==
        GpuPaintHierarchyCompatibilityPrewarmStatus::Ready && candidate && candidate->ready() &&
        candidate->page_native() && candidate->page_baseline_matches(f.baseline) &&
        candidate->source_annotation_timestamp() == original_timestamp, "early Page candidate take");
    model_unchanged();
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = f.model.id().id; key.object_id = f.model.objects.front()->id().id;
    key.volume_id = f.volume->id().id; key.mesh_hash = f.mesh_hash;
    GpuPaintPageDisplayLeaseState scene;
    auto bad_scene_key = key; ++bad_scene_key.bridge_version;
    require(!scene.bind_pending(bad_scene_key, f.page_owner, f.baseline, original_timestamp) &&
        scene.route() == GpuPaintPageDisplayLeaseRoute::None,
        "Scene admission failure was accepted");
    require(gpu_paint_cancel_hierarchy_compatibility_candidate(f.compatibility, *candidate) ==
        GpuPaintHierarchyCompatibilityStatus::Cancelled && !candidate->ready(), "cancel rejected Scene's private candidate");
    candidate.reset(); task.reset();
    model_unchanged();

    // A cancellation while a detached producer is paused cannot publish. Its
    // terminal failure report remains readable until the normal owner poll
    // retires it; an early prepare-only tick must not erase this evidence.
    request = f.request(); request.immutable_worker_inputs = false;
    request.background_work = std::make_shared<SurfacePaintBackgroundWorkControl>();
    request.background_work->pause_for_ms(30000u);
    require(gpu_paint_start_page_final_compatibility_materialization(task, f.compatibility, f.baseline, request),
        "private paused producer start");
    task.request_cancel();
    require(wait_private_page_task(task, snapshot) == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed,
        "private cancelled producer did not fail closed");
    GpuPaintHierarchyCompatibilityReport repeated_report;
    uint64_t repeated_elapsed = 0u;
    require(gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, report, elapsed) ==
        GpuPaintHierarchyCompatibilityPrewarmStatus::Failed && !candidate && task.valid() &&
        report.status == GpuPaintHierarchyCompatibilityStatus::Cancelled &&
        gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, repeated_report, repeated_elapsed) ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Failed && !candidate && task.valid() &&
        repeated_report.status == report.status && repeated_report.page_final_producer == report.page_final_producer &&
        repeated_report.page_materialization_failure == report.page_materialization_failure && repeated_elapsed == elapsed,
        "failed private task consumption lost the original cancellation report");
    task.reset(); model_unchanged();

    request = f.request(); request.immutable_worker_inputs = false;
    request.budget.max_accounted_bytes = 1u;
    require(gpu_paint_start_page_final_compatibility_materialization(task, f.compatibility, f.baseline, request) &&
        wait_private_page_task(task, snapshot) == GpuPaintHierarchyCompatibilityPrewarmStatus::Failed &&
        gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, report, elapsed) ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Failed && !candidate &&
        report.status == GpuPaintHierarchyCompatibilityStatus::BudgetExceeded && task.valid(),
        "private early producer bypassed its original byte ceiling");
    require(gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, repeated_report, repeated_elapsed) ==
        GpuPaintHierarchyCompatibilityPrewarmStatus::Failed && !candidate && task.valid() &&
        repeated_report.status == report.status &&
        repeated_report.materialization_report.result == report.materialization_report.result &&
        repeated_report.materialization_report.required.total_accounted_bytes == report.materialization_report.required.total_accounted_bytes &&
        repeated_report.page_materialization_failure == report.page_materialization_failure && repeated_elapsed == elapsed,
        "failed private task consumption lost the original budget report");
    task.reset(); model_unchanged();

    // Retry through exactly the same producer and ordinary publication API.
    // A Ready worker remains private until the owner explicitly publishes it.
    request = f.request(); request.immutable_worker_inputs = false;
    require(gpu_paint_start_page_final_compatibility_materialization(task, f.compatibility, f.baseline, request) &&
        wait_private_page_task(task, snapshot) == GpuPaintHierarchyCompatibilityPrewarmStatus::Ready &&
        gpu_paint_take_hierarchy_compatibility_materialization(task, candidate, report, elapsed) ==
            GpuPaintHierarchyCompatibilityPrewarmStatus::Ready && candidate && candidate->ready(), "private retry ready");
    model_unchanged();
    require(scene.bind_pending(key, f.page_owner, f.baseline, original_timestamp) && scene.handoff_pending(),
        "exact retry Scene Page binding");
    const auto expected = candidate->selector_data();
    const auto token = candidate->annotation_token();
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityProjectClaim claim;
    claim.key = key; claim.authority.volume_id = key.volume_id; claim.authority.mesh_hash = f.mesh_hash;
    claim.authority.store_revision = f.baseline.revision; claim.authority.store_identity = candidate->store_identity();
    require(registry.reset_project(key.project_identity, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
        "private retry Registry scope");
    const auto publication = publication_for(claim, *candidate);
    // Registry publication and Model application are explicit owner-thread
    // calls here, never effects of start/poll/take. Actual frame ACK is GUI-only.
    require(registry.claim_canonical_page(claim, f.page_owner, f.baseline, *candidate, registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied &&
        registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied &&
        gpu_paint_publish_page_final_compatibility(f.compatibility, *candidate, f.baseline, f.mesh,
            f.volume->mmu_segmentation_facets, report) == GpuPaintHierarchyCompatibilityStatus::Published,
        "private retry complete original publication");
    const auto published_timestamp = f.volume->mmu_segmentation_facets.timestamp();
    require(published_timestamp != original_timestamp && f.volume->mmu_segmentation_facets.get_data() == expected &&
        !candidate->ready() && f.compatibility.publication_count() == 1u &&
        f.compatibility.published_annotation_token() == token &&
        scene.promote(registry, key, f.baseline, published_timestamp, token, claim.authority.store_identity,
            registry_report) == GpuPaintAuthorityProjectStatus::Ready && !scene.handoff_pending(),
        "private retry did not publish exactly one complete Page value");
    require(gpu_paint_publish_page_final_compatibility(f.compatibility, *candidate, f.baseline, f.mesh,
        f.volume->mmu_segmentation_facets, report) != GpuPaintHierarchyCompatibilityStatus::Published &&
        f.compatibility.publication_count() == 1u && f.volume->mmu_segmentation_facets.timestamp() == published_timestamp &&
        f.volume->mmu_segmentation_facets.get_data() == expected && f.page_owner->current() == page_value &&
        f.page_owner->history_cursor() == history_cursor && !f.page_owner->current()->cpu_backed(),
        "consumed private candidate published twice or replaced Page/history truth");
    std::cout << "PASS private_page_prepare_before_scene early_ready_private=1 cancelled_retained=1"
        << " failed_report_repeatable=1 scene_admission_failure_retained=1 one_explicit_publication=1\n";
}

int main() {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(native_test_failure);
#endif
    try {
        const auto run = [](const char* name, void (*test)()) {
            std::cout << "Running " << name << std::endl;
            test();
        };
        run("publication", publication_test);
        run("private_page_prepare_before_scene", private_page_prepare_before_scene_test);
        run("scene_page_lease", scene_page_lease_test);
        run("registry_page", registry_page_test);
        run("store_to_page_barrier_reseed", store_to_page_barrier_reseed_test);
        run("runtime_checkpoint_origin", runtime_checkpoint_origin_test);
        run("final_pool_pressure", final_pool_pressure_test);
        run("reclaimable_cache_pressure", reclaimable_cache_pressure_test);
        run("annotation_drift", annotation_drift_test);
        run("joint_publication_annotation_drift", joint_publication_annotation_drift_test);
        run("joint_page_projection_publication", joint_page_projection_publication_test);
        run("page_failed_handoff_retry", page_failed_handoff_retry_test);
        run("page_failed_local_close_takeover", page_failed_local_close_takeover_test);
        run("page_failed_cold_scope", page_failed_cold_scope_test);
        run("deferred_slice_action", deferred_slice_action_test);
        run("page_close_reentry", page_close_reentry_test);
        run("internal_reset_action", internal_reset_action_test);
        run("internal_reset_action_scope", internal_reset_action_scope_test);
        run("internal_clear_all_history", internal_clear_all_history_test);
        run("reset_application_history", reset_application_history_test);
        std::cout << "Page final publication regression passed\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
