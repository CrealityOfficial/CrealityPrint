#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/HierarchyCompatibilityBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityPublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayPreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactGroupDedup.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalPageReceipt.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "test_undo_paint_archive.ipp"
#include "test_undo_archive_buffer.ipp"
#include "test_undo_history_policy.ipp"
#include "test_undo_history_retention.ipp"
#include "test_application_history_retention.ipp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}
static SurfacePaintState color(unsigned value) { return static_cast<SurfacePaintState>(value); }
class CompatibilityVerifyEnvironment
{
    static constexpr const char* name = "CREALITY_PAINT_FULL_COMPAT_VERIFY";
    bool had_value = false;
    std::string previous;
    static int update(const char* value) {
#ifdef _WIN32
        return _putenv_s(name, value != nullptr ? value : "");
#else
        return value != nullptr ? setenv(name, value, 1) : unsetenv(name);
#endif
    }
public:
    CompatibilityVerifyEnvironment() {
        if (const char* value = std::getenv(name)) { had_value = true; previous = value; }
    }
    ~CompatibilityVerifyEnvironment() { update(had_value ? previous.c_str() : nullptr); }
    void set(bool enabled) { require(update(enabled ? "1" : "0") == 0, "set compatibility verification"); }
};
static void check_inherited_adaptive_composition()
{
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(1,0,0), Vec3f(0,1,0)};
    its.indices = {Vec3i32(0,1,2)};
    const TriangleMesh mesh(its);
    const auto root = surface_paint_root_cell_key(0);
    SurfacePaintCellKey left, right;
    require(surface_paint_child_cell_key(root, SurfacePaintChild::Corner0, left) &&
        surface_paint_child_cell_key(root, SurfacePaintChild::Corner1, right), "overlay child address");
    SurfacePaintHierarchySnapshot overlay;
    overlay.default_state = SurfacePaintState::Inherited;
    overlay.nodes = {{root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid, SurfacePaintSubdivision::Bisect1},
        {left, SurfacePaintHierarchyNodeKind::Uniform, color(5)}, {right, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Inherited}};
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    SurfacePaintSparseStructuralStore store;
    const SurfacePaintRevision revision{7, 8, 9, 10};
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(overlay, receipt) &&
        SurfacePaintSparseStructuralStore::build_shared_verified(revision, 100, receipt.hierarchy_shared(), receipt.identity(), store) ==
        SurfacePaintSparseStructuralStoreStatus::Applied, "adaptive overlay Store");
    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.volume_id = 11;
    request.revision = revision;
    request.store_identity = store.identity();
    request.structural_store_published = true;
    request.has_pending_work = false;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, request.mesh_hash), "adaptive overlay mesh");
    auto baseline = std::make_shared<TriangleSelector::TriangleSplittingData>();
    baseline->triangles_to_split.emplace_back(0, 0);
    for (uint8_t nibble : {5, 10, 0, 4, 8, 4})
        for (uint8_t bit = 0; bit < 4; ++bit) baseline->bitstream.push_back((nibble >> bit) & 1);
    baseline->update_used_states(0);
    request.inherited_legacy_baseline = baseline;
    GpuPaintHierarchyCompatibilityOwner owner;
    GpuPaintHierarchyCompatibilityCandidate candidate;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, candidate, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared &&
        candidate.plan().selector_nibbles == std::vector<uint8_t>{5, 10, 0, 4, 8, 12, 2},
        "inherited composition lost an adaptive branch or override");
    const auto previous = candidate.selector_data();
    auto crossed = std::make_shared<TriangleSelector::TriangleSplittingData>(*baseline);
    crossed->bitstream[2] = false; // Bisect0 crosses the overlay's Bisect1.
    request.inherited_legacy_baseline = crossed;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, candidate, report) !=
        GpuPaintHierarchyCompatibilityStatus::Prepared && report.materialization_result == SurfacePaintCompatibilityResult::InvalidSnapshot &&
        candidate.ready() && candidate.selector_data() == previous, "crossing partitions replaced a prepared publication");
}

static void check_publication_only_candidate()
{
    CompatibilityVerifyEnvironment environment;
    environment.set(false);
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(1,0,0), Vec3f(0,1,0)};
    its.indices = {Vec3i32(0,1,2)};
    Model model;
    ModelVolume* volume = model.add_object()->add_volume(TriangleMesh(its));
    const TriangleMesh& mesh = volume->mesh();
    auto& annotation = volume->mmu_segmentation_facets;
    const auto original_annotation = annotation.get_data();
    const auto original_timestamp = annotation.timestamp();
    SurfacePaintHierarchySnapshot snapshot;
    const auto root = surface_paint_root_cell_key(0u);
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes {
        {root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid}};
    for (uint8_t child = 0u; child < 4u; ++child) {
        SurfacePaintCellKey key;
        require(surface_paint_child_cell_key(root, SurfacePaintChild(child), key), "publication-only child");
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, color(child + 1u)});
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt validated;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, validated), "publication-only Store proof");
    const SurfacePaintRevision revision {7u, 8u, 9u, 10u};
    SurfacePaintSparseStructuralStore store;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(revision, 100u,
        validated.hierarchy_shared(), validated.identity(), store) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "publication-only Store");
    GpuPaintHierarchyCompatibilityPrepareRequest request;
    request.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
    request.volume_id = volume->id().id; request.revision = revision; request.store_identity = store.identity();
    require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, request.mesh_hash), "publication-only mesh hash");
    request.source_annotation_timestamp = original_timestamp;
    request.structural_store_published = true; request.has_pending_work = false;
    request.prefer_streamed_plan = true;
    GpuPaintHierarchyCompatibilityOwner owner;
    GpuPaintHierarchyCompatibilityCandidate complete, compact;
    GpuPaintHierarchyCompatibilityReport report;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, complete, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && !complete.plan().facets.empty(),
        "ordinary candidate must retain its full plan");
    const auto expected_selector = complete.selector_data();
    const auto expected_barrier = complete.barrier_token();
    request.publication_only_candidate = true;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, compact, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && compact.ready() && !compact.requires_full_plan_rebuild(),
        "publication-only preparation");
    const auto& plan = compact.plan();
    require(plan.facets.capacity() == 0u && plan.nodes.capacity() == 0u &&
        plan.leaf_node_indices.capacity() == 0u && plan.leaf_edges.capacity() == 0u &&
        plan.internal_stitches.capacity() == 0u && plan.facet_seams.capacity() == 0u &&
        plan.selector_nibbles.capacity() == 0u && plan.plan_hash == complete.plan_hash() &&
        compact.selector_data() == expected_selector && compact.barrier_token() == expected_barrier,
        "retirement must release arrays while preserving exact selector and sealed proof");
    GpuPaintHierarchyCompatibilityHistoryReceipt receipt;
    require(gpu_paint_capture_hierarchy_compatibility_history_receipt(compact, receipt),
        "retired plan must still support history capture");
    require(annotation.get_data() == original_annotation && annotation.timestamp() == original_timestamp,
        "preparation must not change live annotation");
    environment.set(true);
    require(compact.requires_full_plan_rebuild(), "late verification must expose exact-plan rebuild requirement");
    require(gpu_paint_publish_hierarchy_compatibility_candidate(owner, compact, store, mesh, annotation, nullptr, report) ==
        GpuPaintHierarchyCompatibilityStatus::CandidateStale &&
        report.stale_reason == GpuPaintHierarchyCompatibilityStaleReason::DiagnosticRevalidationMismatch &&
        compact.ready() && annotation.get_data() == original_annotation && annotation.timestamp() == original_timestamp,
        "late full verification must reject retired plan without mutation");
    const auto retained_identity = store.identity();
    require(gpu_paint_cancel_hierarchy_compatibility_candidate(owner, compact) ==
        GpuPaintHierarchyCompatibilityStatus::Cancelled && !compact.ready() &&
        store.identity() == retained_identity && store.revision() == revision &&
        store.undo_depth() == 0u && store.redo_depth() == 0u,
        "discarding stale derived candidate must preserve exact Store and history");
    GpuPaintHierarchyCompatibilityCandidate rebuilt;
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, rebuilt, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && !rebuilt.plan().facets.empty() &&
        !rebuilt.requires_full_plan_rebuild() &&
        gpu_paint_publish_hierarchy_compatibility_candidate(owner, rebuilt, store, mesh, annotation, nullptr, report) ==
        GpuPaintHierarchyCompatibilityStatus::Published && annotation.get_data() == expected_selector,
        "late verification must allow rebuilding and auditing from the retained exact Store");
    environment.set(false);
    request.source_annotation_timestamp = annotation.timestamp();
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(owner, store, mesh, request, compact, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && compact.plan().facets.capacity() == 0u,
        "new publication-only candidate after diagnostic rebuild");
    GpuPaintSparseHierarchyStoreOwner canonical;
    canonical.initialized = true;
    canonical.facet_count = uint32_t(mesh.facets_count());
    canonical.last_stroke_id = revision.stroke_id;
    canonical.store = store;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityProjectReport registry_report;
    GpuPaintAuthorityModelVolumeKey key;
    key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    key.project_identity = model.id().id;
    key.object_id = model.objects.front()->id().id;
    key.volume_id = volume->id().id;
    key.mesh_hash = request.mesh_hash;
    require(registry.reset_project(key.project_identity, registry_report) ==
        GpuPaintAuthorityProjectStatus::Applied, "unchanged annotation publication project");
    const auto previous_annotation = annotation.get_data();
    const auto previous_timestamp = annotation.timestamp();
    const auto previous_publications = owner.publication_count();
    const GpuPaintCompatibilityPublicationSource source =
        GpuPaintCompatibilityPainterStoreSource{canonical, std::nullopt};
    const auto attempt = gpu_paint_publish_compatibility(
        {registry, owner, key, mesh, annotation}, source, compact);
    require(attempt.status == GpuPaintCompatibilityPublicationStatus::Published &&
        !attempt.compatibility_report.annotation_changed && !compact.ready() &&
        annotation.get_data() == previous_annotation && annotation.timestamp() == previous_timestamp &&
        owner.publication_count() == previous_publications + 1u &&
        owner.published_value_matches(request.volume_id, revision, store.identity(), request.mesh_hash, annotation),
        "unchanged annotation must still publish its owner and consume the retired-plan candidate");
    uint64_t annotation_token = 0u;
    require(gpu_paint_authority_annotation_token(annotation.get_data(), annotation_token),
        "unchanged published annotation token");
    GpuPaintAuthorityProjectObservation observation;
    SurfacePaintAuthorityAdmissionToken admission;
    require(registry.observe_volume(key, annotation_token, false, observation, registry_report) ==
        GpuPaintAuthorityProjectStatus::Ready &&
        registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready,
        "unchanged annotation must still install Registry publication for real consumers");
    SurfacePaintRevision history_revision = revision;
    history_revision.commit_revision += 5u;
    SurfacePaintSparseStructuralStore restored;
    require(SurfacePaintSparseStructuralStore::build_shared_verified(history_revision, 100u,
        store.hierarchy_shared(), store.identity(), restored) == SurfacePaintSparseStructuralStoreStatus::Applied,
        "history Store rebind");
    GpuPaintHierarchyCompatibilityHistoryAdoptionRequest adoption;
    adoption.rollout_stage = request.rollout_stage; adoption.volume_id = request.volume_id;
    adoption.revision = history_revision; adoption.store_identity = store.identity(); adoption.mesh_hash = request.mesh_hash;
    adoption.mesh_identity_prevalidated = true; adoption.structural_store_published = true; adoption.has_pending_work = false;
    GpuPaintHierarchyCompatibilityOwner history_owner;
    require(gpu_paint_adopt_hierarchy_compatibility_history_receipt(history_owner, restored, mesh, annotation,
        adoption, receipt, report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        annotation.get_data() == expected_selector &&
        history_owner.published_value_matches(request.volume_id, history_revision, restored.identity(), request.mesh_hash, annotation),
        "history receipt captured after retirement must preserve synthetic revision and colors");
    environment.set(true);
    GpuPaintHierarchyCompatibilityOwner audited_owner;
    GpuPaintHierarchyCompatibilityCandidate audited;
    request.source_annotation_timestamp = annotation.timestamp();
    require(gpu_paint_prepare_hierarchy_compatibility_candidate(audited_owner, store, mesh, request, audited, report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && !audited.plan().facets.empty() &&
        gpu_paint_publish_hierarchy_compatibility_candidate(audited_owner, audited, store, mesh, annotation, nullptr, report) ==
        GpuPaintHierarchyCompatibilityStatus::Published && annotation.get_data() == expected_selector,
        "full verification must retain and audit the complete plan");
    {
        GpuPaintHierarchyCompatibilityOwner rejected_owner;
        GpuPaintHierarchyCompatibilityCandidate drift_candidate;
        GpuPaintHierarchyCompatibilityReport drift_report;
        auto drift_request = request;
        drift_request.source_annotation_timestamp = annotation.timestamp();
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(rejected_owner, store, mesh,
            drift_request, drift_candidate, drift_report) == GpuPaintHierarchyCompatibilityStatus::Prepared,
            "late Bridge rejection candidate");
        GpuPaintAuthorityProjectRegistry rejected_registry;
        GpuPaintAuthorityProjectReport rejected_registry_report;
        require(rejected_registry.reset_project(key.project_identity, rejected_registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "late Bridge rejection project");
        const auto data_before_rejection = annotation.get_data();
        annotation.touch();
        const auto drifted_timestamp = annotation.timestamp();
        const GpuPaintCompatibilityPublicationSource drift_source =
            GpuPaintCompatibilityPainterStoreSource{canonical, std::nullopt};
        const auto rejected = gpu_paint_publish_compatibility(
            {rejected_registry, rejected_owner, key, mesh, annotation}, drift_source, drift_candidate);
        require(rejected.status == GpuPaintCompatibilityPublicationStatus::Rejected &&
            rejected.registry_publication_ready &&
            rejected.registry_status == GpuPaintAuthorityProjectStatus::Applied,
            "annotation drift must reject after a successful private Registry publication");
        require(rejected_registry.authority_volume_count() == 0u &&
            !rejected_owner.has_published_compatibility() && rejected_owner.publication_count() == 0u,
            "late Bridge rejection must not install the private Registry or compatibility publication");
        require(annotation.get_data() == data_before_rejection && annotation.timestamp() == drifted_timestamp &&
            drift_candidate.ready(),
            "late Bridge rejection must preserve annotation data, timestamp and ready candidate");
    }
    {
        GpuPaintAuthorityProjectRegistry project_registry;
        GpuPaintAuthorityProjectReport project_report;
        require(project_registry.reset_project(key.project_identity, project_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "ordinary Project Store publication project");
        GpuPaintAuthorityProjectClaim project_claim;
        project_claim.key = key;
        project_claim.authority.volume_id = key.volume_id;
        project_claim.authority.mesh_hash = key.mesh_hash;
        project_claim.authority.store_revision = store.revision();
        project_claim.authority.store_identity = store.identity();
        require(project_registry.claim_canonical_store(project_claim, canonical, project_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "ordinary Project Store durable obligation");
        GpuPaintHierarchyCompatibilityOwner project_owner;
        auto project_request = request;
        project_request.source_annotation_timestamp = annotation.timestamp();
        GpuPaintHierarchyCompatibilityCandidate first_candidate;
        GpuPaintHierarchyCompatibilityReport project_compatibility_report;
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(project_owner, store, mesh,
            project_request, first_candidate, project_compatibility_report) ==
                GpuPaintHierarchyCompatibilityStatus::Prepared,
            "ordinary Project Store first candidate");
        const GpuPaintCompatibilityPublicationSource project_source =
            GpuPaintCompatibilityProjectStoreSource{canonical, std::nullopt};
        const auto first = gpu_paint_publish_compatibility(
            {project_registry, project_owner, key, mesh, annotation}, project_source, first_candidate);
        require(first.status == GpuPaintCompatibilityPublicationStatus::Published && !first_candidate.ready(),
            "ordinary Project Store publication must consume its first candidate");
        uint64_t project_annotation_token = 0u;
        GpuPaintAuthorityProjectObservation project_observation;
        SurfacePaintAuthorityAdmissionToken project_admission;
        require(gpu_paint_authority_annotation_token(annotation.get_data(), project_annotation_token) &&
            project_registry.observe_volume(key, project_annotation_token, false, project_observation, project_report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            project_registry.admit_volume(project_observation, project_admission, project_report) ==
                GpuPaintAuthorityProjectStatus::Ready,
            "ordinary Project Store publication must admit its real annotation");

        project_request.source_annotation_timestamp = annotation.timestamp();
        GpuPaintHierarchyCompatibilityCandidate repeat_candidate;
        require(gpu_paint_prepare_hierarchy_compatibility_candidate(project_owner, store, mesh,
            project_request, repeat_candidate, project_compatibility_report) ==
                GpuPaintHierarchyCompatibilityStatus::Prepared,
            "ordinary Project Store repeat candidate");
        const auto data_before_repeat = annotation.get_data();
        const auto timestamp_before_repeat = annotation.timestamp();
        const auto publications_before_repeat = project_owner.publication_count();
        const auto repeated = gpu_paint_publish_compatibility(
            {project_registry, project_owner, key, mesh, annotation}, project_source, repeat_candidate);
        require(repeated.status == GpuPaintCompatibilityPublicationStatus::AlreadyPublished && repeat_candidate.ready() &&
            annotation.get_data() == data_before_repeat && annotation.timestamp() == timestamp_before_repeat &&
            project_owner.publication_count() == publications_before_repeat,
            "AlreadyPublished must retain the ready candidate without republishing annotation or owner");
        uint64_t repeat_annotation_token = 0u;
        require(gpu_paint_authority_annotation_token(annotation.get_data(), repeat_annotation_token) &&
            project_registry.observe_volume(key, repeat_annotation_token, false, project_observation, project_report) ==
                GpuPaintAuthorityProjectStatus::Ready &&
            project_registry.admit_volume(project_observation, project_admission, project_report) ==
                GpuPaintAuthorityProjectStatus::Ready,
            "AlreadyPublished must preserve normal consumer admission");
    }
}
static void check_compatibility_peak_and_coordinates()
{
    // A single deepest corner path exercises level 16, exact line=65536, and
    // every coarse/fine level without constructing an exponential full tree.
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    auto key = surface_paint_root_cell_key(0);
    for (uint16_t level = 0; level < kSurfacePaintMaxLevel; ++level) {
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        SurfacePaintCellKey next;
        for (uint8_t c = 0; c < 4; ++c) {
            SurfacePaintCellKey child;
            require(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(c), child), "deep child");
            if (c == 0 && level + 1 < kSurfacePaintMaxLevel) next = child;
            else nodes.push_back({child, SurfacePaintHierarchyNodeKind::Uniform, color(c % 2 + 1)});
        }
        key = next;
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCompatibilityMaterializationPlan plan;
    SurfacePaintCompatibilityBuildReport report;
    auto budget = SurfacePaintCompatibilityBudget::unlimited();
    require(surface_paint_build_compatibility_materialization(snapshot, 1, budget, plan, report) ==
        SurfacePaintCompatibilityResult::Success, "deep compatibility plan");
    require(report.node_seed_staging_bytes == 0 && report.peak_scratch_bytes > 0 &&
        report.leaf_edge_payload_bytes == plan.leaf_edges.size() * sizeof(SurfacePaintCompatibilityLeafEdge), "compact real payload accounting");
    bool saw_max_level = false;
    for (const auto& edge : plan.leaf_edges) {
        const auto& leaf = plan.nodes[edge.leaf_node_index];
        SurfacePaintDyadicTriangle triangle;
        require(surface_paint_cell_dyadic_triangle(leaf.key, triangle), "exact dyadic geometry");
        const auto& a = triangle.vertices[edge.local_edge].numerator;
        const auto& b = triangle.vertices[(edge.local_edge + 1u) % 3u].numerator;
        require(edge.first[0] == a[0] && edge.first[1] == a[1] &&
            edge.second[0] == b[0] && edge.second[1] == b[1], "lossless directed edge coordinates");
        saw_max_level |= edge.level == kSurfacePaintMaxLevel;
    }
    require(saw_max_level && !plan.internal_stitches.empty(), "deep mixed-level stitch fixture");
    const auto preserved = plan;
    budget.max_accounted_bytes = plan.memory_usage.total_accounted_bytes;
    require(surface_paint_build_compatibility_materialization(snapshot, 1, budget, plan, report) ==
        SurfacePaintCompatibilityResult::Success && plan == preserved, "exact peak budget accepted");
    --budget.max_accounted_bytes;
    require(surface_paint_build_compatibility_materialization(snapshot, 1, budget, plan, report) ==
        SurfacePaintCompatibilityResult::BudgetExceeded && plan == preserved, "peak budget rejected atomically");

    SurfacePaintCompatibilityTopology topology;
    topology.facet_count = 2;
    for (uint32_t facet = 0; facet < 2; ++facet) for (uint8_t edge = 0; edge < 3; ++edge) {
        SurfacePaintCompatibilityFacetAdjacency adjacency;
        adjacency.facet_id = facet; adjacency.source_edge = edge;
        if (edge == 0) {
            adjacency.neighbor_facet_id = 1u - facet;
            adjacency.neighbor_source_edge = 0;
            adjacency.reverse_interval = true;
        }
        topology.facet_edges.push_back(adjacency);
    }
    // An implicit neighboring root exercises cross-facet dyadic obligations.
    require(surface_paint_build_compatibility_materialization(snapshot, topology,
        SurfacePaintCompatibilityBudget::unlimited(), plan, report) == SurfacePaintCompatibilityResult::Success &&
        !plan.facet_seams.empty(), "exact coarse/fine facet seam");
    const auto seam_plan = plan;
    budget = SurfacePaintCompatibilityBudget::unlimited();
    budget.max_accounted_bytes = plan.memory_usage.total_accounted_bytes - 1;
    require(surface_paint_build_compatibility_materialization(snapshot, topology, budget, plan, report) ==
        SurfacePaintCompatibilityResult::BudgetExceeded && plan == seam_plan, "seam peak rejects atomically");

    // The non-Unpainted implicit-root fallback must preserve TriangleSelector
    // persistence exactly; compare against independently painted source facets.
    snapshot = {}; snapshot.default_state = color(2);
    snapshot.nodes.push_back({surface_paint_root_cell_key(1), SurfacePaintHierarchyNodeKind::Uniform, color(3)});
    require(surface_paint_build_compatibility_materialization(snapshot, 3,
        SurfacePaintCompatibilityBudget::unlimited(), plan, report) == SurfacePaintCompatibilityResult::Success &&
        report.node_seed_staging_bytes > 0, "implicit default merge path");
    TriangleSelector::TriangleSplittingData data;
    require(surface_paint_materialize_triangle_splitting_data_verified(plan, data, report) ==
        SurfacePaintCompatibilityResult::Success, "compatibility persistence");
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,0), Vec3f(1,0,0), Vec3f(0,1,0), Vec3f(0,0,1)};
    its.indices = {Vec3i32(0,1,2), Vec3i32(0,3,1), Vec3i32(0,2,3)};
    TriangleMesh mesh(its);
    TriangleSelector selector(mesh);
    for (int facet = 0; facet < 3; ++facet) selector.set_facet(facet, EnforcerBlockerType(facet == 1 ? 3 : 2));
    require(selector.serialize() == data, "unchanged TriangleSelector wire output");
}
static void check_all_materials_legacy_roundtrip()
{
    static_assert(kSurfacePaintMaterialCount == 127u, "Update matching GLSL palette/range when the application limit changes");
    indexed_triangle_set its;
    for (uint32_t facet = 0; facet <= kSurfacePaintMaterialCount; ++facet) {
        const int vertex = int(its.vertices.size());
        const float x = float(facet) * 2.f;
        its.vertices.insert(its.vertices.end(), {Vec3f(x,0,0), Vec3f(x+1,0,0), Vec3f(x,1,0)});
        its.indices.emplace_back(vertex, vertex+1, vertex+2);
    }
    TriangleMesh mesh(its);
    TriangleSelector reference(mesh);
    const uint32_t facets = uint32_t(its.indices.size());
    const auto verify = [&](const SurfacePaintHierarchySnapshot& snapshot) {
        SurfacePaintCompatibilityMaterializationPlan plan;
        SurfacePaintCompatibilityBuildReport report;
        auto budget = SurfacePaintCompatibilityBudget::unlimited();
        require(surface_paint_build_compatibility_materialization(snapshot, facets, budget, plan, report) ==
            SurfacePaintCompatibilityResult::Success, "all-material compatibility plan");
        TriangleSelector::TriangleSplittingData data;
        require(surface_paint_materialize_triangle_splitting_data_verified(plan, data, report) ==
            SurfacePaintCompatibilityResult::Success && data == reference.serialize(),
            "exact legacy continuation encoding and full used-state mask");
        TriangleSelector restored(mesh);
        restored.deserialize(data, false);
        require(restored.serialize() == data, "high materials survive deserialize/serialize");
        SurfacePaintLegacyVolumeInput input;
        input.volume_id = 1; input.facet_count = facets; input.legacy_data = &data;
        PaintDomainPreflightReport preflight;
        require(surface_paint_validate_exact_legacy_volume(input, preflight) == PaintDomainPreflightFailure::None &&
            preflight.exact_legacy_value_validated, "re-entry accepts high material legacy data");
        const auto saved_plan = plan;
        budget.max_accounted_bytes = plan.memory_usage.total_accounted_bytes - 1;
        require(surface_paint_build_compatibility_materialization(snapshot, facets, budget, plan, report) ==
            SurfacePaintCompatibilityResult::BudgetExceeded && plan == saved_plan,
            "extended encoding remains budgeted and failure-atomic");
    };
    SurfacePaintHierarchySnapshot painted, erased;
    for (uint32_t state = 1; state <= kSurfacePaintMaterialCount; ++state) {
        require(surface_paint_state_is_valid(color(state)), "application material is valid");
        require(std::string(surface_paint_state_name(color(state))) == "Material" + std::to_string(state),
            "material diagnostic name");
        painted.nodes.push_back({surface_paint_root_cell_key(state-1), SurfacePaintHierarchyNodeKind::Uniform, color(state)});
        reference.set_facet(int(state-1), EnforcerBlockerType(state));
    }
    verify(painted);
    // Erase alternating high and low materials; then restore the previous snapshot as Undo does.
    for (uint32_t state = 1; state <= kSurfacePaintMaterialCount; ++state) {
        if ((state & 1u) == 0u) reference.set_facet(int(state-1), EnforcerBlockerType::NONE);
        else erased.nodes.push_back({surface_paint_root_cell_key(state-1), SurfacePaintHierarchyNodeKind::Uniform, color(state)});
    }
    verify(erased);
    for (uint32_t state = 1; state <= kSurfacePaintMaterialCount; ++state)
        reference.set_facet(int(state-1), EnforcerBlockerType(state));
    verify(painted);
    for (uint64_t state : {128ull, 254ull, 255ull, 256ull, 0x100000000ull})
        require(!surface_paint_state_code_is_valid(state), "raw invalid state cannot alias an allowed byte");
    require(surface_paint_hierarchy_state_is_valid(SurfacePaintState::Inherited) &&
        !surface_paint_state_is_valid(SurfacePaintState::Inherited), "Inherited remains structural only");
}
static void check_compact_history_value_and_budget()
{
    constexpr uint64_t mib = 1ull << 20u;
    require(gpu_paint_compact_history_fits(306u * mib, 154u * mib, 1u),
        "adjacent smaller compact displays fit one total budget");
    require(!gpu_paint_compact_history_fits(442u * mib, 306u * mib, 1u),
        "large active compact display must evict its predecessor");
    require(!gpu_paint_compact_history_fits(UINT64_MAX, 1u, 1u) &&
        !gpu_paint_compact_history_fits(1u, UINT64_MAX, 1u),
        "compact cache total cannot wrap its real byte budget");
    require(gpu_paint_compact_history_fits(32u * mib, 8u * 32u * mib, 8u) &&
        !gpu_paint_compact_history_fits(0u, 1u, kCompactHistoryEntryLimit + 1u),
        "compact cache bounds owner count independently from bytes");

    struct Key {
        std::weak_ptr<const int> archive, receipt, canonical_source;
        SurfacePaintRevision revision;
        uint64_t identity = 0u;
        uint32_t root_count = 1u;
        SurfacePaintState default_state = SurfacePaintState::Unpainted;
        int mesh_idx = 0;
        bool valid = true;
    };
    struct Baseline {
        std::shared_ptr<const int> archive, receipt, canonical_source;
        SurfacePaintRevision revision;
        uint64_t semantic_identity = 42u;
        uint32_t root_count = 1u;
        SurfacePaintState default_state = SurfacePaintState::Unpainted;
    };
    Baseline baseline;
    baseline.archive = std::make_shared<const int>(1);
    baseline.receipt = std::make_shared<const int>(2);
    baseline.canonical_source = std::make_shared<const int>(3);
    baseline.revision = {7u, 8u, 9u, 10u};
    Key key;
    key.archive = baseline.archive;
    key.receipt = baseline.receipt;
    key.canonical_source = baseline.canonical_source;
    key.revision = baseline.revision;
    key.identity = baseline.semantic_identity;
    const auto matches = [&](const Key& candidate, const Baseline& current) {
        return gpu_paint_compact_display_value_matches(candidate, current,
            0, baseline.revision.mesh_revision, baseline.revision.domain_revision, 1u);
    };
    require(matches(key, baseline), "exact immutable compact owner key is reusable");
    auto same_hash_other_owner = baseline;
    same_hash_other_owner.archive = std::make_shared<const int>(1);
    require(!matches(key, same_hash_other_owner),
        "equal visible hash must not qualify another archive owner");
    auto other_receipt = baseline;
    other_receipt.receipt = std::make_shared<const int>(2);
    require(!matches(key, other_receipt), "a compact cache hit needs its exact receipt");
    auto other_revision = baseline;
    ++other_revision.revision.commit_revision;
    require(!matches(key, other_revision), "a new value revision cannot retag an old compact display");
    auto other_structure = baseline;
    ++other_structure.semantic_identity;
    require(!matches(key, other_structure), "full semantic identity participates in compact reuse");
    auto weak_key = key;
    {
        auto discarded_owner = std::make_shared<const int>(4);
        weak_key.archive = discarded_owner;
    }
    require(!matches(weak_key, baseline), "discarded history branches do not qualify cache entries");
    key.valid = false;
    require(!matches(key, baseline), "incomplete compact projections have no reusable value key");
}

static void check_compact_exact_subtree_reuse()
{
    using Dedup = GpuPaintCompactGroupDedup;
    using Result = Dedup::Result;
    constexpr uint32_t branch = Dedup::branch_bit;
    std::atomic<bool> cancelled{false};
    const auto evaluate = [branch](const SurfacePaintHostVector<uint32_t>& words, uint32_t token,
        const std::vector<uint32_t>& path) {
        uint32_t depth = 0u;
        for (uint32_t child : path) {
            if ((token & branch) == 0u) break;
            require(child < 4u && size_t(token & ~branch) * 4u + child < words.size(),
                "shared compact token escaped its actual group buffer");
            token = words[size_t(token & ~branch) * 4u + child];
            ++depth;
        }
        return std::array<uint32_t, 2>{token, depth};
    };
    {
        SurfacePaintHostMemoryScope quota(Dedup::scratch_limit_bytes + 4096u);
        Dedup dedup;
        require(dedup.initialize(), "bounded compact sharing scratch");
        SurfacePaintHostVector<uint32_t> original{
            branch | 1u, branch | 2u, 7u, 64u,
            1u, 2u, 3u, 4u, 1u, 2u, 3u, 4u};
        auto shared = original;
        uint32_t token = branch;
        require(dedup.compact_root(shared, 0u, token, cancelled) == Result::Complete &&
            shared.size() == 8u && dedup.reused_groups == 1u,
            "equal sibling subtrees were not shared exactly");
        for (uint32_t first = 0u; first < 4u; ++first)
            for (uint32_t second = 0u; second < 4u; ++second)
                require(evaluate(original, branch, {first, second}) ==
                    evaluate(shared, token, {first, second}),
                    "compact sharing changed a material or its lookup depth");
        const uint32_t first_token = token;
        const size_t start = shared.size(), base = start / 4u;
        shared.insert(shared.end(), {branch | uint32_t(base + 1u), branch | uint32_t(base + 2u),
            7u, 64u, 1u, 2u, 3u, 4u, 1u, 2u, 3u, 4u});
        token = branch | uint32_t(base);
        require(dedup.compact_root(shared, start, token, cancelled) == Result::Complete &&
            shared.size() == 8u && token == first_token && dedup.reused_groups == 4u,
            "equal roots did not retain one exact shared display subtree");
        const auto shared_plan = gpu_paint_compact_display_allocation_plan(
            1u, 3u, 64u, 0u, 4096u, 4096u, true);
        require(shared_plan.admitted() &&
            !gpu_paint_compact_display_allocation_plan(1u, 3u, 64u, 0u, 4096u, 4096u).admitted(),
            "shared group planning confused physical tree visits with distinct display groups");
        require(quota.valid && quota.peak_bytes <= quota.limit_bytes,
            "compact sharing scratch bypassed the actual producer quota");
    }
    {
        Dedup bounded;
        require(bounded.initialize(1u), "oversized compact root fixture");
        const size_t groups = Dedup::root_word_limit / 4u + 1u;
        SurfacePaintHostVector<uint32_t> words(groups * 4u);
        for (size_t group = 0u; group < groups; ++group)
            for (size_t child = 0u; child < 4u; ++child) {
                const size_t index = group * 4u + child + 1u;
                words[group * 4u + child] = index < groups ? branch | uint32_t(index) : 1u;
            }
        const auto original = words;
        uint32_t token = branch;
        require(bounded.compact_root(words, 0u, token, cancelled) == Result::Skipped &&
            words == original && token == branch && bounded.skipped_roots == 1u,
            "oversized root fallback changed the complete original representation");
    }
    {
        const auto retained = surface_paint_host_memory().stats().used_bytes;
        SurfacePaintHostMemoryScope quota(32u);
        Dedup denied;
        require(!denied.initialize() && quota.used_bytes == 0u &&
            surface_paint_host_memory().stats().used_bytes == retained,
            "failed sharing scratch admission retained a partial allocation");
    }
    {
        Dedup collision;
        require(collision.initialize(1u), "single-slot compact collision fixture");
        SurfacePaintHostVector<uint32_t> words{1u, 2u, 3u, 4u};
        uint32_t first = branch;
        require(collision.compact_root(words, 0u, first, cancelled) == Result::Complete,
            "first compact collision group");
        words.insert(words.end(), {1u, 2u, 3u, 5u});
        uint32_t second = branch | 1u;
        require(collision.compact_root(words, 4u, second, cancelled) == Result::Complete &&
            words.size() == 8u && first != second && words[7] == 5u && collision.reused_groups == 0u,
            "a hash collision reused different material tokens");
        SurfacePaintHostVector<uint32_t> cycle{branch, 1u, 2u, 3u};
        const auto before = cycle;
        uint32_t invalid = branch;
        require(collision.compact_root(cycle, 0u, invalid, cancelled) == Result::Invalid && cycle == before,
            "a cyclic display group was mutated or qualified as complete");
        cancelled.store(true);
        require(collision.compact_root(words, 0u, first, cancelled) == Result::Cancelled,
            "compact sharing ignored producer cancellation");
    }
}

static void check_bounded_cold_consumer_reads()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t block_count = 10u, root_count = 3u;
        const auto branch = [](uint32_t slot) -> GpuPaintArchiveNode { return {255u, 3u, slot, 7u}; };
        GpuPaintArchivePage page{};
        for (uint32_t c = 0u; c < 4u; ++c) {
            const GpuPaintArchiveNode leaf{2u + c, 1u, UINT32_MAX, 0u};
            std::copy(leaf.begin(), leaf.end(), page.begin() + c * 4u);
        }
        page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
        auto origin = CanonicalPageSource::create_default(root_count, SurfacePaintState::Unpainted);
        require(bool(origin), "bounded cold origin");
        GpuPaintArchiveInput input;
        input.base_page_capacity = origin->source_page_capacity;
        input.facets = {0u}; input.roots = {branch(input.base_page_capacity)};
        input.pages.resize((block_count - 1u) * kGpuPaintArchivePagesPerBlock + 1u, page);
        for (uint32_t b = 0u; b + 1u < block_count; ++b) {
            const auto child = branch(input.base_page_capacity + (b + 1u) * kGpuPaintArchivePagesPerBlock);
            std::copy(child.begin(), child.end(), input.pages[b * kGpuPaintArchivePagesPerBlock].begin());
        }
        GpuPaintArchivePrepareOptions options;
        options.stable_page_addresses = true;
        auto hot = GpuPaintWorkingPageArchive::prepare(origin, root_count, origin->source_page_capacity, {input}, options);
        require(hot && hot->blocks.size() == block_count, "bounded cold fragmented fixture");
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_values;
        require(GpuPaintWorkingPageArchive::prepare_cold_history({hot}, {}, cold_values) &&
            cold_values.size() == 1u, "bounded cold preparation");
        const auto cold = cold_values.front();
        const auto read = [&](GpuPaintArchiveReadCursor& reader, uint32_t block) {
            GpuPaintArchivePage output{};
            require(reader.read_page(cold->source_page_capacity + block * kGpuPaintArchivePagesPerBlock, output) &&
                output == hot->blocks[block]->front(), "bounded reader changed verified Page bytes");
        };
        for (uint32_t window : {8u, 64u}) {
            GpuPaintArchiveReadCursor reader(*cold, window);
            reader.enable_cold_read_diagnostics();
            for (uint32_t pass = 0u; pass < 2u; ++pass)
                for (uint32_t block = 0u; block < block_count; ++block) read(reader, block);
            const auto& stats = reader.stats();
            require(stats.cold_read_diagnostics_complete && stats.cold_unique_blocks == block_count &&
                stats.cold_reload_blocks == (window == 8u ? block_count : 0u) &&
                stats.cold_blocks == stats.cold_unique_blocks + stats.cold_reload_blocks &&
                stats.cold_read_bytes == stats.cold_unique_read_bytes + stats.cold_reload_read_bytes &&
                stats.cold_read_diagnostic_bytes <= GpuPaintArchiveReadCursor::max_cold_diagnostic_bytes &&
                stats.cache_peak_bytes <= reader.cache_limit_bytes(), "bounded cold reload evidence");
        }
        struct RestoreLimit {
            uint64_t value;
            ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
        };
        {
            const auto memory = surface_paint_host_memory().stats();
            RestoreLimit restore{memory.limit_bytes};
            constexpr uint64_t eight_blocks = GpuPaintArchiveReadCursor::max_cache_bytes;
            surface_paint_host_memory().set_limit(memory.used_bytes + eight_blocks);
            require(GpuPaintArchiveReadCursor::select_cache_blocks(64u) == 8u &&
                GpuPaintArchiveReadCursor::select_cache_blocks(64u, 1u) == 7u &&
                surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                "global selection must preserve required output headroom without pretending to reserve it");
        }
        {
            GpuPaintArchiveReadCursor reader(*cold, 64u);
            reader.enable_cold_read_diagnostics();
            for (uint32_t block = 0u; block < 8u; ++block) read(reader, block);
            const auto memory = surface_paint_host_memory().stats();
            RestoreLimit restore{memory.limit_bytes};
            surface_paint_host_memory().set_limit(memory.used_bytes - 1u);
            const uint64_t rejections = surface_paint_host_memory_thread_rejections();
            read(reader, 8u); read(reader, 9u); read(reader, 0u);
            require(reader.stats().cache_allocated_blocks == 8u && reader.stats().cache_admission_fallbacks == 1u &&
                reader.stats().failed_blocks == 0u && reader.stats().cold_reload_blocks == 1u &&
                surface_paint_host_memory().stats().used_bytes == memory.used_bytes &&
                surface_paint_host_memory_thread_rejections() == rejections,
                "optional growth must recycle already charged payload under a lowered global limit");
        }
        {
            constexpr uint64_t two_blocks = 2u * (uint64_t(kGpuPaintArchivePagesPerBlock) * sizeof(GpuPaintArchivePage) + 32u);
            const auto memory = surface_paint_host_memory().stats();
            SurfacePaintHostMemoryScope scope(two_blocks + 40u);
            {
                GpuPaintArchiveReadCursor reader(*cold, 64u);
                reader.enable_cold_read_diagnostics();
                require(GpuPaintArchiveReadCursor::select_cache_blocks(64u) == 2u,
                    "private scope must constrain optional read policy");
                read(reader, 0u); read(reader, 1u); read(reader, 2u);
                require(reader.stats().cache_allocated_blocks == 2u && reader.stats().cache_admission_fallbacks == 1u &&
                    reader.stats().failed_blocks == 0u && scope.peak_bytes <= scope.limit_bytes,
                    "private-scope growth must retain verified core reads");
            }
            require(scope.valid && scope.used_bytes == 0u && surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
                "private read retirement must release only its own charges");
        }
        {
            const auto memory = surface_paint_host_memory().stats();
            RestoreLimit restore{memory.limit_bytes};
            surface_paint_host_memory().set_limit(memory.used_bytes);
            GpuPaintArchiveReadCursor denied(*cold, 64u);
            denied.enable_cold_read_diagnostics();
            GpuPaintArchivePage untouched{};
            require(!denied.stats().cold_read_diagnostics_complete && !denied.read_page(cold->source_page_capacity, untouched) &&
                denied.stats().failed_blocks == 1u && denied.stats().cache_admission_fallbacks == 0u,
                "a required first payload must obey actual host admission");
        }
        GpuPaintCanonicalPageReceipt receipt;
        const SurfacePaintRevision revision{1u, 1u, 2u, 1u};
        require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(cold, revision, root_count,
            SurfacePaintState::Unpainted, 1u, 1u, origin->page_semantic_tree->identity,
            GpuPaintCanonicalPageAuthorityOperation::HeightRange, receipt) == GpuPaintTerminalPageCandidateStatus::Prepared,
            "cold consumer receipt");
        SurfacePaintSparseStructuralStore store;
        GpuPaintPageMaterializationReport report;
        require(receipt.materialize_store(1024u, store, nullptr, 1024u, &report, true) && report.semantic_verified &&
            report.reader_cache_selected_blocks == 64u && report.reader_cold_unique_blocks == block_count &&
            report.reader_cold_reload_blocks == 0u && report.reader_failed_blocks == 0u,
            "cold Store projection must retain complete proof with its bounded window");
        const auto identity = store.identity();
        const auto snapshot = store.snapshot_receipt();
        std::atomic<bool> cancelled{true};
        require(!receipt.materialize_store(1024u, store, &cancelled, 1024u, &report, true) &&
            report.failure == GpuPaintPageMaterializationFailure::Cancelled && store.identity() == identity &&
            store.snapshot_receipt().snapshot() == snapshot.snapshot(), "cancelled cold projection changed committed output");
    }
    require(surface_paint_host_memory().stats().used_bytes == ledger_before, "bounded cold consumer leaked payload or history");
}

int main()
{
    try {
        undo_paint_archive_test::run();
        undo_archive_buffer_test::run();
        undo_history_policy_test::run();
        undo_history_retention_test::run();
        application_history_retention_test::run();
        check_all_materials_legacy_roundtrip();
        check_compatibility_peak_and_coordinates();
        check_inherited_adaptive_composition();
        check_publication_only_candidate();
        check_compact_history_value_and_budget();
        check_compact_exact_subtree_reuse();
        check_bounded_cold_consumer_reads();
        std::cout << "CPU data-chain regression passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
