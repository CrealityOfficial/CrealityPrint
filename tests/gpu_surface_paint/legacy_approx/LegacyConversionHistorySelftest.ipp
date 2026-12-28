// CPU transaction fixture: actual importer, Page owner and registry operations.
// Snapshot metadata below is synthetic; Plater/GUI restore and file IO need their separate regressions.
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/LegacyConversionSelector.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <atomic>

namespace legacy_conversion_history_test {
using namespace Slic3r;
using namespace Slic3r::GUI;
static void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
static UndoRedo::Snapshot snapshot(size_t time, uint64_t project, bool top = false)
{
    UndoRedo::SnapshotData data; data.snapshot_type = UndoRedo::SnapshotType::GizmoAction;
    return UndoRedo::Snapshot(top ? "@@@ Topmost @@@" : "painting", time, project, data);
}
static void run_case(const TriangleSelector::TriangleSplittingData& original_source, const TriangleMesh& mesh, bool publish_native)
{
    Model model; auto* object = model.add_object(); auto* volume = object->add_volume(mesh);
    check(volume->mmu_segmentation_facets.set_serialized(original_source), "history original annotation install");
    const Model original_model(model);
    const auto original = std::make_shared<const TriangleSelector::TriangleSplittingData>(original_source);
    auto converted = SurfacePaintLegacyApprox::convert(*original, volume->mesh().its, Transform3d::Identity());
    check(bool(converted), "history fixture real approximate conversion");
    GpuPaintAuthorityModelVolumeKey key;
    key.project_identity = model.id().id; key.object_id = object->id().id; key.volume_id = volume->id().id;
    check(gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), key.mesh_hash), "history exact mesh hash");
    uint64_t old_token = 0u, new_token = 0u;
    check(gpu_paint_authority_annotation_token(*original, old_token) &&
        gpu_paint_authority_annotation_token(*converted.annotation, new_token) && old_token != new_token,
        "history genuinely different converted annotation");
    std::vector<UndoRedo::Snapshot> metadata{snapshot(2u, key.project_identity), snapshot(3u, 0u, true)};
    GpuPaintAuthorityProjectRegistry registry; GpuPaintAuthorityProjectReport report;
    check(registry.reset_project(model.id().id, report) == GpuPaintAuthorityProjectStatus::Applied, "history registry project");
    check(registry.record_legacy_conversion(key, volume->mesh_ptr(), original, old_token, new_token, metadata, 2u, 3u, report) ==
        GpuPaintAuthorityProjectStatus::Applied, "real conversion receipt captures exact original data and adjacent action");
    check(volume->mmu_segmentation_facets.set_serialized(*converted.annotation), "adopt converted only after original snapshot captured");
    const Model converted_model(model);
    GpuPaintAuthorityRuntimeRestoreRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority; request.key = key;
    request.facet_count = uint32_t(volume->mesh().facets_count()); request.new_epoch_revision = {1u, 1u, 1u, 0u};
    request.structural_node_budget = 2'000'000u;
    GpuPaintAuthorityRuntimeRestoreCandidate imported; GpuPaintAuthorityRuntimeRestoreReport imported_report;
    check(gpu_paint_prepare_authority_runtime_restore(registry, volume->mesh(), volume->mmu_segmentation_facets,
        request, imported, imported_report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && imported.private_registry,
        "converted seed must use production strict runtime importer");
    registry.swap(*imported.private_registry);
    {
        auto derivative = registry;
        check(!derivative.retire_legacy_conversion_seed_after_restore(key.project_identity + 1u, key.object_id,
                key.volume_id, volume->mesh_ptr(), old_token) &&
            !derivative.retire_legacy_conversion_seed_after_restore(key.project_identity, key.object_id,
                key.volume_id, std::make_shared<TriangleMesh>(mesh), old_token) &&
            !derivative.retire_legacy_conversion_seed_after_restore(key.project_identity, key.object_id,
                key.volume_id, volume->mesh_ptr(), new_token), "restore must retain matching or unrelated import seeds");
        check(derivative.retire_legacy_conversion_seed_after_restore(key.project_identity, key.object_id,
                key.volume_id, volume->mesh_ptr(), old_token).has_value() && derivative.authority_volume_count() == 0u,
            "closed application restore must retire an obsolete import seed");
        GpuPaintLegacyConversionBoundary retained;
        check(derivative.legacy_conversion_boundary(metadata, 3u, 2u, retained) &&
            derivative.legacy_conversion_original(key, volume->mesh_ptr(), old_token) == original,
            "retiring an import derivative must preserve exact conversion Undo data");
    }
    {
        GpuPaintLegacyConversionBoundary first;
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> next;
        check(registry.legacy_conversion_boundary(metadata, 3u, 2u, first) &&
            registry.prepare_legacy_conversion_navigation(first, volume->mesh_ptr(), new_token, next, report) ==
                GpuPaintAuthorityProjectStatus::Ready && next, "conversion Undo works before any native paint or topology publication");
        volume->mmu_segmentation_facets.assign(original_model.objects.front()->volumes.front()->mmu_segmentation_facets);
        registry.swap(*next); next.reset();
        metadata.back() = snapshot(3u, key.project_identity, true);
        check(registry.legacy_conversion_boundary(metadata, 2u, 3u, first) &&
            registry.prepare_legacy_conversion_navigation(first, volume->mesh_ptr(), old_token, next, report) ==
                GpuPaintAuthorityProjectStatus::Ready && next, "conversion-only Redo restores the same strict imported Store");
        volume->mmu_segmentation_facets.assign(converted_model.objects.front()->volumes.front()->mmu_segmentation_facets);
        registry.swap(*next);
    }
    const auto store_receipt = imported.store.store.snapshot_receipt();
    auto source = CanonicalPageSource::create(store_receipt, request.facet_count);
    auto origin_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
    check(source && GpuPaintCanonicalPageReceipt::prepare_store_projection(source, store_receipt, imported.store.store.revision(),
        store_receipt.identity(), request.facet_count, store_receipt.snapshot().default_state, *origin_receipt), "official imported Page seed");
    auto owner = std::make_shared<GpuPaintCanonicalStoreOwner>(); GpuPaintCanonicalStoreShadowReport shadow;
    check(owner->seed_store_projection(origin_receipt, imported.store.store.revision(), store_receipt.identity(),
        store_receipt.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded, "official StoreProjection owner");
    const auto seed = owner->current();
    {
        const GpuPaintApplicationHistoryNavigation navigation{3u, 4u, true, false};
        std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> context;
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> candidate;
        check(registry.capture_imported_snapshot_navigation(key, request.facet_count, 1u, 1u, owner,
                navigation, 4u, old_token, 99u, context, report) == GpuPaintAuthorityProjectStatus::Ready &&
            registry.prepare_imported_snapshot_reseed(key, request.facet_count, 1u, 1u, context,
                4u, old_token, 99u, candidate, report) == GpuPaintAuthorityProjectStatus::Ready && candidate,
            "history-free import reseed must use its exact navigation proof");
        GpuPaintLegacyConversionBoundary retained;
        check(candidate->authority_volume_count() == 0u &&
            candidate->legacy_conversion_boundary(metadata, 3u, 2u, retained) &&
            candidate->legacy_conversion_original(key, volume->mesh_ptr(), old_token) == original,
            "live painter reseed must preserve compact conversion history like closed-gizmo restore");
    }
    {
        auto derivative = registry;
        GpuPaintLegacyConversionBoundary boundary;
        check(derivative.legacy_conversion_boundary(metadata, 3u, 2u, boundary) &&
            derivative.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, owner, new_token, report) ==
                GpuPaintAuthorityProjectStatus::Applied, "retain a history-free conversion Page seed");
        check(derivative.retire_legacy_conversion_seed_after_restore(key.project_identity, key.object_id,
                key.volume_id, volume->mesh_ptr(), old_token).has_value() && derivative.authority_volume_count() == 0u,
            "closed history restore must retire a retained Page import with no native edits");
    }
    GpuPaintHierarchyCompatibilityOwner compatibility;
    SurfacePaintFacetTopology topology; PaintTopologyBuildReport topology_report;
    check(surface_paint_build_facet_topology(volume->mesh().its, topology, topology_report) == PaintTopologyBuildResult::Success,
        "history native publication topology");
    auto raw = std::make_shared<SurfacePaintCompatibilityTopology>();
    auto canonical = std::make_shared<SurfacePaintCanonicalCompatibilityTopology>(); SurfacePaintCompatibilityBuildReport build;
    check(gpu_paint_build_hierarchy_compatibility_topology(volume->mesh(), topology, *raw) == SurfacePaintCompatibilityResult::Success &&
        surface_paint_build_canonical_compatibility_topology(*raw, *canonical, build) == SurfacePaintCompatibilityResult::Success,
        "history canonical topology");
    GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;
    warm.status = GpuPaintHierarchyCompatibilityPrewarmStatus::Ready; warm.result = SurfacePaintCompatibilityResult::Success;
    warm.volume_id = key.volume_id; warm.mesh_hash = key.mesh_hash; warm.mesh_revision = 1u; warm.facet_count = request.facet_count;
    warm.topology = raw; warm.canonical_topology = canonical;
    check(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility, warm) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "native publication frozen topology");
    const auto paint = [&](uint32_t state) {
        uint64_t previous_model_token = 0u;
        check(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(), previous_model_token), "native source annotation token");
        const auto before = owner->current_page_baseline(); auto revision = before.revision;
        ++revision.commit_revision; ++revision.stroke_id;
        const uint32_t source_pages = before.archive->source_page_capacity;
        GpuPaintArchiveInput edit{source_pages + before.archive->page_capacity(), {0u}, {{state, 1u, UINT32_MAX, 0u}}, {}};
        const auto changed = GpuPaintWorkingPageArchive::prepare(before.archive, request.facet_count, source_pages, {edit});
        auto page = std::make_shared<GpuPaintCanonicalPageReceipt>();
        check(changed && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(changed, revision, request.facet_count,
            before.default_state, before.revision.commit_revision, revision.stroke_id, before.semantic_identity,
            GpuPaintCanonicalPageAuthorityOperation::Brush, *page) == GpuPaintTerminalPageCandidateStatus::Prepared, "native brush receipt");
        auto retained = owner->preflight_page_publication(page, revision, page->page_semantic_identity());
        GpuPaintCanonicalStorePublicationToken transaction;
        check(owner->publish_terminal_page_transaction(page, revision, page->page_semantic_identity(), 8u, retained, transaction, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::Published && owner->commit_page_publication(transaction), "native brush history commit");
        if (!publish_native) return; // Real interactive native paint defers Model/Registry publication.
        const auto baseline = owner->current_page_baseline();
        std::atomic<bool> cancelled{false}; GpuPaintHierarchyCompatibilityPrepareRequest prepare;
        prepare.rollout_stage = request.rollout_stage; prepare.volume_id = key.volume_id; prepare.revision = revision;
        prepare.mesh_hash = key.mesh_hash; prepare.source_annotation_timestamp = volume->mmu_segmentation_facets.timestamp();
        prepare.structural_store_published = true; prepare.has_pending_work = false; prepare.immutable_worker_inputs = true;
        prepare.cancellation_requested = &cancelled; prepare.budget = SurfacePaintCompatibilityBudget::unlimited();
        prepare.budget.max_accounted_bytes = SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();
        GpuPaintHierarchyCompatibilityCandidate candidate; GpuPaintHierarchyCompatibilityReport prepared;
        check(gpu_paint_prepare_page_final_compatibility(compatibility, baseline, volume->mesh(), prepare, candidate, prepared) ==
            GpuPaintHierarchyCompatibilityStatus::Prepared, "actual native brush compatibility");
        GpuPaintAuthorityProjectClaim claim; claim.key = key; claim.authority.volume_id = key.volume_id;
        claim.authority.mesh_hash = key.mesh_hash; claim.authority.store_revision = revision; claim.authority.store_identity = candidate.store_identity();
        GpuPaintHierarchyCompatibilityHistoryReceipt exact;
        check(gpu_paint_capture_hierarchy_compatibility_history_receipt(candidate, exact), "native publication receipt");
        GpuPaintAuthorityProjectPublication publication; publication.key = key; publication.authority.claim = claim.authority;
        publication.authority.barrier = candidate.barrier_token(); publication.authority.annotation_token = candidate.annotation_token();
        GpuPaintAuthorityCompatibilityReceipt proof;
        proof.source_revision = exact.revision; proof.store_identity = exact.store_identity; proof.annotation_token = exact.annotation_token;
        proof.barrier = exact.barrier; proof.source_topology_hash = exact.topology_hash; proof.topology = exact.topology;
        proof.canonical_topology = exact.canonical_topology; proof.composed_projection = exact.composed_projection;
        publication.compatibility_receipt = proof;
        check(registry.claim_canonical_page(claim, owner, baseline, candidate, report, previous_model_token) == GpuPaintAuthorityProjectStatus::Applied &&
            gpu_paint_publish_page_final_compatibility(compatibility, candidate, baseline, volume->mesh(), volume->mmu_segmentation_facets, prepared) ==
                GpuPaintHierarchyCompatibilityStatus::Published && registry.publish(publication, report) == GpuPaintAuthorityProjectStatus::Applied,
            "actual Model and registry native publication");
    };
    paint(3u); paint(4u);
    const auto final_value = owner->current();
    check(owner->history_size() == 2u && owner->history_cursor() == 2u, "two real native edits must precede conversion Undo");
    {
        auto exited = metadata;
        exited.back() = snapshot(3u, key.project_identity);
        exited.back().snapshot_data.snapshot_type = UndoRedo::SnapshotType::LeavingGizmoWithAction;
        exited.push_back(snapshot(4u, key.project_identity));
        exited.back().snapshot_data.snapshot_type = UndoRedo::SnapshotType::EnteringGizmo;
        exited.push_back(snapshot(5u, 0u, true));
        GpuPaintLegacyConversionBoundary route;
        check(registry.legacy_conversion_boundary(exited, 5u, 2u, route), "real tool-only suffix preserves conversion action navigation");
        exited[1u].snapshot_data.snapshot_type = UndoRedo::SnapshotType::Action;
        check(!registry.legacy_conversion_boundary(exited, 5u, 2u, route), "ordinary Model edits cannot masquerade as a tool-only suffix");
    }
    metadata.back() = snapshot(3u, key.project_identity); metadata.push_back(snapshot(4u, key.project_identity));
    metadata.push_back(snapshot(5u, key.project_identity, true));
    GpuPaintLegacyConversionBoundary boundary;
    check(!registry.legacy_conversion_boundary(metadata, 5u, 2u, boundary), "conversion must not authorize multi-step jumps over Page edits");
    check(registry.legacy_conversion_boundary(metadata, 3u, 2u, boundary), "conversion endpoint proof survives later action capture");
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> candidate;
    if (publish_native)
        check(registry.prepare_legacy_conversion_navigation(boundary, volume->mesh_ptr(), new_token, candidate, report) !=
            GpuPaintAuthorityProjectStatus::Ready && !candidate, "conversion cannot suspend a painted Page cursor");
    check(registry.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, owner, new_token, report) !=
        GpuPaintAuthorityProjectStatus::Applied && owner->history_cursor() == 2u, "conversion preflight cannot bind a painted runtime cursor");
    std::shared_ptr<GpuPaintCanonicalStoreOwner> leased; std::shared_ptr<const GpuPaintCanonicalStoreValue> origin;
    GpuPaintAuthorityCompatibilityReceipt origin_publication;
    if (publish_native)
        check(registry.lease_published_page_checkpoint_for_painter(key, request.facet_count, 1u, 1u, new_token,
            leased, origin, origin_publication, report) == GpuPaintAuthorityProjectStatus::Ready && leased == owner && origin == seed,
            "native history must retain its actual converted import-origin checkpoint");
    GpuPaintCanonicalStoreHistoryPreflight transition; GpuPaintCanonicalPageBaseline target;
    check(owner->prepare_page_history_transition_to_value(seed, transition, target, shadow) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,
        "prepare real native Undo to conversion seed");
    if (publish_native) {
        GpuPaintAuthorityProjectRegistry rebound(registry); GpuPaintAuthorityCompatibilityHistoryReuse reuse;
        check(rebound.rebind_published_page_checkpoint_for_painter(key, owner, seed, target, new_token, reuse, report) ==
            GpuPaintAuthorityProjectStatus::Applied, "published seed exact registry rebind");
        registry.swap(rebound);
    }
    check(owner->commit_history_transition(transition, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "restore seed without clearing native redo");
    volume->mmu_segmentation_facets.assign(converted_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    check(owner->history_cursor() == 0u && owner->history_size() == 2u, "seed retains complete two-edit redo branch");
    if (!publish_native) {
        GpuPaintCanonicalPageBaseline unused;
        check(registry.lease_canonical_page_for_painter(key, request.facet_count, 1u, 1u, new_token,
            leased, unused, origin_publication, report) == GpuPaintAuthorityProjectStatus::NotApplicable && !leased,
            "deferred native publication leaves a Store-only Registry, reproducing real GUI entry");
        check(registry.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, owner, old_token, report) !=
            GpuPaintAuthorityProjectStatus::Applied &&
            registry.retain_legacy_conversion_page(boundary, metadata, 5u, 2u, owner, new_token, report) !=
            GpuPaintAuthorityProjectStatus::Applied, "wrong source token or nonadjacent action cannot bind runtime history");
        GpuPaintAuthorityProjectRegistry other; GpuPaintAuthorityRuntimeRestoreCandidate imported_other;
        check(other.reset_project(key.project_identity, report) == GpuPaintAuthorityProjectStatus::Applied &&
            gpu_paint_prepare_authority_runtime_restore(other, volume->mesh(), volume->mmu_segmentation_facets,
                request, imported_other, imported_report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported,
            "independently imported identical source for wrong-backing regression");
        const auto other_store = imported_other.store.store.snapshot_receipt();
        auto other_source = CanonicalPageSource::create(other_store, request.facet_count);
        auto other_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
        auto other_page = std::make_shared<GpuPaintCanonicalStoreOwner>();
        check(other_source && GpuPaintCanonicalPageReceipt::prepare_store_projection(other_source, other_store,
            imported_other.store.store.revision(), other_store.identity(), request.facet_count,
            other_store.snapshot().default_state, *other_receipt) &&
            other_page->seed_store_projection(other_receipt, imported_other.store.store.revision(), other_store.identity(),
                other_store.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
            "independent equal-content runtime seed");
        check(registry.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, other_page, new_token, report) !=
            GpuPaintAuthorityProjectStatus::Applied &&
            registry.lease_canonical_page_for_painter(key, request.facet_count, 1u, 1u, new_token,
                leased, unused, origin_publication, report) == GpuPaintAuthorityProjectStatus::NotApplicable && !leased &&
            volume->mmu_segmentation_facets.get_data() == converted_model.objects.front()->volumes.front()->mmu_segmentation_facets.get_data(),
            "equal content with different Store backing is rejected without changing Registry or Model");
    }
    const auto retained = registry.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, owner, new_token, report);
    check(retained == (publish_native ? GpuPaintAuthorityProjectStatus::Ready : GpuPaintAuthorityProjectStatus::Applied) &&
        registry.retain_legacy_conversion_page(boundary, metadata, 3u, 2u, owner, new_token, report) == GpuPaintAuthorityProjectStatus::Ready,
        "real conversion edge retains the exact same runtime Page atomically and idempotently");
    check(registry.remember_legacy_conversion_directions(key.project_identity, key.object_id,
        {{4u, key.volume_id}, {5u, key.volume_id}}, {{4u, {3u, key.volume_id}}, {5u, {4u, key.volume_id}}}), "retain exact native direction proofs");
    check(registry.prepare_legacy_conversion_navigation(boundary, std::make_shared<TriangleMesh>(volume->mesh()), new_token, candidate, report) !=
        GpuPaintAuthorityProjectStatus::Ready && !candidate, "same geometry in another owner cannot redeem conversion");
    check(registry.prepare_legacy_conversion_navigation(boundary, volume->mesh_ptr(), old_token, candidate, report) !=
        GpuPaintAuthorityProjectStatus::Ready && !candidate, "wrong source value cannot suspend owner");
    check(registry.prepare_legacy_conversion_navigation(boundary, volume->mesh_ptr(), new_token, candidate, report) ==
        GpuPaintAuthorityProjectStatus::Ready && candidate && registry.authority_volume_count() == 1u,
        "Undo prepares private exact original/retained-native split without live mutation");
    const char* selector_reason = nullptr;
    check(!gpu_paint_prepare_legacy_conversion_selector(volume->mesh_ptr(), *original,
        uint32_t(EnforcerBlockerType::ExtruderMax), selector_reason, 0u) &&
        volume->mmu_segmentation_facets.get_data() == converted_model.objects.front()->volumes.front()->mmu_segmentation_facets.get_data(),
        "conversion Undo CPU preflight honors GPU fallback admission without mutating Model");
    {
        auto& ledger = surface_paint_host_memory();
        const auto before = ledger.stats().used_bytes;
        auto damaged = *original; damaged.bitstream.pop_back();
        check(!gpu_paint_prepare_legacy_conversion_selector(volume->mesh_ptr(), damaged,
            uint32_t(EnforcerBlockerType::ExtruderMax), selector_reason) &&
            !gpu_paint_prepare_legacy_conversion_selector(volume->mesh_ptr(), *original, 0u, selector_reason) &&
            ledger.stats().used_bytes == before && *original == original_source,
            "CPU fallback rejects malformed stream and insufficient state range without changing input or retaining allocations");
        auto prepared = gpu_paint_prepare_legacy_conversion_selector(volume->mesh_ptr(), *original,
            uint32_t(EnforcerBlockerType::ExtruderMax), selector_reason);
        check(prepared && prepared->serialize() == *original && ledger.stats().used_bytes > before,
            "prepared exact original CPU selector owns its admitted Host reservation");
        const auto charged = ledger.stats().used_bytes;
        auto retained = prepared; prepared.reset();
        check(ledger.stats().used_bytes == charged && retained->serialize() == *original,
            "shared selector aliases retain the reservation until the last owner");
        retained.reset();
        check(ledger.stats().used_bytes == before, "last selector owner releases its complete Host reservation");
    }
    auto prepared_original = gpu_paint_prepare_legacy_conversion_selector(volume->mesh_ptr(), *original,
        uint32_t(EnforcerBlockerType::ExtruderMax), selector_reason);
    check(prepared_original && prepared_original->serialize() == *original &&
        candidate->set_legacy_conversion_original_selector(key, volume->mesh_ptr(), old_token, prepared_original),
        "conversion Undo preflights actual original selector before any Model or authority change");
    volume->mmu_segmentation_facets.assign(original_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    registry.swap(*candidate); candidate.reset();
    check(registry.take_legacy_conversion_original_selector(key, volume->mesh_ptr(), old_token) == prepared_original &&
        !registry.take_legacy_conversion_original_selector(key, volume->mesh_ptr(), old_token),
        "registry transfers the preflight selector exactly once for the caller rebuild");
    prepared_original.reset();
    check(registry.authority_volume_count() == 0u && registry.legacy_conversion_original_active(key, volume->mesh_ptr(), old_token) &&
        owner->current() == seed && owner->history_size() == 2u && volume->mmu_segmentation_facets.get_data() == *original,
        "Undo restores exact original and parks complete same native owner");
    GpuPaintAuthorityProjectObservation observation; std::vector<SurfacePaintAuthorityAdmissionToken> admissions;
    check(registry.observe_volume(key, old_token, false, observation, report) == GpuPaintAuthorityProjectStatus::NotApplicable &&
        registry.admit_all(model.id().id, {observation}, admissions, report) == GpuPaintAuthorityProjectStatus::NotApplicable,
        "original state passes genuine project Save/Slice admission without stale converted authority");
    check(registry.legacy_conversion_boundary(metadata, 2u, 3u, boundary) && boundary.original_active,
        "same real application edge admits conversion Redo");
    GpuPaintAuthorityProjectRegistry undo_registry(registry);
    check(registry.prepare_legacy_conversion_navigation(boundary, volume->mesh_ptr(), old_token, candidate, report) ==
        GpuPaintAuthorityProjectStatus::Ready && candidate, "Redo prepares exact retained owner instead of reimporting a new epoch");
    volume->mmu_segmentation_facets.assign(converted_model.objects.front()->volumes.front()->mmu_segmentation_facets);
    registry.swap(*candidate); candidate.reset();
    GpuPaintCanonicalPageBaseline leased_baseline;
    check(registry.lease_canonical_page_for_painter(key, request.facet_count, 1u, 1u, new_token,
        leased, leased_baseline, origin_publication, report) == GpuPaintAuthorityProjectStatus::Ready && leased == owner &&
        owner->history_cursor() == 0u && owner->history_size() == 2u, "Redo attaches identical owner with both native edits intact");
    GpuPaintAuthorityRuntimeRestoreCandidate restored_runtime; GpuPaintAuthorityRuntimeRestoreReport restored_report;
    check(gpu_paint_prepare_authority_runtime_restore(registry, volume->mesh(), volume->mmu_segmentation_facets,
        request, restored_runtime, restored_report) == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable &&
        restored_runtime.page_owner == owner && !restored_runtime.store.initialized,
        "actual production runtime restore returns retained Page history instead of constructing a Store-only seed");
    std::map<size_t, uint64_t> directions; std::map<size_t, std::pair<size_t, uint64_t>> predecessors;
    check(registry.legacy_conversion_directions(key, owner, 3u, directions, predecessors) && directions.size() == 2u &&
        predecessors.at(5u).first == 4u, "registry returns only retained native application direction proofs for a matching rebuilt owner");
    {
        auto cpu_registry = registry;
        check(!cpu_registry.retire_legacy_conversion_seed_after_restore(key.project_identity, key.object_id,
                key.volume_id, volume->mesh_ptr(), old_token), "snapshot restore must not discard native redo history");
        check(cpu_registry.retire_native_owners(key.project_identity) && cpu_registry.authority_volume_count() == 0u,
            "CPU switch must retire native owners while retaining compact conversion identity");
        GpuPaintLegacyConversionBoundary cpu_boundary;
        check(cpu_registry.legacy_conversion_boundary(metadata, 3u, 2u, cpu_boundary) &&
            cpu_registry.prepare_legacy_conversion_navigation(cpu_boundary, volume->mesh_ptr(), new_token, candidate, report) ==
                GpuPaintAuthorityProjectStatus::Ready, "CPU switch must retain exact conversion Undo boundary");
        cpu_registry.swap(*candidate); candidate.reset();
        check(cpu_registry.legacy_conversion_original_active(key, volume->mesh_ptr(), old_token) &&
            cpu_registry.legacy_conversion_boundary(metadata, 2u, 3u, cpu_boundary) &&
            cpu_registry.prepare_legacy_conversion_navigation(cpu_boundary, volume->mesh_ptr(), old_token, candidate, report) ==
                GpuPaintAuthorityProjectStatus::Ready, "CPU switch must retain conversion Redo without reviving native working owners");
        cpu_registry.swap(*candidate); candidate.reset();
        check(cpu_registry.authority_volume_count() == 0u, "CPU conversion Redo must remain on the original CPU route");
    }
    for (unsigned i = 0u; i < 2u; ++i) {
        GpuPaintCanonicalStoreHistoryPreflight redo; GpuPaintCanonicalPageBaseline next;
        check(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo, redo, next, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && owner->commit_history_transition(redo, shadow) ==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched, "both native edits remain actually redoable after conversion roundtrip");
    }
    check(owner->current() == final_value && owner->history_cursor() == 2u, "native redo reaches identical final immutable value");
    check(undo_registry.prepare_legacy_conversion_navigation(boundary, volume->mesh_ptr(), old_token, candidate, report) !=
        GpuPaintAuthorityProjectStatus::Ready && !candidate, "stale suspended receipt cannot reactivate a changed native owner");
    auto branch_metadata = std::vector<UndoRedo::Snapshot>{snapshot(7u, key.project_identity), snapshot(8u, 0u, true)};
    undo_registry.legacy_conversion_snapshot_taken(branch_metadata, 2u, 8u);
    check(!undo_registry.legacy_conversion_boundary(branch_metadata, 7u, 8u, boundary) &&
        undo_registry.legacy_conversion_original_active(key, volume->mesh_ptr(), old_token), "new original-side branch retires future proof but retains explicit CPU route");
    auto gc_metadata = metadata; gc_metadata.erase(gc_metadata.begin());
    registry.prune_legacy_conversion_history(gc_metadata);
    check(!registry.legacy_conversion_boundary(gc_metadata, 3u, 2u, boundary), "GC cannot manufacture conversion proof from new adjacency");
    std::cout << "CPU conversion receipts: " << (publish_native ? "published" : "deferred")
        << " native Page edits, same-owner redo retention, original annotation, consumer admission and stale/branch guards passed\n";
}
static void run(const TriangleSelector::TriangleSplittingData& original_source, const TriangleMesh& mesh)
{
    run_case(original_source, mesh, false);
    run_case(original_source, mesh, true);
}
} // namespace legacy_conversion_history_test
