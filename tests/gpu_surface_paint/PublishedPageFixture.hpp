#ifndef GPU_PAINT_TEST_PUBLISHED_PAGE_FIXTURE_HPP
#define GPU_PAINT_TEST_PUBLISHED_PAGE_FIXTURE_HPP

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


#endif
